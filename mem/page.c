/*
 *
 *      page.c
 *      Memory pages
 *
 *      2025/2/16 By XIAOYI12
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/cpuid.h>
#include <arch/cpu/eflags.h>
#include <arch/cpu/smp.h>
#include <arch/interrupts/exception_entry.h>
#include <arch/misc/common.h>
#include <arch/tables/idt.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/printk.h>
#include <libs/std/string.h>
#include <mem/frame.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <mem/swap.h>
#include <process/process.h>
#include <process/sched.h>

page_directory_t         kernel_page_dir;
static page_directory_t  switching_directory;
static page_huge_stats_t page_huge_stats;

/* Page enable global tlb. */
static void page_enable_global_tlb(void);

/* Page huge get stats. */
void page_huge_get_stats(page_huge_stats_t *stats)
{
    if (!stats) return;
    stats->mapped_2m   = __atomic_load_n(&page_huge_stats.mapped_2m, __ATOMIC_RELAXED);
    stats->faults_2m   = __atomic_load_n(&page_huge_stats.faults_2m, __ATOMIC_RELAXED);
    stats->fallback_2m = __atomic_load_n(&page_huge_stats.fallback_2m, __ATOMIC_RELAXED);
    stats->splits_2m   = __atomic_load_n(&page_huge_stats.splits_2m, __ATOMIC_RELAXED);
}

/* Page huge stat fault. */
void page_huge_stat_fault(void)
{
    __atomic_fetch_add(&page_huge_stats.faults_2m, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&page_huge_stats.mapped_2m, 1, __ATOMIC_RELAXED);
}

/* Page huge stat fallback. */
void page_huge_stat_fallback(void)
{
    __atomic_fetch_add(&page_huge_stats.fallback_2m, 1, __ATOMIC_RELAXED);
}

/* directory->lock serializes updates; procfs reads the counter locklessly. */
static void page_resident_add_locked(page_directory_t *directory, uint64_t pages)
{
    __atomic_add_fetch(&directory->resident_pages, pages, __ATOMIC_RELAXED);
}

/* Page resident sub locked. */
static void page_resident_sub_locked(page_directory_t *directory, uint64_t pages)
{
    uint64_t resident = __atomic_load_n(&directory->resident_pages, __ATOMIC_RELAXED);
    __atomic_store_n(&directory->resident_pages, resident >= pages ? resident - pages : 0, __ATOMIC_RELAXED);
}

/* Page resident transition locked. */
static void page_resident_transition_locked(page_directory_t *directory, uint64_t addr, uint64_t old_value, uint64_t new_value, uint64_t pages)
{
    if (((addr >> 39) & 0x1ff) >= 256) return;
    bool old_resident = (old_value & (PTE_PRESENT | PTE_USER)) == (PTE_PRESENT | PTE_USER);
    bool new_resident = (new_value & (PTE_PRESENT | PTE_USER)) == (PTE_PRESENT | PTE_USER);
    if (new_resident && !old_resident) {
        page_resident_add_locked(directory, pages);
    } else if (old_resident && !new_resident) {
        page_resident_sub_locked(directory, pages);
    }
}

typedef struct {
        page_table_entry_t *entry;
        uint64_t            value;
        uint64_t            mask;
        size_t              size;
        size_t              frame_count;
        uintptr_t           base;
} cow_fault_leaf_t;

/* Page fault handling */
__attribute__((used)) void page_fault_handle_frame(exception_frame_t *frame, uint32_t vector)
{
    (void)vector;
    disable_intr();

    uint64_t faulting_address;
    __asm__ volatile("mov %%cr2, %0" : "=r"(faulting_address));

    uint64_t    error_code = frame->error_code;
    uint64_t    present    = error_code & 0x1;  // Page exists, access violated protection
    uint64_t    rw         = error_code & 0x2;  // Write access
    uint64_t    reserved   = error_code & 0x8;  // Reserved bits were set
    uint64_t    id         = error_code & 0x10; // Instruction fetch
    bool        user       = user_mode(frame);
    const char *pf_msg     = present ? "Protection" : "NotPresent";

    if (reserved) {
        pf_msg = "Reserved";
    } else if (id) {
        pf_msg = "InstructionFetch";
    } else if (rw && present) {
        pf_msg = "ReadOnly";
    }

    /*
     * copy_{to,from}_user() deliberately accesses the user virtual address
     * through the current hardware page table.  Resolve ordinary demand/COW
     * faults just like a ring-3 access.  A nofault copy, or an invalid range,
     * returns -EFAULT through the assembly fixup instead of panicking the
     * kernel.
     */
    task_t *fault_task = current_task();
    if (!user && !reserved && !id && fault_task && fault_task->uaccess_fault_resume && faulting_address && faulting_address < PROCESS_USER_STACK_TOP) {
        process_t *proc = fault_task->process;
        if (!fault_task->uaccess_fault_nofault && proc && proc->user_page_dir) {
            if (present && rw && page_resolve_write_fault(proc, faulting_address) == 0) return;
            if (!present && process_demand_fault(proc, faulting_address, rw, 0) == 0) return;
        }
        frame->rax = (uint64_t)(int64_t)-EFAULT;
        frame->rip = fault_task->uaccess_fault_resume;
        return;
    }

    if (user) {
        process_t *proc = process_current();
        if (proc) {
            if (present && rw && !reserved && proc->user_page_dir && page_resolve_write_fault(proc, faulting_address) == 0) return;
            if (!present && !reserved && proc->user_page_dir && process_demand_fault(proc, faulting_address, rw, id) == 0) return;

            exception_deliver_signal(frame, SIGSEGV, present ? SEGV_ACCERR : SEGV_MAPERR, faulting_address, pf_msg, false);
            return;
        }
    }

    carry_error_code = 1; // #PF always pushes an error code.
    panic("PAGE_FAULT-%s-Address: 0x%016llx", pf_msg, (faulting_address));
}

/* Determine whether the page table entry maps a huge page */
int is_huge_page(page_table_entry_t *entry)
{
    return ((entry->value) & PTE_HUGE) != 0;
}

/* Enable paging with a phys page directory address */
void enable_paging(uintptr_t page_directory_phys)
{
    uint64_t cr3_val = page_directory_phys;
    __asm__ volatile("mfence\n\t"
                     "mov %0, %%cr3\n\t"
                     "mov %%cr0, %%rax\n\t"
                     /* PG + WP: supervisor writes to a read-only user PTE must fault so copy_to_user() cannot bypass COW. */
                     "orl $0x80010000, %%eax\n\t"
                     "mov %%rax, %%cr0\n\t"
                     "jmp 1f\n\t"
                     "1:\n\t"
                     "mov %%cr3, %%rax\n\t"
                     "mov %%rax, %%cr3\n\t"
                     :
                     : "r"(cr3_val)
                     : "rax", "memory");
    page_enable_global_tlb();
}

/* Clear all entries in a memory page table */
void page_table_clear(page_table_t *table)
{
    for (int i = 0; i < 512; i++) table->entries[i].value = 0;
}

/* Create a memory page table */
page_table_t *page_table_create(page_table_entry_t *entry)
{
    if (!entry->value) {
        uint64_t frame = alloc_frames(1);
        if (!frame) return NULL;
        entry->value        = frame | PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
        page_table_t *table = (page_table_t *)phys_to_virt(entry->value & PAGE_4K_MASK);
        page_table_clear(table);
        return table;
    }
    page_table_t *table = (page_table_t *)phys_to_virt(entry->value & PAGE_4K_MASK);
    return table;
}

/* Returns the kernel's page directory */
page_directory_t *get_kernel_pagedir(void)
{
    return &kernel_page_dir;
}

/* Returns the page directory of the current process */
page_directory_t *get_current_directory(void)
{
    cpu_processor_t  *cpu = get_current_cpu();
    page_directory_t *dir = cpu ? __atomic_load_n(&cpu->active_directory, __ATOMIC_ACQUIRE) : NULL;
    return dir && dir != &switching_directory ? dir : &kernel_page_dir;
}

