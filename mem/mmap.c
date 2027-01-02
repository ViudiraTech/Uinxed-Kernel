/*
 *
 *      mmap.c
 *      Memory mapping subsystem implementation
 *
 *      2026/7/21 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/smp.h>
#include <ipc/sysv_ipc.h>
#include <libs/std/stdlib.h>
#include <mem/frame.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <mem/memfd.h>
#include <mem/mmap.h>
#include <mem/page.h>
#include <mem/page_walker.h>
#include <process/process.h>
#include <process/uaccess.h>
#include <syscall/syscall.h>

/* Convert mmap protection flags to internal VM flags */
static vm_flags_t prot_to_vm_flags(uint64_t prot)
{
    vm_flags_t f = 0;
    if (prot & PROT_READ) f |= VM_READ;
    if (prot & PROT_WRITE) f |= VM_WRITE;
    if (prot & PROT_EXEC) f |= VM_EXEC;
    return f;
}

/* Convert vm_flags_t to PTE flags */
static uint64_t vm_flags_to_pte(vm_flags_t flags)
{
    uint64_t pte = PTE_USER | PTE_PRESENT;
    if (flags & VM_WRITE) pte |= PTE_WRITEABLE;
    if (flags & VM_SHARED) pte |= PTE_SHARED;
    if (!(flags & VM_EXEC)) pte |= PTE_NO_EXECUTE;
    return pte;
}

/* Check if a VMA range overlaps with any existing VMA */
static int vma_range_overlaps(process_t *proc, uintptr_t start, uintptr_t end)
{
    spin_lock(&proc->mmap_lock);
    for (vm_area_t *vma = proc->mmap_list; vma; vma = vma->next) {
        if (start < vma->end && end > vma->start) {
            spin_unlock(&proc->mmap_lock);
            return 1;
        }
    }
    spin_unlock(&proc->mmap_lock);
    return 0;
}

/*
 * Take an extra reference for a driver-backed vm_private_data after a VMA
 * copy or split, so each half releases its own reference on teardown.
 * (SHM VMAs use sysv_shm_vma_get() and never set vm_private_* hooks.)
 */
static void vma_private_get(vm_area_t *vma)
{
    if (vma && vma->vm_private_get && vma->vm_private_put && vma->vm_private_data) vma->vm_private_get(vma->vm_private_data);
}

/* Release the driver-backed private reference of a VMA being discarded. */
static void vma_private_put(vm_area_t *vma)
{
    if (vma && vma->vm_private_put && vma->vm_private_data) vma->vm_private_put(vma->vm_private_data);
}

/* Hold a writer reference for a writable shared pagecache VMA. */
static int vma_acquire_writer(vm_area_t *vma, vm_flags_t flags)
{
    if (!vma->vm_pagecache || (flags & (VM_SHARED | VM_WRITE)) != (VM_SHARED | VM_WRITE) || vma->vm_private_data) return EOK;
    int result = vfs_writer_begin(vma->vm_file);
    if (result) return result;
    vma->vm_private_data = vma->vm_file;
    vma->vm_private_get  = vfs_writer_get;
    vma->vm_private_put  = vfs_writer_put;
    return EOK;
}

/* Remove or split VMAs overlapping the range, releasing their backing files */
static int vma_remove_range(process_t *proc, uintptr_t start, uintptr_t end)
{
    spin_lock(&proc->mmap_lock);
    vm_area_t **prev = &proc->mmap_list;
    while (*prev) {
        vm_area_t *vma = *prev;
        if (end <= vma->start || start >= vma->end) {
            prev = &vma->next;
            continue;
        }
        if (start <= vma->start && end >= vma->end) {
            *prev = vma->next;
            vma_private_put(vma);
            if (vma->vm_file) {
                if (vma->vm_pagecache) vfs_cache_mapping_unpin(vma->vm_file);
                memfd_vma_release(vma->vm_file, vma->flags);
                vfs_close(vma->vm_file);
            }
            free(vma);
            continue;
        }
        if (start <= vma->start) {
            size_t removed_pages = (end - vma->start) / PAGE_4K_SIZE;
            vma->start           = end;
            vma->vm_pgoff += removed_pages;
            prev = &vma->next;
            continue;
        }
        if (end >= vma->end) {
            vma->end = start;
            prev     = &vma->next;
            continue;
        }

        vm_area_t *right = calloc(1, sizeof(*right));
        if (!right) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
        *right       = *vma;
        right->start = end;
        right->vm_pgoff += (end - vma->start) / PAGE_4K_SIZE;
        if (right->vm_file) {
            right->vm_file = vfs_node_retain(vma->vm_file);
            if (!right->vm_file) {
                free(right);
                spin_unlock(&proc->mmap_lock);
                return -ENOENT;
            }
            if (right->vm_pagecache && vfs_cache_mapping_pin(right->vm_file) != EOK) {
                vfs_close(right->vm_file);
                free(right);
                spin_unlock(&proc->mmap_lock);
                return -EIO;
            }
            memfd_vma_retain(right->vm_file, right->flags);
        }

        /* The split right half shares vm_private_data: give it its own ref. */
        vma_private_get(right);
        right->next = vma->next;
        vma->end    = start;
        vma->next   = right;
        prev        = &vma->next;
    }
    spin_unlock(&proc->mmap_lock);
    return 0;
}

/* Unmap physical pages in a range from the page directory */
static int unmap_physical_pages(process_t *proc, uintptr_t start, size_t length)
{
    uintptr_t end   = ALIGN_UP(start + length, PAGE_4K_SIZE);
    int       batch = page_unmap_range_release(proc->user_page_dir, start, length);
    if (batch != -EOPNOTSUPP) return batch;
    for (uintptr_t va = start; va < end; va += PAGE_4K_SIZE)
        if (page_unmap_release(proc->user_page_dir, va) < 0) return -ENOMEM;
    return EOK;
}

/* Split a VMA at an address, retaining backing references on both halves */
static vm_area_t *vma_split_locked(process_t *proc, vm_area_t *vma, uintptr_t split)
{
    if (split <= vma->start || split >= vma->end) return vma;

    vm_area_t *right = calloc(1, sizeof(*right));
    if (!right) return NULL;
    *right       = *vma;
    right->start = split;
    right->vm_pgoff += (split - vma->start) / PAGE_4K_SIZE;

    if (right->vm_file) {
        right->vm_file = vfs_node_retain(vma->vm_file);
        if (!right->vm_file) goto fail;
        if (right->vm_pagecache && vfs_cache_mapping_pin(right->vm_file) != EOK) goto fail_file;
        memfd_vma_retain(right->vm_file, right->flags);
    }
    if (right->type == VM_REGION_SHM && right->vm_private_data && sysv_shm_vma_get(right->vm_private_data, proc->task ? (uint32_t)proc->task->pid : 0)) goto fail_backing;

    /* Driver-backed mapping (DRM GEM): give the right half its own ref. */
    vma_private_get(right);

    vma->end    = split;
    right->next = vma->next;
    vma->next   = right;
    return right;
fail_backing:
    vma_private_put(right);
    if (right->vm_file) memfd_vma_release(right->vm_file, right->flags);
    if (right->vm_file && right->vm_pagecache) vfs_cache_mapping_unpin(right->vm_file);
fail_file:
    if (right->vm_file) vfs_close(right->vm_file);
fail:
    free(right);
    return NULL;
}

/* Drop a file_mmap VMA that failed before it was inserted. Releases the driver's VMA-held private reference (if any) and the retained file node. */
static void file_mmap_vma_abort(vm_area_t *vma)
{
    if (!vma) return;
    if (vma->vm_private_put && vma->vm_private_data) vma->vm_private_put(vma->vm_private_data);
    if (vma->vm_file) vfs_close(vma->vm_file);
    free(vma);
}