/* Return true if another CPU may reference this directory. */
static bool user_directory_remote(page_directory_t *directory)
{
    uint32_t count = get_cpu_count();
    if (count <= 1) return false;

    uint32_t self = percpu_gs_cpu_id();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint32_t i = 0; i < count; i++) {
        if (i == self) continue;
        const cpu_processor_t *cpu = get_cpu_processor(i);
        if (!cpu) return true;
        page_directory_t *active = __atomic_load_n(&cpu->active_directory, __ATOMIC_ACQUIRE);
        if (active == directory || active == &switching_directory) return true;
    }
    return false;
}

/* Flush other CPUs' user TLB entries if they use this directory. */
void page_sync_remote_user_mappings(page_directory_t *directory)
{
    if (user_directory_remote(directory)) flush_tlb_all();
}

/* Invalidate a directory's TLB entries locally or on other CPUs. */
static void invalidate_user_directory(page_directory_t *directory)
{
    if (user_directory_remote(directory)) {
        flush_tlb_all();
    } else if (get_current_directory() == directory) {
        uint64_t cr3 = get_cr3();
        __asm__ volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
    }
}

/* Return the address mask for a leaf mapping at the given level. */
static uint64_t leaf_address_mask(int level)
{
    if (level == 3) return PAGE_1G_MASK;
    if (level == 2) return PAGE_2M_MASK;
    return PAGE_4K_MASK;
}

/* Return the number of 4 KiB frames backing a leaf at the given level. */
static size_t leaf_frame_count(int level)
{
    if (level == 3) return PAGE_1G_SIZE / PAGE_4K_SIZE;
    if (level == 2) return PAGE_2M_SIZE / PAGE_4K_SIZE;
    return 1;
}

/* Convert a writable leaf to COW unless it is explicitly shared. */
static uint64_t cow_leaf_value(uint64_t value)
{
    if ((value & PTE_WRITEABLE) && !(value & PTE_SHARED)) return (value & ~PTE_WRITEABLE) | PTE_COW;
    return value;
}

/* Find a contiguous run of leaf frames in either direction. */
static int leaf_frame_run(const page_table_t *table, int first, uint64_t *base)
{
    int end = first + 1;
    if (end == 512) return 1;

    uint64_t next = __atomic_load_n(&table->entries[end].value, __ATOMIC_RELAXED);
    if (!(next & PTE_PRESENT)) return 1;

    int64_t step = (int64_t)(next & PAGE_4K_MASK) - (int64_t)*base;
    if (step != (int64_t)PAGE_4K_SIZE && step != -(int64_t)PAGE_4K_SIZE) return 1;

    uint64_t last = next & PAGE_4K_MASK;
    while (++end < 512) {
        next = __atomic_load_n(&table->entries[end].value, __ATOMIC_RELAXED);
        if (!(next & PTE_PRESENT) || (next & PAGE_4K_MASK) != last + step) break;
        last = next & PAGE_4K_MASK;
    }
    if (step < 0) *base = last;

    return end - first;
}

/* Release every frame referenced by a page table subtree. */
static void destroy_table(page_table_t *table, int level)
{
    for (int i = 0; i < 512; i++) {
        uint64_t value = table->entries[i].value;
        if (!value) continue;
        if (!(value & PTE_PRESENT)) {
            if (level == 1 && swap_entry_is_swap(value)) (void)swap_entry_release_pte(value);
        } else if (level == 1) {
            uint64_t base  = value & PAGE_4K_MASK;
            int      count = leaf_frame_run(table, i, &base);

            /* Fall back if the run includes a non-allocator frame. */
            if (frame_release_range(base, count) && count > 1) {
                for (int j = 0; j < count; j++) (void)frame_release_range(base + (j * PAGE_4K_SIZE), 1);
            }
            i += count - 1;
        } else if (value & PTE_HUGE) {
            (void)frame_release_range(value & leaf_address_mask(level), leaf_frame_count(level));
        } else {
            destroy_table(phys_to_virt(value & PAGE_4K_MASK), level - 1);
        }
    }

    (void)frame_release_range((uint64_t)virt_to_phys((uint64_t)table) & PAGE_4K_MASK, 1);
}

/* Release the lower half (user space) of a page directory. */
static void destroy_user_entries(page_directory_t *directory)
{
    page_table_t *pml4 = directory->table;
    if (!pml4) return;

    for (int i = 0; i < 256; i++) {
        uint64_t value = pml4->entries[i].value;
        if (!(value & PTE_PRESENT)) {
            pml4->entries[i].value = 0;
            continue;
        }
        if (!(value & PTE_HUGE)) {
            page_table_t *pdpt = phys_to_virt(value & PAGE_4K_MASK);
            destroy_table(pdpt, 3);
        }
        pml4->entries[i].value = 0;
    }
}