/* Full mmap syscall implementation */
int64_t sys_mmap_pgoff(uint64_t addr, uint64_t length, uint64_t prot, uint64_t flags, uint64_t fd, uint64_t offset)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (!length) return -EINVAL;
    if (length > UINT64_MAX - PAGE_4K_SIZE) return -EINVAL;
    if (offset & (PAGE_4K_SIZE - 1)) return -EINVAL;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;
    if ((flags & (MAP_SHARED | MAP_PRIVATE)) != MAP_SHARED && (flags & (MAP_SHARED | MAP_PRIVATE)) != MAP_PRIVATE) return -EINVAL;

    /*
     * glibc's rtld maps every PT_LOAD with MAP_COPY (MAP_PRIVATE | MAP_DENYWRITE).
     * MAP_DENYWRITE and MAP_EXECUTABLE are compatibility no-ops, so accept them
     * here rather than rejecting all shared-library mappings with EINVAL.
     */
    const uint64_t supported_flags = MAP_SHARED | MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_GROWSDOWN | MAP_DENYWRITE | MAP_EXECUTABLE | MAP_LOCKED | MAP_POPULATE | MAP_NORESERVE | MAP_STACK;
    if (flags & ~supported_flags) return -EINVAL;

    size_t    pages = ALIGN_UP(length, PAGE_4K_SIZE);
    uintptr_t mmap_addr;

    /* Determine target address */
    if (addr && !(flags & MAP_FIXED)) {
        /* A non-fixed address is a page-aligned hint. */
        uintptr_t hint = ALIGN_DOWN(addr, PAGE_4K_SIZE);
        if (hint < PROCESS_USER_STACK_TOP && pages <= PROCESS_USER_STACK_TOP - hint && !vma_range_overlaps(proc, hint, hint + pages)) {
            mmap_addr = hint;
        } else {
            mmap_addr = process_find_free_vma_range(proc, pages);
            if (!mmap_addr) return -ENOMEM;
        }
    } else if (flags & MAP_FIXED) {
        if (!addr || (addr & (PAGE_4K_SIZE - 1))) return -EINVAL;
        if (addr > UINT64_MAX - pages) return -EINVAL;
        if (addr + pages > PROCESS_USER_STACK_TOP) return -EINVAL;
        mmap_addr        = addr;
        int unmap_result = unmap_physical_pages(proc, mmap_addr, pages);
        if (unmap_result) return unmap_result;
        int ret = vma_remove_range(proc, mmap_addr, mmap_addr + pages);
        if (ret) return ret;
    } else {
        mmap_addr = process_find_free_vma_range(proc, pages);
        if (!mmap_addr) return -ENOMEM;
    }
    vm_flags_t vm_flags = prot_to_vm_flags(prot);
    if (flags & MAP_SHARED) vm_flags |= VM_SHARED;

    /* File-backed mapping */
    if (!(flags & MAP_ANONYMOUS) && (int64_t)fd >= 0) {
        process_file_t *file = NULL;
        spin_lock(&proc->fd_lock);
        if ((int64_t)fd < CONFIG_PROCESS_MAX_FD) {
            file = proc->fds[(int)fd];
            if (file) process_file_get(file);
        }
        spin_unlock(&proc->fd_lock);

        if (!file) return -EBADF;

        if (offset > SIZE_MAX) {
            process_file_put(file);
            return -EINVAL;
        }
        size_t file_offset = (size_t)offset;

        /* memfd mappings need their page-backed path for both MAP_SHARED and MAP_PRIVATE. */
        if (memfd_is_node(file->node)) {
            vm_area_t *vma = calloc(1, sizeof(*vma));
            if (!vma) {
                process_file_put(file);
                return -ENOMEM;
            }
            vma->start    = mmap_addr;
            vma->end      = mmap_addr + pages;
            vma->flags    = vm_flags;
            vma->type     = VM_REGION_MMAP;
            vma->vm_file  = vfs_node_retain(file->node);
            vma->vm_pgoff = offset / PAGE_4K_SIZE;
            if (!vma->vm_file) {
                free(vma);
                process_file_put(file);
                return -ENOENT;
            }

            int ret = memfd_map(file->node, proc, mmap_addr, pages, offset, vm_flags);
            if (ret) {
                vfs_close(vma->vm_file);
                free(vma);
                process_file_put(file);
                return ret;
            }
            if (vm_area_insert(proc, vma)) {
                (void)unmap_physical_pages(proc, mmap_addr, pages);
                memfd_vma_release(vma->vm_file, vma->flags);
                vfs_close(vma->vm_file);
                free(vma);
                process_file_put(file);
                return -ENOMEM;
            }
            process_file_put(file);
            return (int64_t)mmap_addr;
        }

        /*
         * Regular files map the same physical pages used by read/write I/O.
         * Private writable mappings use the MM COW bit; shared writable
         * mappings dirty their cache pages for msync/fsync writeback.
         */
        if (vfs_cache_mapping_pin(file->node) == EOK) {
            vm_area_t *vma = calloc(1, sizeof(*vma));
            if (!vma) {
                vfs_cache_mapping_unpin(file->node);
                process_file_put(file);
                return -ENOMEM;
            }
            vma->start        = mmap_addr;
            vma->end          = mmap_addr + pages;
            vma->flags        = vm_flags | VM_LAZY;
            vma->type         = VM_REGION_MMAP;
            vma->vm_file      = vfs_node_retain(file->node);
            vma->vm_pgoff     = offset / PAGE_4K_SIZE;
            vma->vm_pagecache = true;
            if (!vma->vm_file) {
                vfs_cache_mapping_unpin(file->node);
                free(vma);
                process_file_put(file);
                return -ENOENT;
            }

            int status = vma_acquire_writer(vma, vm_flags);
            if (status || vm_area_insert(proc, vma)) {
                vma_private_put(vma);
                vfs_cache_mapping_unpin(file->node);
                vfs_close(vma->vm_file);
                free(vma);
                process_file_put(file);
                return status ? status : -ENOMEM;
            }
            process_file_put(file);
            return (int64_t)mmap_addr;
        }

        /*
         * Check if the filesystem has a per-open mmap callback
         * (e.g., DRM GEM mmap). If so, use it to map device
         * backing pages directly instead of reading file content.
         */
        if (callbackof(file->node, file_mmap) != vfs_empty_callback.file_mmap) {
            vm_area_t *vma = calloc(1, sizeof(*vma));
            if (!vma) {
                process_file_put(file);
                return -ENOMEM;
            }
            vma->start    = mmap_addr;
            vma->end      = mmap_addr + pages;
            vma->flags    = vm_flags;
            vma->type     = VM_REGION_MMAP;
            vma->vm_file  = vfs_node_retain(file->node);
            vma->vm_pgoff = offset / PAGE_4K_SIZE;
            if (!vma->vm_file) {
                free(vma);
                process_file_put(file);
                return -ENOENT;
            }

            void *result = callbackof(file->node, file_mmap)(file->node, file->private_data, file_offset, pages, vm_flags, vma);
            if (!result) {
                file_mmap_vma_abort(vma);
                process_file_put(file);
                return -ENODEV;
            }

            uintptr_t backing = (uintptr_t)result;
            if (backing & (PAGE_4K_SIZE - 1)) {
                file_mmap_vma_abort(vma);
                process_file_put(file);
                return -EINVAL;
            }

            /*
             * Map only what the driver made available (vma->end - vma->start).
             * A driver shrinks vma->end to its object size so that a huge
             * request cannot expose memory past the backing allocation.
             */
            size_t   map_len   = vma->end - vma->start;
            uint64_t pte_flags = vm_flags_to_pte(vm_flags);
            size_t   mapped    = 0;
            for (; mapped < map_len; mapped += PAGE_4K_SIZE) {
                uint64_t frame    = (uint64_t)virt_any_to_phys(backing + mapped) & PAGE_4K_MASK;
                bool     retained = frame && frame_retain_range(frame, 1) == 0;
                if (!retained || page_map_new_to(proc->user_page_dir, mmap_addr + mapped, frame, pte_flags) < 0) {
                    if (retained) (void)frame_release_range(frame, 1);
                    (void)unmap_physical_pages(proc, mmap_addr, mapped);
                    file_mmap_vma_abort(vma);
                    process_file_put(file);
                    return -ENOMEM;
                }
            }

            if (vm_area_insert(proc, vma)) {
                (void)unmap_physical_pages(proc, mmap_addr, map_len);
                file_mmap_vma_abort(vma);
                process_file_put(file);
                return -ENOMEM;
            }
            process_file_put(file);
            goto vma_done;
        }

        /* Fallback: read file content into new frames. */
        vm_area_t *vma = calloc(1, sizeof(vm_area_t));
        if (!vma) {
            process_file_put(file);
            return -ENOMEM;
        }
        vma->start    = mmap_addr;
        vma->end      = mmap_addr + pages;
        vma->flags    = vm_flags | VM_LAZY;
        vma->type     = VM_REGION_MMAP;
        vma->vm_file  = vfs_node_retain(file->node);
        vma->vm_pgoff = offset / PAGE_4K_SIZE;
        if (!vma->vm_file) {
            free(vma);
            process_file_put(file);
            return -ENOENT;
        }
        if (vm_area_insert(proc, vma)) {
            vfs_close(vma->vm_file);
            free(vma);
            process_file_put(file);
            return -ENOMEM;
        }

        process_file_put(file);
        return (int64_t)mmap_addr;
    }

    if (!(flags & MAP_ANONYMOUS)) return -EBADF;

    vm_area_t *vma = calloc(1, sizeof(*vma));
    if (!vma) return -ENOMEM;
    vma->start = mmap_addr;
    vma->end   = mmap_addr + pages;
    vma->flags = vm_flags | VM_LAZY | VM_ANON;
    vma->type  = VM_REGION_MMAP;
    if (vm_area_insert(proc, vma)) {
        free(vma);
        return -ENOMEM;
    }

    /* MAP_POPULATE: eager-fill with transparent huge pages where possible */
    if (flags & MAP_POPULATE) {
        int populate_rc = EOK;
        for (uintptr_t va = mmap_addr; va < mmap_addr + pages; va += PAGE_2M_SIZE) {
            uintptr_t window = MIN(PAGE_2M_SIZE, (uintptr_t)mmap_addr + pages - va);
            for (uintptr_t off = 0; off < window; off += PAGE_4K_SIZE) {
                if (process_demand_fault(proc, va + off, (vm_flags & VM_WRITE) ? 1 : 0, (vm_flags & VM_EXEC) ? 1 : 0) != 0) {
                    /* best-effort: continue on partial failure */
                    break;
                }
            }
        }
        (void)populate_rc;
    }
vma_done:
    return (int64_t)mmap_addr;
}

/* munmap syscall: unmap and release VMAs in a range */
int sys_munmap_full(uint64_t addr, uint64_t length)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (!length || (addr & (PAGE_4K_SIZE - 1))) return -EINVAL;
    if (length > UINT64_MAX - PAGE_4K_SIZE) return -EINVAL;

    size_t pages        = ALIGN_UP(length, PAGE_4K_SIZE);
    int    unmap_result = unmap_physical_pages(proc, (uintptr_t)addr, pages);
    if (unmap_result) return unmap_result;
    return vma_remove_range(proc, (uintptr_t)addr, (uintptr_t)addr + pages);
}

/* mprotect syscall: change VMA access protection */
int sys_mprotect(uint64_t addr, uint64_t length, uint64_t prot)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (!length || (addr & (PAGE_4K_SIZE - 1))) return -EINVAL;
    if (length > UINT64_MAX - (PAGE_4K_SIZE - 1)) return -EINVAL;
    if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) return -EINVAL;

    vm_flags_t requested = prot_to_vm_flags(prot);
    size_t     pages     = ALIGN_UP(length, PAGE_4K_SIZE);
    if (addr > UINT64_MAX - pages || addr + pages > PROCESS_USER_STACK_TOP) return -ENOMEM;
    uintptr_t end = (uintptr_t)addr + pages;

    typedef struct {
            vm_area_t *vma;
            vm_flags_t old_flags;
            bool       added_writer;
    } protect_change_t;

    spin_lock(&proc->mmap_lock);
    vm_area_t *first = proc->mmap_list;
    while (first && first->end <= (uintptr_t)addr) first = first->next;
    if (!first || first->start > (uintptr_t)addr) {
        spin_unlock(&proc->mmap_lock);
        return -ENOMEM;
    }

    uintptr_t covered = (uintptr_t)addr;
    size_t    count   = 0;
    for (vm_area_t *vma = first; covered < end; vma = vma ? vma->next : NULL) {
        if (!vma || vma->start > covered) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
        if (vma->end > covered) {
            covered = MIN(vma->end, end);
            count++;
        }
    }

    if (!count) {
        spin_unlock(&proc->mmap_lock);
        return 0;
    }

    protect_change_t *changes = calloc(count, sizeof(*changes));
    if (!changes) {
        spin_unlock(&proc->mmap_lock);
        return -ENOMEM;
    }

    if (first->start < (uintptr_t)addr) {
        first = vma_split_locked(proc, first, (uintptr_t)addr);
        if (!first) {
            free(changes);
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
    }
    for (vm_area_t *vma = first; vma && vma->start < end; vma = vma->next) {
        if (vma->end > end && !vma_split_locked(proc, vma, end)) {
            free(changes);
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
    }

    size_t changed = 0;
    for (vm_area_t *vma = first; vma && vma->start < end; vma = vma->next) {
        vm_flags_t new_flags  = (vma->flags & ~(VM_READ | VM_WRITE | VM_EXEC)) | requested;
        bool       had_writer = vma->vm_private_data != NULL;
        int        ret        = changed >= count ? -ENOMEM : vma_acquire_writer(vma, new_flags);
        if (!ret && !vma->vm_pagecache) ret = memfd_vma_protect(vma->vm_file, vma->flags, new_flags);
        if (ret) {
            while (changed) {
                protect_change_t *change = &changes[--changed];
                vm_area_t        *old    = change->vma;
                if (change->added_writer) {
                    vma_private_put(old);
                    old->vm_private_data = NULL;
                    old->vm_private_get  = NULL;
                    old->vm_private_put  = NULL;
                }
                (void)memfd_vma_protect(old->vm_file, old->flags, change->old_flags);
                old->flags = change->old_flags;
            }
            free(changes);
            spin_unlock(&proc->mmap_lock);
            return ret;
        }
        changes[changed].vma          = vma;
        changes[changed].old_flags    = vma->flags;
        changes[changed].added_writer = !had_writer && vma->vm_private_data;
        changed++;
        vma->flags = new_flags;
    }

    for (size_t i = 0; i < changed; i++) {
        vm_area_t *vma       = changes[i].vma;
        uint64_t   pte_flags = vm_flags_to_pte(vma->flags);
        if (vma->vm_pagecache && !(vma->flags & VM_SHARED) && (vma->flags & VM_WRITE)) pte_flags = (pte_flags & ~PTE_WRITEABLE) | PTE_COW;
        for (uintptr_t va = vma->start; va < vma->end; va += PAGE_4K_SIZE) {
            uintptr_t phys = walk_page_tables(proc->user_page_dir, va);
            if (phys && phys != (uintptr_t)-1) page_map_to(proc->user_page_dir, va, phys, pte_flags);
        }
    }
    free(changes);

    /* page_map_to() already flushed local translations. */
    page_sync_remote_user_mappings(proc->user_page_dir);
    spin_unlock(&proc->mmap_lock);
    return EOK;
}

/* msync syscall: write back synchronized mapped pages */
int sys_msync(uint64_t addr, uint64_t length, uint64_t flags)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (addr & (PAGE_4K_SIZE - 1)) return -EINVAL;
    if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) return -EINVAL;
    if ((flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC)) return -EINVAL;
    if (!length) return EOK;
    if (addr > UINT64_MAX - length) return -EINVAL;
    uintptr_t end = ALIGN_UP(addr + length, PAGE_4K_SIZE);

    typedef struct {
            vfs_node_t file;
            uint64_t   start;
            uint64_t   end;
            bool       shared;
            bool       writable;
    } msync_range_t;

    spin_lock(&proc->mmap_lock);
    size_t count = 0;
    for (vm_area_t *vma = proc->mmap_list; vma; vma = vma->next)
        if (vma->vm_pagecache && addr < vma->end && end > vma->start) count++;
    msync_range_t *ranges = count ? calloc(count, sizeof(*ranges)) : NULL;
    if (count && !ranges) {
        spin_unlock(&proc->mmap_lock);
        return -ENOMEM;
    }
    size_t used = 0;
    for (vm_area_t *vma = proc->mmap_list; vma; vma = vma->next) {
        if (!vma->vm_pagecache || addr >= vma->end || end <= vma->start) continue;
        uintptr_t overlap_start = addr > vma->start ? addr : vma->start;
        uintptr_t overlap_end   = end < vma->end ? end : vma->end;
        ranges[used].file       = vfs_node_retain(vma->vm_file);
        ranges[used].start      = (vma->vm_pgoff * PAGE_4K_SIZE) + overlap_start - vma->start;
        ranges[used].end        = ranges[used].start + overlap_end - overlap_start - 1;
        ranges[used].shared     = (vma->flags & VM_SHARED) != 0;
        ranges[used].writable   = (vma->flags & VM_WRITE) != 0;
        used++;
    }
    spin_unlock(&proc->mmap_lock);

    int result = EOK;
    for (size_t i = 0; i < used; i++) {
        if (ranges[i].file && ranges[i].shared) {
            if (ranges[i].writable) result = vfs_cache_mark_dirty_range(ranges[i].file, ranges[i].start, ranges[i].end);
            if (!result) result = vfs_writeback_range(ranges[i].file, ranges[i].start, ranges[i].end, 0);
            if (!result && (flags & MS_SYNC)) result = vfs_wb_err_claim(ranges[i].file);
        }
        if (ranges[i].file) vfs_close(ranges[i].file);
        if (result) {
            for (size_t j = i + 1; j < used; j++)
                if (ranges[j].file) vfs_close(ranges[j].file);
            break;
        }
    }
    free(ranges);
    return result;
}