/* Copy a table subtree for fork, retaining frames and COW-marking leaves. */
static int clone_table_cow(page_table_t *destination, page_table_t *source, int level, bool *protected)
{
    for (int i = 0; i < 512; i++) {
        uint64_t value = __atomic_load_n(&source->entries[i].value, __ATOMIC_ACQUIRE);
        if (!value) continue;

        int count = 1;
        if (!(value & PTE_PRESENT)) {
            if (level != 1 || !swap_entry_is_swap(value)) continue;
            if (swap_entry_retain_pte(value)) return -ENOMEM;
        } else if (level == 1) {
            uint64_t base = value & PAGE_4K_MASK;
            count         = leaf_frame_run(source, i, &base);
            if (frame_retain_range(base, count)) return -ENOMEM;
        } else if (value & PTE_HUGE) {
            if (frame_retain_range(value & leaf_address_mask(level), leaf_frame_count(level))) return -ENOMEM;
        } else {
            uint64_t table_frame = alloc_frames(1);
            if (!table_frame) return -ENOMEM;
            page_table_t *next = phys_to_virt(table_frame);
            page_table_clear(next);

            /* Keep partially populated subtrees linked for root rollback. */
            destination->entries[i].value = table_frame | (value & ~PAGE_4K_MASK);
            if (clone_table_cow(next, phys_to_virt(value & PAGE_4K_MASK), level - 1, protected)) return -ENOMEM;
            continue;
        }
        for (int j = i; j < i + count; j++) {
            page_table_entry_t *entry     = &source->entries[j];
            value                         = __atomic_load_n(&entry->value, __ATOMIC_RELAXED);
            uint64_t cow                  = cow_leaf_value(value);
            destination->entries[j].value = cow;
            if (cow != value) {
                /* Preserve accessed/dirty bits set by the hardware. */
                while (!__atomic_compare_exchange_n(&entry->value, &value, cow, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) cow = cow_leaf_value(value);
                if (value & PTE_PRESENT) *protected = true;
            }
        }
        i += count - 1;
    }
    return 0;
}

/* Copy the parent's user space into a fresh child directory under COW. */
int page_clone_user_cow(page_directory_t *child, page_directory_t *parent)
{
    if (!child || !child->table || !parent || !parent->table || child == parent) return -EINVAL;

    bool protected = false;
    spin_lock(&parent->lock);
    spin_lock(&child->lock);

    for (int i = 0; i < 256; i++) {
        if (child->table->entries[i].value) {
            spin_unlock(&child->lock);
            spin_unlock(&parent->lock);
            return -EINVAL;
        }
    }
    __atomic_store_n(&child->resident_pages, 0, __ATOMIC_RELAXED);

    for (int i = 0; i < 256; i++) {
        uint64_t value = __atomic_load_n(&parent->table->entries[i].value, __ATOMIC_ACQUIRE);
        if (!(value & PTE_PRESENT)) continue;
        if (value & PTE_HUGE) goto rollback;

        uint64_t table_frame = alloc_frames(1);
        if (!table_frame) goto rollback;
        page_table_t *pdpt = phys_to_virt(table_frame);
        page_table_clear(pdpt);
        child->table->entries[i].value = table_frame | (value & ~PAGE_4K_MASK);
        if (clone_table_cow(pdpt, phys_to_virt(value & PAGE_4K_MASK), 3, &protected)) goto rollback;
    }

    /* Drop parent writable translations after COW marking. */
    if (protected) invalidate_user_directory(parent);
    __atomic_store_n(&child->resident_pages, __atomic_load_n(&parent->resident_pages, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    spin_unlock(&child->lock);
    spin_unlock(&parent->lock);
    return 0;
rollback:
    /* The parent may be partially COW-marked; flush before rollback. */
    if (protected) invalidate_user_directory(parent);
    destroy_user_entries(child);
    __atomic_store_n(&child->resident_pages, 0, __ATOMIC_RELAXED);
    spin_unlock(&child->lock);
    spin_unlock(&parent->lock);
    return -ENOMEM;
}

/* Locate the leaf mapping covering addr, filling in its frame and size. */
static int find_cow_leaf(page_directory_t *directory, uintptr_t addr, cow_fault_leaf_t *leaf)
{
    if (((addr >> 39) & 0x1ff) >= 256) return -EFAULT;

    page_table_t *table = directory->table;
    uint64_t      value = table->entries[(addr >> 39) & 0x1ff].value;
    if (!(value & PTE_PRESENT) || (value & PTE_HUGE)) return -EFAULT;
    table = phys_to_virt(value & PAGE_4K_MASK);

    leaf->entry = &table->entries[(addr >> 30) & 0x1ff];
    leaf->value = __atomic_load_n(&leaf->entry->value, __ATOMIC_ACQUIRE);
    if (!(leaf->value & PTE_PRESENT)) return -EFAULT;
    if (leaf->value & PTE_HUGE) {
        leaf->mask        = PAGE_1G_MASK;
        leaf->size        = PAGE_1G_SIZE;
        leaf->frame_count = PAGE_1G_SIZE / PAGE_4K_SIZE;
        leaf->base        = ALIGN_DOWN(addr, PAGE_1G_SIZE);
        return 0;
    }
    table = phys_to_virt(leaf->value & PAGE_4K_MASK);

    leaf->entry = &table->entries[(addr >> 21) & 0x1ff];
    leaf->value = __atomic_load_n(&leaf->entry->value, __ATOMIC_ACQUIRE);
    if (!(leaf->value & PTE_PRESENT)) return -EFAULT;
    if (leaf->value & PTE_HUGE) {
        leaf->mask        = PAGE_2M_MASK;
        leaf->size        = PAGE_2M_SIZE;
        leaf->frame_count = PAGE_2M_SIZE / PAGE_4K_SIZE;
        leaf->base        = ALIGN_DOWN(addr, PAGE_2M_SIZE);
        return 0;
    }
    table = phys_to_virt(leaf->value & PAGE_4K_MASK);

    leaf->entry       = &table->entries[(addr >> 12) & 0x1ff];
    leaf->value       = __atomic_load_n(&leaf->entry->value, __ATOMIC_ACQUIRE);
    leaf->mask        = PAGE_4K_MASK;
    leaf->size        = PAGE_4K_SIZE;
    leaf->frame_count = 1;
    leaf->base        = ALIGN_DOWN(addr, PAGE_4K_SIZE);
    return (leaf->value & PTE_PRESENT) ? 0 : -EFAULT;
}

/* Return the 4 KiB PTE for addr, or NULL if any upper level is huge/absent. */
static page_table_entry_t *find_4k_pte(page_directory_t *directory, uintptr_t addr)
{
    if (!directory || !directory->table || ((addr >> 39) & 0x1ff) >= 256) return NULL;
    page_table_t *table = directory->table;
    uint64_t      value = table->entries[(addr >> 39) & 0x1ff].value;
    if (!(value & PTE_PRESENT) || (value & PTE_HUGE)) return NULL;
    table = phys_to_virt(value & PAGE_4K_MASK);
    value = table->entries[(addr >> 30) & 0x1ff].value;
    if (!(value & PTE_PRESENT) || (value & PTE_HUGE)) return NULL;
    table = phys_to_virt(value & PAGE_4K_MASK);
    value = table->entries[(addr >> 21) & 0x1ff].value;
    if (!(value & PTE_PRESENT) || (value & PTE_HUGE)) return NULL;
    table = phys_to_virt(value & PAGE_4K_MASK);
    return &table->entries[(addr >> 12) & 0x1ff];
}

/* Return the writable VMA covering addr (mmap_lock held). */
static vm_area_t *process_writable_vma_locked(process_t *proc, uintptr_t addr)
{
    vm_area_t *vma = proc->mmap_list;
    while (vma && vma->end <= addr) vma = vma->next;
    if (!vma || vma->start > addr || addr >= vma->end || !(vma->flags & VM_WRITE)) return NULL;
    return vma;
}

/*
 * Reconcile a write-protection fault with its VMA.
 *
 * A present write fault is not necessarily a new COW operation: another CPU
 * may already have made the leaf writable while this CPU still has the old
 * read-only translation cached.  The VMA is the permission authority.  Once
 * it confirms VM_WRITE, retry writable leaves after a local invalidation,
 * unshare private referenced frames, and repair read-only leaves whose
 * software COW marker was lost during a concurrent permission update.
 */
int page_resolve_write_fault(process_t *proc, uintptr_t addr)
{
    page_directory_t *directory = proc ? proc->user_page_dir : NULL;
    if (!directory || !directory->table) return -EINVAL;

    for (;;) {
        spin_lock(&proc->mmap_lock);
        vm_area_t *vma = process_writable_vma_locked(proc, addr);
        if (!vma) {
            spin_unlock(&proc->mmap_lock);
            return -EFAULT;
        }
        spin_lock(&directory->lock);
        cow_fault_leaf_t leaf;
        if (find_cow_leaf(directory, addr, &leaf) || !(leaf.value & PTE_USER)) {
            spin_unlock(&directory->lock);
            spin_unlock(&proc->mmap_lock);
            return -EFAULT;
        }

        /* The PTE won the race; invalidate this CPU's stale read-only TLB. */
        if (leaf.value & PTE_WRITEABLE) {
            flush_tlb(leaf.base);
            spin_unlock(&directory->lock);
            spin_unlock(&proc->mmap_lock);
            return 0;
        }

        uint64_t old_frame = leaf.value & leaf.mask;
        bool     shared    = (vma->flags & VM_SHARED) || (leaf.value & PTE_SHARED);
        int      sole      = 1;
        for (size_t i = 0; i < leaf.frame_count; i++) {
            if (frame_refcount(old_frame + (i * PAGE_4K_SIZE)) != 1) {
                sole = 0;
                break;
            }
        }

        uint64_t replacement_flags = (leaf.value & ~leaf.mask & ~PTE_COW) | PTE_WRITEABLE;
        if (shared) replacement_flags |= PTE_SHARED;
        if (shared || sole) {
            __atomic_store_n(&leaf.entry->value, old_frame | replacement_flags, __ATOMIC_RELEASE);

            /* A stale read-only translation is safe; the next write faults again. */
            flush_tlb(leaf.base);
            spin_unlock(&directory->lock);
            spin_unlock(&proc->mmap_lock);
            return 0;
        }
        if (frame_retain_range(old_frame, leaf.frame_count)) {
            spin_unlock(&directory->lock);
            spin_unlock(&proc->mmap_lock);
            return -ENOMEM;
        }
        spin_unlock(&directory->lock);
        spin_unlock(&proc->mmap_lock);

        frame_reclaim_if_needed(leaf.frame_count);
        uint64_t new_frame;
        if (leaf.size == PAGE_1G_SIZE) {
            new_frame = alloc_frames_1G(1);
        } else if (leaf.size == PAGE_2M_SIZE) {
            new_frame = alloc_frames_2M(1);
        } else {
            new_frame = alloc_frames(1);
        }

        if (!new_frame) {
            (void)frame_release_range(old_frame, leaf.frame_count);
            return -ENOMEM;
        }
        memcpy(phys_to_virt(new_frame), phys_to_virt(old_frame), leaf.size);

        spin_lock(&proc->mmap_lock);
        if (!process_writable_vma_locked(proc, addr)) {
            spin_unlock(&proc->mmap_lock);
            (void)frame_release_range(new_frame, leaf.frame_count);
            (void)frame_release_range(old_frame, leaf.frame_count);
            return -EFAULT;
        }
        spin_lock(&directory->lock);
        cow_fault_leaf_t current;
        int              current_result = find_cow_leaf(directory, addr, &current);
        if (!current_result && current.entry == leaf.entry && current.value == leaf.value) {
            __atomic_exchange_n(&current.entry->value, (new_frame & leaf.mask) | replacement_flags, __ATOMIC_ACQ_REL);
            if (user_directory_remote(directory))
                flush_tlb_all();
            else
                flush_tlb(leaf.base);
            spin_unlock(&directory->lock);
            spin_unlock(&proc->mmap_lock);

            /* Drop both the replaced mapping and the temporary copy retain. */
            (void)frame_release_range(old_frame, leaf.frame_count);
            (void)frame_release_range(old_frame, leaf.frame_count);
            return 0;
        }

        int already_resolved = !current_result && (current.value & PTE_WRITEABLE);
        int retry            = !current_result && !(current.value & PTE_WRITEABLE);
        spin_unlock(&directory->lock);
        spin_unlock(&proc->mmap_lock);
        (void)frame_release_range(new_frame, leaf.frame_count);
        (void)frame_release_range(old_frame, leaf.frame_count);
        if (already_resolved) {
            flush_tlb(current.base);
            return 0;
        }
        if (!retry) return -EFAULT;
    }
}

/* Keep the historical API for existing kernel write helpers. */
int page_resolve_cow_fault(process_t *proc, uintptr_t addr)
{
    return page_resolve_write_fault(proc, addr);
}

/* Tear down the user half of a page directory and release its frames. */
void page_destroy_user_space(page_directory_t *directory)
{
    if (!directory || !directory->table) return;
    spin_lock(&directory->lock);

    /* Flush remote users before freeing table frames. */
    invalidate_user_directory(directory);
    page_table_t *root = directory->table;
    destroy_user_entries(directory);
    __atomic_store_n(&directory->resident_pages, 0, __ATOMIC_RELAXED);
    directory->table = NULL;
    (void)frame_release_range((uint64_t)virt_to_phys((uint64_t)root) & PAGE_4K_MASK, 1);
    spin_unlock(&directory->lock);
}

/* Recursively copy memory page tables */
void copy_page_table_recursive(page_table_t *source_table, page_table_t *new_table, int level)
{
    if (!level) {
        for (int i = 0; i < 512; i++) new_table->entries[i].value = source_table->entries[i].value;
        return;
    }
    for (int i = 0; i < 512; i++) {
        if (!source_table->entries[i].value) {
            new_table->entries[i].value = 0;
            continue;
        }
        page_table_t *source_next_level = (page_table_t *)phys_to_virt(source_table->entries[i].value & PAGE_4K_MASK);
        page_table_t *new_next_level    = page_table_create(&(new_table->entries[i]));
        new_table->entries[i].value     = (uint64_t)new_next_level | (source_table->entries[i].value & 0xfff);
        copy_page_table_recursive(source_next_level, new_next_level, level - 1);
    }
}

/* Recursively free memory page tables */
void free_page_table_recursive(page_table_t *table, int level)
{
    uint64_t virtual_address  = (uint64_t)table;
    uint64_t physical_address = (uint64_t)virt_to_phys(virtual_address);

    if (!level) {
        free_frame(physical_address & PAGE_4K_MASK);
        return;
    }
    for (int i = 0; i < 512; i++) {
        page_table_entry_t *entry = &table->entries[i];
        if (entry->value == 0 || is_huge_page(entry)) continue;
        if (level == 1) {
            if (entry->value & PTE_PRESENT && entry->value & PTE_WRITEABLE && entry->value & PTE_USER) free_frame(entry->value & PAGE_4K_MASK);
        } else {
            free_page_table_recursive(phys_to_virt(entry->value & PAGE_4K_MASK), level - 1);
        }
    }
    free_frame(physical_address & PAGE_4K_MASK);
}

/* Clone a page directory */
page_directory_t *clone_directory(page_directory_t *src)
{
    if (!src || !src->table) return NULL;

    page_directory_t *new_directory = malloc(sizeof(page_directory_t));
    if (!new_directory) return NULL;

    uint64_t frame = alloc_frames(1);
    if (frame == 0) {
        free(new_directory);
        return 0;
    }
    new_directory->table          = (page_table_t *)phys_to_virt(frame);
    new_directory->lock.lock      = 0;
    new_directory->lock.rflags    = 0;
    new_directory->resident_pages = 0;
    page_table_clear(new_directory->table);
    for (int i = 256; i < 512; i++) new_directory->table->entries[i] = src->table->entries[i];

    if (page_clone_user_cow(new_directory, src)) {
        page_destroy_user_space(new_directory);
        free(new_directory);
        return NULL;
    }

    /* Shootdown already synchronized all CPUs inside page_clone_user_cow(). */
    return new_directory;
}

/* Free a page directory */
void free_directory(page_directory_t *dir)
{
    if (!dir) return;
    page_destroy_user_space(dir);
    free(dir);
}

/* Map addr to frame, creating upper levels as needed; rollback on failure. */
static int page_map_to_status(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags, int require_empty)
{
    if (!directory || !directory->table || !frame) return -EINVAL;
    if (((addr >> 39) & 0x1ff) >= 256) flags |= PTE_GLOBAL;
    spin_lock(&directory->lock);

    uint64_t l4_index = (((addr >> 39)) & 0x1ff);
    uint64_t l3_index = (((addr >> 30)) & 0x1ff);
    uint64_t l2_index = (((addr >> 21)) & 0x1ff);
    uint64_t l1_index = (((addr >> 12)) & 0x1ff);

    page_table_entry_t *created_entries[3] = {0};
    uint64_t            created_frames[3]  = {0};
    size_t              created_count      = 0;
    page_table_t       *l4_table           = directory->table;
    page_table_entry_t *l4_entry           = &l4_table->entries[l4_index];
    if (l4_entry->value & PTE_HUGE) goto rollback;
    if (!(l4_entry->value & PTE_PRESENT)) {
        uint64_t table_frame = alloc_frames(1);
        if (!table_frame) goto rollback;
        page_table_clear(phys_to_virt(table_frame));
        l4_entry->value                 = table_frame | PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
        created_entries[created_count]  = l4_entry;
        created_frames[created_count++] = table_frame;
    }
    page_table_t *l3_table = phys_to_virt(l4_entry->value & PAGE_4K_MASK);

    page_table_entry_t *l3_entry = &l3_table->entries[l3_index];
    if (l3_entry->value & PTE_HUGE) goto rollback;
    if (!(l3_entry->value & PTE_PRESENT)) {
        uint64_t table_frame = alloc_frames(1);
        if (!table_frame) goto rollback;
        page_table_clear(phys_to_virt(table_frame));
        l3_entry->value                 = table_frame | PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
        created_entries[created_count]  = l3_entry;
        created_frames[created_count++] = table_frame;
    }
    page_table_t *l2_table = phys_to_virt(l3_entry->value & PAGE_4K_MASK);

    page_table_entry_t *l2_entry = &l2_table->entries[l2_index];
    if (l2_entry->value & PTE_HUGE) goto rollback;
    if (!(l2_entry->value & PTE_PRESENT)) {
        uint64_t table_frame = alloc_frames(1);
        if (!table_frame) goto rollback;
        page_table_clear(phys_to_virt(table_frame));
        l2_entry->value                 = table_frame | PTE_PRESENT | PTE_WRITEABLE | PTE_USER;
        created_entries[created_count]  = l2_entry;
        created_frames[created_count++] = table_frame;
    }
    page_table_t *l1_table = phys_to_virt(l2_entry->value & PAGE_4K_MASK);

    uint64_t old_value = l1_table->entries[l1_index].value;
    if (old_value & PTE_PRESENT) {
        if (require_empty || (old_value & PAGE_4K_MASK) != (frame & PAGE_4K_MASK)) goto rollback;
        if (old_value & PTE_SHARED) flags |= PTE_SHARED;
        if ((old_value & PTE_COW) && (flags & PTE_WRITEABLE) && !(flags & PTE_SHARED)) flags = (flags & ~PTE_WRITEABLE) | PTE_COW;
        if ((flags & PTE_WRITEABLE) && !(flags & PTE_SHARED) && frame_refcount(frame & PAGE_4K_MASK) > 1) flags = (flags & ~PTE_WRITEABLE) | PTE_COW;
    }
    uint64_t new_value                = (frame & PAGE_4K_MASK) | flags;
    l1_table->entries[l1_index].value = new_value;
    page_resident_transition_locked(directory, addr, old_value, new_value, 1);

    /* x86 does not cache non-present translations. */
    if (old_value || !(flags & PTE_USER) || get_cpu_count() != 1) flush_tlb(addr);
    spin_unlock(&directory->lock);
    return 0;
rollback:
    while (created_count) {
        created_count--;
        created_entries[created_count]->value = 0;
        (void)frame_release_range(created_frames[created_count], 1);
    }
    spin_unlock(&directory->lock);
    return -ENOMEM;
}

/* Maps a virtual address to a physical frame using 4KB pages */
void page_map_to(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    (void)page_map_to_status(directory, addr, frame, flags, 0);
}

/* Map addr to frame, failing if the leaf is already mapped. */
int page_map_new_to(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    return page_map_to_status(directory, addr, frame, flags, 1);
}

/* Check that addr is user-accessible with the given permissions. */
int page_user_accessible(page_directory_t *directory, uintptr_t addr, int write, int exec)
{
    if (!directory || !directory->table) return 0;
    spin_lock(&directory->lock);
    cow_fault_leaf_t leaf;
    int accessible = find_cow_leaf(directory, addr, &leaf) == 0 && (leaf.value & PTE_USER) && (!write || (leaf.value & (PTE_WRITEABLE | PTE_COW))) && (!exec || !(leaf.value & PTE_NO_EXECUTE));
    spin_unlock(&directory->lock);
    return accessible;
}

/* Advance to the next span-aligned boundary within the mapped range. */
static uintptr_t page_range_next(uintptr_t address, uintptr_t end, uintptr_t span)
{
    uintptr_t next = (address | (span - 1)) + 1;
    if (next <= address || next > end) return end;
    return next;
}

/* Count mapped user pages without taking the page-directory lock per 4 KiB. */
uint64_t page_count_present_range(page_directory_t *directory, uintptr_t start, uintptr_t end)
{
    if (!directory || !directory->table || start >= end) return 0;
    start = ALIGN_DOWN(start, PAGE_4K_SIZE);
    end   = ALIGN_UP(end, PAGE_4K_SIZE);

    uint64_t  pages  = 0;
    uintptr_t cursor = start;
    spin_lock(&directory->lock);
    while (cursor < end) {
        page_table_t *l4  = directory->table;
        uint64_t      l4e = l4->entries[(cursor >> 39) & 0x1ff].value;
        if (!(l4e & PTE_PRESENT) || (l4e & PTE_HUGE)) {
            cursor = page_range_next(cursor, end, 1ULL << 39);
            continue;
        }

        page_table_t *l3  = phys_to_virt(l4e & PAGE_4K_MASK);
        uint64_t      l3e = l3->entries[(cursor >> 30) & 0x1ff].value;
        if (!(l3e & PTE_PRESENT)) {
            cursor = page_range_next(cursor, end, PAGE_1G_SIZE);
            continue;
        }
        if (l3e & PTE_HUGE) {
            uintptr_t next = page_range_next(cursor, end, PAGE_1G_SIZE);
            if (l3e & PTE_USER) pages += (next - cursor) / PAGE_4K_SIZE;
            cursor = next;
            continue;
        }

        page_table_t *l2  = phys_to_virt(l3e & PAGE_4K_MASK);
        uint64_t      l2e = l2->entries[(cursor >> 21) & 0x1ff].value;
        if (!(l2e & PTE_PRESENT)) {
            cursor = page_range_next(cursor, end, PAGE_2M_SIZE);
            continue;
        }
        if (l2e & PTE_HUGE) {
            uintptr_t next = page_range_next(cursor, end, PAGE_2M_SIZE);
            if (l2e & PTE_USER) pages += (next - cursor) / PAGE_4K_SIZE;
            cursor = next;
            continue;
        }

        page_table_t *l1  = phys_to_virt(l2e & PAGE_4K_MASK);
        uint64_t      l1e = l1->entries[(cursor >> 12) & 0x1ff].value;
        if ((l1e & (PTE_PRESENT | PTE_USER)) == (PTE_PRESENT | PTE_USER)) pages++;
        cursor += PAGE_4K_SIZE;
    }
    spin_unlock(&directory->lock);
    return pages;
}

/* RSS is maintained on mapping transitions, so frequent /proc reads are O(1). */
uint64_t page_count_resident(page_directory_t *directory)
{
    if (!directory) return 0;
    return __atomic_load_n(&directory->resident_pages, __ATOMIC_ACQUIRE);
}

/* Remove the 4 KiB mapping at addr and return its frame, or 0 if unmapped. */
uint64_t page_unmap(page_directory_t *directory, uint64_t addr)
{
    if (!directory || !directory->table) return 0;
    spin_lock(&directory->lock);

    uint64_t l4_index = (addr >> 39) & 0x1ff;
    uint64_t l3_index = (addr >> 30) & 0x1ff;
    uint64_t l2_index = (addr >> 21) & 0x1ff;
    uint64_t l1_index = (addr >> 12) & 0x1ff;

    page_table_t *l4  = directory->table;
    uint64_t      l4e = l4->entries[l4_index].value;
    if (!(l4e & PTE_PRESENT) || (l4e & PTE_HUGE)) goto not_mapped;
    page_table_t *l3  = phys_to_virt(l4e & PAGE_4K_MASK);
    uint64_t      l3e = l3->entries[l3_index].value;
    if (!(l3e & PTE_PRESENT) || (l3e & PTE_HUGE)) goto not_mapped;
    page_table_t *l2  = phys_to_virt(l3e & PAGE_4K_MASK);
    uint64_t      l2e = l2->entries[l2_index].value;
    if (!(l2e & PTE_PRESENT) || (l2e & PTE_HUGE)) goto not_mapped;
    page_table_t *l1  = phys_to_virt(l2e & PAGE_4K_MASK);
    uint64_t      l1e = l1->entries[l1_index].value;
    if (!(l1e & PTE_PRESENT)) goto not_mapped;

    l1->entries[l1_index].value = 0;
    if ((l1e & PTE_USER) && l4_index < 256) page_resident_sub_locked(directory, 1);
    flush_tlb(addr);
    spin_unlock(&directory->lock);
    return l1e & PAGE_4K_MASK;
not_mapped:
    spin_unlock(&directory->lock);
    return 0;
}

/* Unmap addr and release its backing frame (splitting huge pages as needed). */
int page_unmap_release(page_directory_t *directory, uint64_t addr)
{
    if (!directory || !directory->table || ((addr >> 39) & 0x1ff) >= 256) return -EINVAL;
retry_swap:
    spin_lock(&directory->lock);
    page_table_entry_t *swap_pte   = find_4k_pte(directory, addr);
    uint64_t            swap_value = swap_pte ? __atomic_load_n(&swap_pte->value, __ATOMIC_ACQUIRE) : 0;
    if (swap_entry_is_swap(swap_value)) {
        if (swap_value & PTE_SWAP_BUSY) {
            spin_unlock(&directory->lock);
            cpu_relax();
            goto retry_swap;
        }
        __atomic_store_n(&swap_pte->value, 0, __ATOMIC_RELEASE);
        flush_tlb(addr);
        spin_unlock(&directory->lock);
        return swap_entry_release_pte(swap_value);
    }
    cow_fault_leaf_t leaf;
    if (find_cow_leaf(directory, addr, &leaf)) {
        spin_unlock(&directory->lock);
        return 0; // Not mapped: no-op.
    }

    if (leaf.size != PAGE_4K_SIZE) {
        uint64_t first_table_frame  = alloc_frames(1);
        uint64_t second_table_frame = 0;
        if (!first_table_frame) {
            spin_unlock(&directory->lock);
            return -ENOMEM;
        }
        if (leaf.size == PAGE_1G_SIZE) {
            second_table_frame = alloc_frames(1);
            if (!second_table_frame) {
                (void)frame_release_range(first_table_frame, 1);
                spin_unlock(&directory->lock);
                return -ENOMEM;
            }
        }

        page_table_t *first_table = phys_to_virt(first_table_frame);
        page_table_clear(first_table);
        uint64_t old_frame   = leaf.value & leaf.mask;
        uint64_t leaf_flags  = leaf.value & ~leaf.mask;
        uint64_t table_flags = PTE_PRESENT | PTE_WRITEABLE;
        table_flags |= leaf.value & (PTE_USER | PTE_PWT | PTE_PCD);

        if (leaf.size == PAGE_1G_SIZE) {
            for (size_t i = 0; i < 512; i++) first_table->entries[i].value = (old_frame + i * PAGE_2M_SIZE) | leaf_flags;

            size_t        target_2m    = (addr >> 21) & 0x1ff;
            page_table_t *second_table = phys_to_virt(second_table_frame);
            page_table_clear(second_table);
            uint64_t       target_frame = old_frame + (target_2m * PAGE_2M_SIZE);
            const uint64_t huge_pat     = 1ULL << 12;
            int            pat          = (leaf_flags & huge_pat) != 0;
            uint64_t       pte_flags    = leaf_flags & ~(PTE_HUGE | huge_pat);
            if (pat) pte_flags |= PTE_HUGE;
            for (size_t i = 0; i < 512; i++) second_table->entries[i].value = (target_frame + i * PAGE_4K_SIZE) | pte_flags;
            first_table->entries[target_2m].value = second_table_frame | table_flags;
        } else {
            const uint64_t huge_pat = 1ULL << 12;
            int            pat      = (leaf_flags & huge_pat) != 0;
            leaf_flags &= ~(PTE_HUGE | huge_pat);
            if (pat) leaf_flags |= PTE_HUGE; // Bit 7 is PAT in a 4 KiB PTE.
            for (size_t i = 0; i < 512; i++) first_table->entries[i].value = (old_frame + i * PAGE_4K_SIZE) | leaf_flags;
        }

        __atomic_exchange_n(&leaf.entry->value, first_table_frame | table_flags, __ATOMIC_ACQ_REL);
        flush_tlb(leaf.base);
        if (find_cow_leaf(directory, addr, &leaf) || leaf.size != PAGE_4K_SIZE) {
            spin_unlock(&directory->lock);
            return -EFAULT;
        }
    }

    __atomic_store_n(&leaf.entry->value, 0, __ATOMIC_RELEASE);
    if (leaf.value & PTE_USER) page_resident_sub_locked(directory, 1);
    flush_tlb(leaf.base);
    spin_unlock(&directory->lock);
    page_sync_remote_user_mappings(directory);
    int result = frame_release_range(leaf.value & leaf.mask, leaf.frame_count);
    return result;
}

/* Unmap a page-aligned range; fall back to page_unmap_release() for huge or swap leaves. */
int page_unmap_range_release(page_directory_t *directory, uintptr_t start, size_t length)
{
    if (!directory || !directory->table || !length || (start & (PAGE_4K_SIZE - 1))) return -EINVAL;
    size_t    bytes = ALIGN_UP(length, PAGE_4K_SIZE);
    uintptr_t end   = start + bytes;
    if (end < start || ((start >> 39) & 0x1ff) >= 256 || end > (1ULL << 47)) return -EINVAL;

    /* Active remote users need per-page shootdown before the backing frames are freed. */
    if (user_directory_remote(directory)) return -EOPNOTSUPP;
    spin_lock(&directory->lock);

    /* Validate the whole range before changing any entry. */
    size_t present_pages = 0;
    for (uintptr_t va = start; va < end;) {
        uintptr_t base2m    = va & ~(PAGE_2M_SIZE - 1);
        uintptr_t chunk_end = base2m + PAGE_2M_SIZE;
        if (chunk_end > end || chunk_end <= va) chunk_end = end;

        page_table_t *l4 = directory->table;
        uint64_t      v  = l4->entries[(va >> 39) & 0x1ff].value;
        if ((v & PTE_PRESENT) && !(v & PTE_HUGE)) {
            page_table_t *l3 = phys_to_virt(v & PAGE_4K_MASK);
            v                = l3->entries[(va >> 30) & 0x1ff].value;
            if (v & PTE_HUGE) {
                spin_unlock(&directory->lock);
                return -EOPNOTSUPP;
            }
            if (v & PTE_PRESENT) {
                page_table_t *l2 = phys_to_virt(v & PAGE_4K_MASK);
                v                = l2->entries[(va >> 21) & 0x1ff].value;
                if (v & PTE_HUGE) {
                    spin_unlock(&directory->lock);
                    return -EOPNOTSUPP;
                }
                if (v & PTE_PRESENT) {
                    page_table_t *l1    = phys_to_virt(v & PAGE_4K_MASK);
                    int           first = (int)((va - base2m) >> 12);
                    int           last  = (int)((chunk_end - 1 - base2m) >> 12);
                    for (int i = first; i <= last; i++) {
                        uint64_t entry = l1->entries[i].value;
                        if (entry && !(entry & PTE_PRESENT)) {
                            spin_unlock(&directory->lock);
                            return -EOPNOTSUPP;
                        }
                        if (entry & PTE_PRESENT) present_pages++;
                    }
                }
            }
        }
        va = chunk_end;
    }

    int result = EOK;
    for (uintptr_t va = start; va < end;) {
        uintptr_t base2m    = va & ~(PAGE_2M_SIZE - 1);
        uintptr_t chunk_end = base2m + PAGE_2M_SIZE;
        if (chunk_end > end || chunk_end <= va) chunk_end = end;

        page_table_t *l4 = directory->table;
        uint64_t      v  = l4->entries[(va >> 39) & 0x1ff].value;
        page_table_t *l1 = NULL;
        if ((v & PTE_PRESENT) && !(v & PTE_HUGE)) {
            page_table_t *l3 = phys_to_virt(v & PAGE_4K_MASK);
            v                = l3->entries[(va >> 30) & 0x1ff].value;
            if ((v & PTE_PRESENT) && !(v & PTE_HUGE)) {
                page_table_t *l2 = phys_to_virt(v & PAGE_4K_MASK);
                v                = l2->entries[(va >> 21) & 0x1ff].value;
                if ((v & PTE_PRESENT) && !(v & PTE_HUGE)) l1 = phys_to_virt(v & PAGE_4K_MASK);
            }
        }
        if (!l1) {
            va = chunk_end;
            continue;
        }

        int    first      = (int)((va - base2m) >> 12);
        int    last       = (int)((chunk_end - 1 - base2m) >> 12);
        size_t user_pages = 0;
        for (int i = first; i <= last;) {
            uint64_t value = l1->entries[i].value;
            if (!value) {
                i++;
                continue;
            }

            uint64_t frame = value & PAGE_4K_MASK;
            uint64_t base  = frame;
            uint64_t prev  = frame;
            int      dir   = 0;
            int      j     = i;
            while (j < last) {
                uint64_t next_value = l1->entries[j + 1].value;
                if (!(next_value & PTE_PRESENT)) break;
                uint64_t next_frame = next_value & PAGE_4K_MASK;
                int64_t  diff       = (int64_t)next_frame - (int64_t)prev;
                if (diff == (int64_t)PAGE_4K_SIZE && dir >= 0) {
                    dir  = 1;
                    prev = next_frame;
                    j++;
                } else if (diff == -(int64_t)PAGE_4K_SIZE && dir <= 0) {
                    dir  = -1;
                    prev = next_frame;
                    if (next_frame < base) base = next_frame;
                    j++;
                } else {
                    break;
                }
            }
            for (int k = i; k <= j; k++) {
                if (l1->entries[k].value & PTE_USER) user_pages++;
                l1->entries[k].value = 0;
                if (present_pages < 64) flush_tlb(base2m + ((uintptr_t)k << 12));
            }

            size_t count = (size_t)j - (size_t)i + 1U;
            if (frame_release_range(base, count)) {
                if (count == 1) {
                    result = -EFAULT;
                } else {
                    for (size_t k = 0; k < count; k++)
                        if (frame_release_range(base + (k * PAGE_4K_SIZE), 1)) result = -EFAULT;
                }
            }
            i = j + 1;
        }
        if (user_pages) page_resident_sub_locked(directory, user_pages);
        va = chunk_end;
    }

    spin_unlock(&directory->lock);
    if (present_pages >= 64) {
        if (user_directory_remote(directory)) {
            flush_tlb_all();
        } else {
            flush_local_tlb_all();
        }
    } else {
        page_sync_remote_user_mappings(directory);
    }
    return result;
}

/* Page map new to 2m. */
int page_map_new_to_2M(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    if (!directory || !directory->table || !frame || (addr & (PAGE_2M_SIZE - 1)) || (frame & (PAGE_2M_SIZE - 1))) return -EINVAL;
    if (((addr >> 39) & 0x1ff) >= 256) return -EINVAL;
    spin_lock(&directory->lock);
    uint64_t      l4_index = (addr >> 39) & 0x1ff;
    uint64_t      l3_index = (addr >> 30) & 0x1ff;
    uint64_t      l2_index = (addr >> 21) & 0x1ff;
    page_table_t *l4       = directory->table;
    page_table_t *l3       = page_table_create(&l4->entries[l4_index]);
    page_table_t *l2       = l3 ? page_table_create(&l3->entries[l3_index]) : NULL;
    if (!l2 || (l2->entries[l2_index].value & PTE_PRESENT)) {
        spin_unlock(&directory->lock);
        return -EBUSY;
    }
    uint64_t value              = (frame & PAGE_2M_MASK) | flags | PTE_HUGE;
    l2->entries[l2_index].value = value;
    page_resident_transition_locked(directory, addr, 0, value, PAGE_2M_SIZE / PAGE_4K_SIZE);
    flush_tlb(addr);
    spin_unlock(&directory->lock);
    return 0;
}

/* Maps a virtual address to a physical frame using 2MB huge pages */
void page_map_to_2M(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    if (!directory || !directory->table || !frame) return;
    if (((addr >> 39) & 0x1ff) >= 256) flags |= PTE_GLOBAL;
    spin_lock(&directory->lock);

    uint64_t l4_index = (addr >> 39) & 0x1FF;
    uint64_t l3_index = (addr >> 30) & 0x1FF;
    uint64_t l2_index = (addr >> 21) & 0x1FF;

    page_table_t *l4_table = directory->table;
    page_table_t *l3_table = page_table_create(&l4_table->entries[l4_index]);
    if (!l3_table) goto out;
    page_table_t *l2_table = page_table_create(&l3_table->entries[l3_index]);
    if (!l2_table) goto out;

    uint64_t old_value                = l2_table->entries[l2_index].value;
    uint64_t new_value                = (frame & PAGE_2M_MASK) | flags | PTE_HUGE;
    l2_table->entries[l2_index].value = new_value;
    page_resident_transition_locked(directory, addr, old_value, new_value, PAGE_2M_SIZE / PAGE_4K_SIZE);
    flush_tlb(addr);
out:
    spin_unlock(&directory->lock);
}

/* Check whether the current CPU supports 1-GByte page mappings. */
static int page_supports_1G_pages(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(0x80000001, &eax, &ebx, &ecx, &edx);
    return (edx & (1U << 26)) != 0;
}

/* Maps a virtual address using a 1GB huge page, falling back to 2MB pages if unavailable. */
void page_map_to_1G(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t flags)
{
    if (!directory || !directory->table || !frame) return;
    if (!page_supports_1G_pages()) {
        /* Preserve the aligned 1G window and PAT semantics by using 2M leaf mappings. */
        uint64_t aligned_addr  = ALIGN_DOWN(addr, PAGE_1G_SIZE);
        uint64_t aligned_frame = frame & PAGE_1G_MASK;
        for (uint64_t offset = 0; offset < PAGE_1G_SIZE; offset += PAGE_2M_SIZE) page_map_to_2M(directory, aligned_addr + offset, aligned_frame + offset, flags);
        return;
    }
    if (((addr >> 39) & 0x1ff) >= 256) flags |= PTE_GLOBAL;

    spin_lock(&directory->lock);

    uint64_t l4_index = (addr >> 39) & 0x1FF;
    uint64_t l3_index = (addr >> 30) & 0x1FF;

    page_table_t *l4_table = directory->table;
    page_table_t *l3_table = page_table_create(&l4_table->entries[l4_index]);
    if (!l3_table) goto out;

    uint64_t old_value                = l3_table->entries[l3_index].value;
    uint64_t new_value                = (frame & PAGE_1G_MASK) | flags | PTE_HUGE;
    l3_table->entries[l3_index].value = new_value;
    page_resident_transition_locked(directory, addr, old_value, new_value, PAGE_1G_SIZE / PAGE_4K_SIZE);
    flush_tlb(addr);
out:
    spin_unlock(&directory->lock);
}

/* Switch the page directory of the current process */
void switch_page_directory(page_directory_t *dir)
{
    uint64_t flags = get_rflags();
    disable_intr();
    cpu_processor_t *cpu            = get_current_cpu();
    void            *physical_table = virt_to_phys((uint64_t)dir->table);

    /* Make the transition visible to remote TLB checks. */
    if (cpu) __atomic_store_n(&cpu->active_directory, &switching_directory, __ATOMIC_SEQ_CST);
    __asm__ volatile("mov %0, %%cr3" : : "r"(physical_table) : "memory");
    if (cpu) __atomic_store_n(&cpu->active_directory, dir, __ATOMIC_RELEASE);
    if (flags & X86_EFLAGS_IF) enable_intr();
}

/* Maps a contiguous physical memory range to the specified virtual address range */
void page_map_range(page_directory_t *directory, uint64_t addr, uint64_t frame, uint64_t length, uint64_t flags)
{
    for (uint64_t i = 0; i < length; i += 0x1000) page_map_to(directory, addr + i, frame + i, flags);
}

/* Maps a contiguous physical memory range to virtual memory */
void page_map_range_to(page_directory_t *directory, uint64_t frame, uint64_t length, uint64_t flags)
{
    for (uint64_t i = 0; i < length; i += 0x1000) page_map_to(directory, (uint64_t)phys_to_virt(frame + i), frame + i, flags);
}

/* Maps random non-contiguous physical pages to the virtual address range using 4K page */
void page_map_range_to_random_4K(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    if (!length) return;

    uint64_t frame = 0;
    for (uint64_t i = 0; i < length; i += PAGE_4K_SIZE) {
        frame = alloc_frames(1);
        if (frame) page_map_to(directory, addr + i, frame, flags);
    }
}

/* Maps random non-contiguous physical pages to the virtual address range using 2M page */
void page_map_range_to_random_2M(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    if (!length) return;

    /* Check align */
    uint64_t aligned_addr   = ALIGN_DOWN(addr, PAGE_2M_SIZE);
    uint64_t end_addr       = ALIGN_UP(addr + length, PAGE_2M_SIZE);
    uint64_t aligned_length = end_addr - aligned_addr;
    uint64_t blocks         = aligned_length / PAGE_2M_SIZE;

    for (uint64_t i = 0; i < blocks; i++) {
        uint64_t block_addr = aligned_addr + (i * PAGE_2M_SIZE);

        /* Try 2M */
        uint64_t frame_2m = alloc_frames_2M(1);
        if (frame_2m) {
            page_map_to_2M(directory, block_addr, frame_2m, flags);
        } else {
            /* Fallback to 4K */
            page_map_range_to_random_4K(directory, block_addr, PAGE_2M_SIZE, flags);
        }
    }
}

/* Maps random non-contiguous physical pages using 1G pages, falling back to 2M pages if unavailable. */
void page_map_range_to_random_1G(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    if (!length) return;
    if (!page_supports_1G_pages()) {
        page_map_range_to_random_2M(directory, addr, length, flags);
        return;
    }

    /* Check align */
    uint64_t aligned_addr   = ALIGN_DOWN(addr, PAGE_1G_SIZE);
    uint64_t end_addr       = ALIGN_UP(addr + length, PAGE_1G_SIZE);
    uint64_t aligned_length = end_addr - aligned_addr;
    uint64_t blocks         = aligned_length / PAGE_1G_SIZE;

    for (uint64_t i = 0; i < blocks; i++) {
        uint64_t block_addr = aligned_addr + (i * PAGE_1G_SIZE);

        /* Try 1G */
        uint64_t frame_1g = alloc_frames_1G(1);
        if (frame_1g) {
            page_map_to_1G(directory, block_addr, frame_1g, flags);
        } else {
            /* Fallback to 2M */
            page_map_range_to_random_2M(directory, block_addr, PAGE_1G_SIZE, flags);
        }
    }
}

/* Helper function to map unaligned regions using 2M and 4K pages */
static void map_unaligned_region(page_directory_t *directory, uint64_t start_addr, uint64_t end_addr, uint64_t flags)
{
    /* Try 2M pages for aligned sub-regions */
    const uint64_t aligned_2m_start = ALIGN_UP(start_addr, PAGE_2M_SIZE);
    const uint64_t aligned_2m_end   = ALIGN_DOWN(end_addr, PAGE_2M_SIZE);

    /* Map aligned middle region with 2M pages */
    if (aligned_2m_start < aligned_2m_end) page_map_range_to_random_2M(directory, aligned_2m_start, aligned_2m_end - aligned_2m_start, flags);

    /* Map leading unaligned region with 4K pages */
    if (start_addr < aligned_2m_start) {
        const uint64_t lead_end = MIN(aligned_2m_start, end_addr);
        page_map_range_to_random_4K(directory, start_addr, lead_end - start_addr, flags);
    }

    /* Map trailing unaligned region with 4K pages */
    if (aligned_2m_end < end_addr) page_map_range_to_random_4K(directory, aligned_2m_end, end_addr - aligned_2m_end, flags);
}

/* Intelligently maps random non-contiguous physical pages to the virtual address range */
void page_map_range_to_random(page_directory_t *directory, uint64_t addr, uint64_t length, uint64_t flags)
{
    if (!length) return;

    const uint64_t start_addr = addr;
    const uint64_t end_addr   = addr + length;

    /* Try to map 1G-aligned regions; the helper falls back to 2M pages without PDPE1GB. */
    const uint64_t aligned_1g_start = ALIGN_UP(start_addr, PAGE_1G_SIZE);
    const uint64_t aligned_1g_end   = ALIGN_DOWN(end_addr, PAGE_1G_SIZE);

    uint64_t current_addr = start_addr;
    if (aligned_1g_start < aligned_1g_end) {
        /* Map the unaligned prefix, the aligned 1G interior, then the remaining suffix. */
        if (current_addr < aligned_1g_start) map_unaligned_region(directory, current_addr, aligned_1g_start, flags);
        page_map_range_to_random_1G(directory, aligned_1g_start, aligned_1g_end - aligned_1g_start, flags);
        current_addr = aligned_1g_end;
    }

    /* Process the remainder with 2M and 4K pages. */
    if (current_addr < end_addr) map_unaligned_region(directory, current_addr, end_addr, flags);
}

/* Get the PAT configuration */
pat_config_t get_pat_config(void)
{
    pat_config_t config       = {0};
    const char  *pat_types[8] = {"WB ", "WC ", "UC-", "UC ", "WB ", "WP ", "UC-", "WT "};
    int          pos          = 0;

    if (!cpu_support_pat()) {
        snprintf(config.pat_str, sizeof(config.pat_str), "unsupported");
        return config;
    }

    uint64_t pat_value = rdmsr(MSR_IA32_PAT);
    for (int i = 0; i < 8; i++) {
        uint8_t entry = (pat_value >> (i * 8)) & 0xff;
        uint8_t type  = entry & 0x7;
        if (type > 7) type = 0;

        config.entries[i] = entry;
        config.types[i]   = type;
        pos += sprintf(config.pat_str + pos, "%s ", pat_types[type]);
    }
    if (pos > 0) config.pat_str[pos - 1] = '\0';
    return config;
}

/* Set the G flag on every leaf in the subtree so it survives CR3 switches. */
static void page_mark_global_leaves(page_table_t *table, int level)
{
    if (!table || level < 1) return;
    for (size_t i = 0; i < 512; i++) {
        page_table_entry_t *entry = &table->entries[i];
        uint64_t            value = entry->value;
        if (!(value & PTE_PRESENT)) continue;
        if (level == 1 || (value & PTE_HUGE)) {
            entry->value = value | PTE_GLOBAL;
            continue;
        }
        page_mark_global_leaves(phys_to_virt(value & PAGE_4K_MASK), level - 1);
    }
}

/* Enable global TLB entries (CR4.PGE) if the CPU supports them. */
static void page_enable_global_tlb(void)
{
    uint32_t eax, ebx, ecx, edx;
    cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(edx & (1U << 13))) return; // CPUID.01H:EDX.PGE
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ULL << 7); // CR4.PGE
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
}

/* Initialize memory page table */
void page_init(void)
{
    page_table_t *kernel_page_table = phys_to_virt(get_cr3());
    kernel_page_dir                 = (page_directory_t) {.table = kernel_page_table};

    /*
     * Limine built the boot mappings, so retrofit G onto every existing leaf
     * in the shared kernel half before enabling PGE.
     */
    for (size_t i = 256; i < 512; i++) {
        uint64_t entry = kernel_page_table->entries[i].value;
        if (!(entry & PTE_PRESENT)) continue;
        if (entry & PTE_HUGE) {
            kernel_page_table->entries[i].value = entry | PTE_GLOBAL;
        } else {
            page_mark_global_leaves(phys_to_virt(entry & PAGE_4K_MASK), 3);
        }
    }
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= (1ULL << 16); // CR0.WP, see direct uaccess fault handling above.
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0) : "memory");
    page_enable_global_tlb();
    cpu_enable_nx();
}