/* madvise syscall: validate the mapped range and accept hints as advisory. */
int sys_madvise(uint64_t addr, uint64_t length, uint64_t advice)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (addr & (PAGE_4K_SIZE - 1)) return -EINVAL;
    if (!length) return -EINVAL;
    if (addr > UINT64_MAX - length) return -EINVAL;
    (void)advice;

    uintptr_t start = (uintptr_t)addr;
    uintptr_t end   = ALIGN_UP(start + length, PAGE_4K_SIZE);
    if (end < start || end > PROCESS_USER_STACK_TOP) return -ENOMEM;

    spin_lock(&proc->mmap_lock);
    vm_area_t *vma = proc->mmap_list;
    while (start < end) {
        while (vma && vma->end <= start) vma = vma->next;
        if (!vma || vma->start > start) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
        start = MIN(end, vma->end);
    }
    spin_unlock(&proc->mmap_lock);
    return EOK;
}

/* mlock syscall: validate arguments (pages are already pinned) */
int sys_mlock(uint64_t addr, uint64_t length)
{
    if (!addr || !length) return -EINVAL;

    /* mlock is accepted but pages are already pinned in this kernel */
    return EOK;
}

/* munlock syscall: validate arguments */
int sys_munlock(uint64_t addr, uint64_t length)
{
    if (!addr || !length) return -EINVAL;
    return EOK;
}

/* mlockall syscall: accepted as a no-op */
int sys_mlockall(uint64_t flags)
{
    (void)flags;
    return EOK;
}

/* munlockall syscall: no-op */
int sys_munlockall(void)
{
    return EOK;
}

/* mremap syscall: resize or move a memory mapping */
int64_t sys_mremap(uint64_t old_addr, uint64_t old_len, uint64_t new_len, uint64_t flags, uint64_t new_addr)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (!old_addr || !old_len || !new_len || (old_addr & (PAGE_4K_SIZE - 1))) return -EINVAL;
    if (flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED)) return -EINVAL;
    if ((flags & MREMAP_FIXED) && (!(flags & MREMAP_MAYMOVE) || !new_addr || (new_addr & (PAGE_4K_SIZE - 1)))) return -EINVAL;
    if (old_len > UINT64_MAX - PAGE_4K_SIZE || new_len > UINT64_MAX - PAGE_4K_SIZE) return -EINVAL;

    size_t old_pages = ALIGN_UP(old_len, PAGE_4K_SIZE);
    size_t new_pages = ALIGN_UP(new_len, PAGE_4K_SIZE);
    if (old_addr > UINT64_MAX - old_pages || old_addr + old_pages > PROCESS_USER_STACK_TOP) return -EINVAL;
    if ((flags & MREMAP_FIXED) && (new_addr > UINT64_MAX - new_pages || new_addr + new_pages > PROCESS_USER_STACK_TOP)) return -EINVAL;
    if ((flags & MREMAP_FIXED) && new_addr < old_addr + old_pages && new_addr + new_pages > old_addr) return -EINVAL;

    spin_lock(&proc->mmap_lock);
    vm_area_t *vma = proc->mmap_list;
    while (vma && vma->start != (uintptr_t)old_addr) vma = vma->next;
    if (!vma || vma->end != (uintptr_t)old_addr + old_pages) {
        spin_unlock(&proc->mmap_lock);
        return -EFAULT;
    }
    if (flags & MREMAP_FIXED) {
        spin_unlock(&proc->mmap_lock);
        return -ENOMEM;
    }

    if (new_pages == old_pages) {
        spin_unlock(&proc->mmap_lock);
        return (int64_t)old_addr;
    }
    if (new_pages < old_pages) {
        int result = unmap_physical_pages(proc, (uintptr_t)old_addr + new_pages, old_pages - new_pages);
        if (!result) vma->end = (uintptr_t)old_addr + new_pages;
        spin_unlock(&proc->mmap_lock);
        return result ? result : (int64_t)old_addr;
    }

    /* Extend eager memfd mappings in place when the following range is free. */
    if (vma->vm_file && memfd_is_node(vma->vm_file)) {
        uintptr_t extension_start = (uintptr_t)old_addr + old_pages;
        uintptr_t extension_end   = (uintptr_t)old_addr + new_pages;
        bool      extension_free  = true;
        for (vm_area_t *other = proc->mmap_list; other; other = other->next) {
            if (other != vma && extension_start < other->end && extension_end > other->start) {
                extension_free = false;
                break;
            }
        }

        if (extension_free) {
            uint64_t file_offset = (vma->vm_pgoff * PAGE_4K_SIZE) + old_pages;
            int      result      = memfd_map(vma->vm_file, proc, extension_start, new_pages - old_pages, file_offset, vma->flags);
            if (!result) {
                memfd_vma_release(vma->vm_file, vma->flags);
                vma->end = extension_end;
                spin_unlock(&proc->mmap_lock);
                return (int64_t)old_addr;
            }
            if (!(flags & MREMAP_MAYMOVE)) {
                spin_unlock(&proc->mmap_lock);
                return result;
            }
        } else if (!(flags & MREMAP_MAYMOVE)) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }

        /*
         * A private writable mapping may contain COW pages that no longer
         * match the memfd backing.  Moving it by remapping the file would
         * discard those writes, so only shared memfd VMAs use this fallback.
         */
        if (!(vma->flags & VM_SHARED)) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }

        vfs_node_t vm_file  = vma->vm_file;
        vm_flags_t vm_flags = vma->flags;
        uint64_t   vm_pgoff = vma->vm_pgoff;
        spin_unlock(&proc->mmap_lock);

        uintptr_t target = process_find_free_vma_range(proc, new_pages);
        if (!target) return -ENOMEM;
        int result = memfd_map(vm_file, proc, target, new_pages, vm_pgoff * PAGE_4K_SIZE, vm_flags);
        if (result) return result;

        spin_lock(&proc->mmap_lock);
        vma = proc->mmap_list;
        while (vma && vma->start != (uintptr_t)old_addr) vma = vma->next;
        bool valid = vma && vma->end == (uintptr_t)old_addr + old_pages && vma->vm_file == vm_file && vma->flags == vm_flags && vma->vm_pgoff == vm_pgoff;
        for (vm_area_t *other = proc->mmap_list; valid && other; other = other->next)
            if (other != vma && target < other->end && target + new_pages > other->start) valid = false;

        if (!valid) {
            spin_unlock(&proc->mmap_lock);
            (void)unmap_physical_pages(proc, target, new_pages);
            memfd_vma_release(vm_file, vm_flags);
            return -ENOMEM;
        }

        result = unmap_physical_pages(proc, (uintptr_t)old_addr, old_pages);
        if (result) {
            spin_unlock(&proc->mmap_lock);
            (void)unmap_physical_pages(proc, target, new_pages);
            memfd_vma_release(vm_file, vm_flags);
            return result;
        }

        /* Remove and reinsert the VMA so the process list remains sorted. */
        vm_area_t **link = &proc->mmap_list;
        while (*link && *link != vma) link = &(*link)->next;
        *link      = vma->next;
        vma->start = target;
        vma->end   = target + new_pages;
        link       = &proc->mmap_list;
        while (*link && (*link)->start < vma->start) link = &(*link)->next;
        vma->next = *link;
        *link     = vma;
        memfd_vma_release(vm_file, vm_flags);
        spin_unlock(&proc->mmap_lock);
        return (int64_t)target;
    }

    if (vma->vm_file || vma->vm_private_data || vma->type == VM_REGION_SHM) {
        spin_unlock(&proc->mmap_lock);
        return -ENOMEM;
    }
    uintptr_t extension_start = (uintptr_t)old_addr + old_pages;
    uintptr_t extension_end   = (uintptr_t)old_addr + new_pages;
    for (vm_area_t *other = proc->mmap_list; other; other = other->next) {
        if (other != vma && extension_start < other->end && extension_end > other->start) {
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
    }

    vma->end = (uintptr_t)old_addr + new_pages;
    spin_unlock(&proc->mmap_lock);
    return (int64_t)old_addr;
}

/* mincore syscall: report page residency */
int sys_mincore(uint64_t addr, uint64_t length, uint64_t vec)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (!vec) return -EFAULT;

    size_t   pages = ALIGN_UP(length, PAGE_4K_SIZE) / PAGE_4K_SIZE;
    uint8_t *residency;

    residency = malloc(pages);
    if (!residency) return -ENOMEM;

    for (size_t i = 0; i < pages; i++) {
        uintptr_t phys = walk_page_tables(proc->user_page_dir, (uintptr_t)addr + (i * PAGE_4K_SIZE));
        residency[i]   = (phys && phys != (uintptr_t)-1) ? 1 : 0;
    }

    int ret = copy_to_user((void *)vec, residency, pages) ? -EFAULT : EOK;
    free(residency);
    return ret;
}
