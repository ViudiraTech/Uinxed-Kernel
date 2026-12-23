/*
 *
 *      tmpfs.c
 *      Temporary file system
 *
 *      2025/11/3 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/core/vfs_stub.h>
#include <fs/tmpfs/tmpfs.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/frame.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <mem/page.h>
#include <process/uaccess.h>

#define TMPFS_USER_IO_CHUNK PAGE_4K_SIZE

int tmpfs_id = 0;

/* Mount the tmpfs file system to a specified VFS node */
int tmpfs_mount(const char *handle, vfs_node_t node)
{
    /*
     * tmpfs has no block-device source.  mount(8) conventionally supplies
     * "tmpfs" as the source operand, which is intentionally ignored.
     */
    (void)handle;
    if (!node) return -EINVAL;

    tmpfs_file_t *tmpfs_root = calloc(1, sizeof(*tmpfs_root));
    if (!tmpfs_root) return -ENOMEM;
    tmpfs_root->type            = TMPFS_DIR;
    tmpfs_root->node_type       = file_dir;
    tmpfs_root->link_count      = 1;
    tmpfs_root->reference_count = 1;

    node->handle = tmpfs_root;
    return EOK;
}

/* Unmount the tmpfs file system and free related resources */
void tmpfs_umount(void *root)
{
    tmpfs_free(root);
}

/* Common function to create a tmpfs file or directory (internal use) */
int tmpfs_mk(void *parent, const char *name, vfs_node_t node, int is_dir)
{
    (void)parent;
    (void)name;
    tmpfs_file_t *f = calloc(1, sizeof(tmpfs_file_t));
    if (!f) return -ENOMEM;

    f->type            = is_dir ? TMPFS_DIR : TMPFS_REGULAR;
    f->node_type       = is_dir ? file_dir : file_none;
    f->link_count      = 1;
    f->reference_count = 1;
    node->handle       = f;
    node->flags |= VFS_NODE_DELETE_SYNC;

    return EOK;
}

/* Create a directory in tmpfs */
int tmpfs_mkdir(void *parent, const char *name, vfs_node_t node)
{
    return tmpfs_mk(parent, name, node, 1);
}

/* Create a regular file in tmpfs */
int tmpfs_mkfile(void *parent, const char *name, vfs_node_t node)
{
    return tmpfs_mk(parent, name, node, 0);
}

/* Create a hard link sharing the target's inode. */
int tmpfs_link(void *parent, const char *target_name, vfs_node_t node)
{
    (void)parent;
    if (!target_name || !node) return -EINVAL;

    vfs_node_t target = vfs_open_nofollow(target_name);
    if (!target) return -ENOENT;
    if (target->fsid != tmpfs_id || !target->handle) {
        vfs_close(target);
        return -EXDEV;
    }
    if (target->type & file_dir) {
        vfs_close(target);
        return -EPERM;
    }

    tmpfs_file_t *inode = target->handle;
    spin_lock(&inode->link_lock);
    if (inode->link_count == UINT32_MAX || inode->reference_count == UINT32_MAX) {
        spin_unlock(&inode->link_lock);
        vfs_close(target);
        return -EMLINK;
    }
    inode->link_count++;
    inode->reference_count++;
    uint32_t links = inode->link_count;
    spin_unlock(&inode->link_lock);

    node->handle      = inode;
    node->type        = target->type & ~file_delete;
    node->size        = target->size;
    node->inode       = target->inode;
    node->nlink       = links;
    node->blksz       = target->blksz;
    node->blocks      = target->blocks;
    node->owner       = target->owner;
    node->group       = target->group;
    node->mode        = target->mode;
    node->permissions = target->permissions;
    node->dev         = target->dev;
    node->rdev        = target->rdev;
    node->flags |= target->flags & (MOUNT_FLAG_NOSUID | MOUNT_FLAG_NODEV | MOUNT_FLAG_NOEXEC | MOUNT_FLAG_RDONLY);
    node->flags |= VFS_NODE_DELETE_SYNC;
    target->nlink = links;
    vfs_close(target);
    return EOK;
}

/* Read data from a tmpfs regular file */
static size_t tmpfs_read(void *file, void *addr, size_t offset, size_t size)
{
    tmpfs_file_t *f = (tmpfs_file_t *)file;
    if (!f || (!addr && size)) return 0;
    if (f->device.read) return f->device.read(f->device.ctx, addr, offset, size);

    spin_lock(&f->data_lock);
    if (offset >= f->size) {
        spin_unlock(&f->data_lock);
        return 0;
    }
    size_t actual = size > f->size - offset ? f->size - offset : size;
    for (size_t done = 0; done < actual;) {
        size_t page    = (offset + done) / PAGE_4K_SIZE;
        size_t in_page = (offset + done) & (PAGE_4K_SIZE - 1);
        size_t chunk   = PAGE_4K_SIZE - in_page;
        if (chunk > actual - done) chunk = actual - done;

        if (page < f->page_count && f->pages[page]) {
            memcpy((uint8_t *)addr + done, (uint8_t *)phys_to_virt(f->pages[page]) + in_page, chunk);
        } else {
            size_t position      = offset + done;
            size_t from_external = 0;
            if (f->external_data && position < f->external_size) {
                from_external = f->external_size - position;
                if (from_external > chunk) from_external = chunk;
                memcpy((uint8_t *)addr + done, f->external_data + position, from_external);
            }
            if (from_external < chunk) memset((uint8_t *)addr + done + from_external, 0, chunk - from_external);
        }
        done += chunk;
    }
    spin_unlock(&f->data_lock);
    return actual;
}

/* Grow the file's page array to hold at least count frames. */
static int tmpfs_expand_page_array_locked(tmpfs_file_t *f, size_t count)
{
    if (count <= f->page_capacity) return EOK;
    if (count > SIZE_MAX / sizeof(*f->pages)) return -EFBIG;

    size_t capacity = f->page_capacity ? f->page_capacity : 16;
    while (capacity < count) {
        if (capacity > SIZE_MAX / 2) {
            capacity = count;
            break;
        }
        capacity *= 2;
    }
    if (capacity > SIZE_MAX / sizeof(*f->pages)) return -EFBIG;

    uint64_t *pages = malloc(capacity * sizeof(*pages));
    if (!pages) return -ENOMEM;
    if (f->pages) {
        memcpy(pages, f->pages, f->page_capacity * sizeof(*pages));
        free(f->pages);
    }
    memset(pages + f->page_capacity, 0, (capacity - f->page_capacity) * sizeof(*pages));
    f->pages         = pages;
    f->page_capacity = capacity;
    return EOK;
}

/* Allocate and zero a data frame, seeding it from the external buffer. */
static int tmpfs_allocate_page_locked(tmpfs_file_t *f, size_t index)
{
    int status = tmpfs_expand_page_array_locked(f, index + 1);
    if (status != EOK) return status;
    if (!f->pages[index]) {
        /*
         * This runs with data_lock held.  Allocation never enters swap
         * reclaim -- reclaim is driven explicitly by the caller -- so it
         * cannot re-enter this inode through the swap file backend and wait on
         * this same inode lock.
         */
        uint64_t frame = alloc_frames(1);
        if (!frame) return -ENOMEM;

        uint8_t *page = phys_to_virt(frame);
        memset(page, 0, PAGE_4K_SIZE);
        size_t position = index * PAGE_4K_SIZE;
        if (f->external_data && position < f->external_size) {
            size_t copy = f->external_size - position;
            if (copy > PAGE_4K_SIZE) copy = PAGE_4K_SIZE;
            memcpy(page, f->external_data + position, copy);
        }
        f->pages[index] = frame;
    }
    if (index >= f->page_count) f->page_count = index + 1;
    return EOK;
}

/* Write data to a tmpfs regular file */
static size_t tmpfs_write(void *file, const void *addr, size_t offset, size_t size)
{
    tmpfs_file_t *f = (tmpfs_file_t *)file;

    if (!f || (!addr && size)) return 0;
    if (f->device.write) return f->device.write(f->device.ctx, addr, offset, size);
    if (!size) return 0;
    if (offset > SIZE_MAX - size) return 0;
    size_t end = offset + size;
    spin_lock(&f->data_lock);
    size_t done = 0;
    while (done < size) {
        size_t page    = (offset + done) / PAGE_4K_SIZE;
        size_t in_page = (offset + done) & (PAGE_4K_SIZE - 1);
        size_t chunk   = PAGE_4K_SIZE - in_page;
        if (chunk > size - done) chunk = size - done;

        int status = tmpfs_allocate_page_locked(f, page);
        if (status != EOK) {
            plogk("tmpfs: Page allocation failed at offset %zu (%d)\n", offset + done, status);
            spin_unlock(&f->data_lock);
            return done;
        }
        memcpy((uint8_t *)phys_to_virt(f->pages[page]) + in_page, (const uint8_t *)addr + done, chunk);
        done += chunk;
        if (offset + done > f->size) f->size = offset + done;
    }
    if (end > f->size) f->size = end;

    spin_unlock(&f->data_lock);
    return done;
}

/* Resize a file, freeing frames beyond the new end. */
int tmpfs_resize(void *file, uint64_t size)
{
    tmpfs_file_t *f = file;
    if (!f || f->type != TMPFS_REGULAR || f->device.read || f->device.write) return -EINVAL;
    if (size > SIZE_MAX) return -EFBIG;
    size_t requested = (size_t)size;
    spin_lock(&f->data_lock);
    if (requested < f->size) {
        size_t first_unused = (requested + PAGE_4K_SIZE - 1) / PAGE_4K_SIZE;
        for (size_t i = first_unused; i < f->page_count; i++) {
            if (f->pages[i]) {
                free_frames(f->pages[i], 1);
                f->pages[i] = 0;
            }
        }
        if (f->page_count > first_unused) f->page_count = first_unused;
        if (requested && (requested & (PAGE_4K_SIZE - 1)) && first_unused <= f->page_count && f->pages[first_unused - 1]) {
            size_t tail = requested & (PAGE_4K_SIZE - 1);
            memset((uint8_t *)phys_to_virt(f->pages[first_unused - 1]) + tail, 0, PAGE_4K_SIZE - tail);
        }
        if (f->external_size > requested) f->external_size = requested;
    }
    f->size = requested;
    spin_unlock(&f->data_lock);
    return EOK;
}

/* Back a file with an external buffer, releasing any cached frames. */
int tmpfs_adopt_file_data(vfs_node_t node, const void *data, size_t size)
{
    tmpfs_file_t *f;

    if (!node || node->fsid != tmpfs_id || (!data && size)) return -EINVAL;
    f = node->handle;
    if (!f || f->type != TMPFS_REGULAR || f->device.read || f->device.write || f->device.file_read || f->device.file_write) return -EINVAL;

    spin_lock(&f->data_lock);
    for (size_t i = 0; i < f->page_count; i++)
        if (f->pages[i]) free_frames(f->pages[i], 1);
    free(f->pages);
    f->pages         = NULL;
    f->page_count    = 0;
    f->page_capacity = 0;
    f->external_data = data;
    f->external_size = size;
    f->size          = size;
    node->size       = size;
    spin_unlock(&f->data_lock);
    return EOK;
}

/* Count the 512-byte blocks backed by allocated tmpfs pages. */
static uint64_t tmpfs_blocks_locked(const tmpfs_file_t *f)
{
    uint64_t blocks = 0;

    if (f->page_count) {
        for (size_t i = 0; i < f->page_count; i++)
            if (f->pages[i]) blocks += PAGE_4K_SIZE / 512;
    } else if (f->external_data && f->external_size) {
        blocks = ((f->external_size + PAGE_4K_SIZE - 1) / PAGE_4K_SIZE) * (PAGE_4K_SIZE / 512);
    }
    return blocks;
}

/* Get file status (type, size) of a tmpfs file/directory */
int tmpfs_stat(void *file, vfs_node_t node)
{
    tmpfs_file_t *file0 = (tmpfs_file_t *)file;
    if (!file0) return -ENOENT;

    node->type = file0->node_type;
    if (file0->type == TMPFS_DIR) {
        node->size   = 0;
        node->blocks = 0;
    } else {
        spin_lock(&file0->data_lock);
        node->size   = file0->size;
        node->blocks = (file0->type == TMPFS_REGULAR && file0->node_type == file_none) ? tmpfs_blocks_locked(file0) : 0;
        spin_unlock(&file0->data_lock);
    }
    spin_lock(&file0->link_lock);
    node->nlink = file0->link_count;
    spin_unlock(&file0->link_lock);
    return EOK;
}

/* Delete a tmpfs file/directory and free its resources */
int tmpfs_delete(void *parent, vfs_node_t node)
{
    (void)parent;
    tmpfs_file_t *inode = node ? node->handle : NULL;
    if (!inode) return -EINVAL;
    spin_lock(&inode->link_lock);
    if (inode->link_count) inode->link_count--;
    spin_unlock(&inode->link_lock);
    return EOK;
}

/* Commit a tmpfs rename; its directory namespace is owned by the VFS. */
static int tmpfs_rename(const vfs_rename_context_t *context)
{
    if (!context || !context->source || !context->source->handle || !context->new_name) return -EINVAL;
    if (context->target && context->target->handle) {
        tmpfs_file_t *victim = context->target->handle;
        spin_lock(&victim->link_lock);
        if (victim->link_count) victim->link_count--;
        spin_unlock(&victim->link_lock);
    }
    return EOK;
}

/* Poll a tmpfs file for pending events (simplified implementation) */
static int tmpfs_poll(void *file, size_t events)
{
    tmpfs_file_t *handle = file;

    if (handle->device.poll) return handle->device.poll(handle->device.ctx, events);
    int revents = 0;
    if (events & 0x0001) revents |= 0x0001;
    if (events & 0x0004) revents |= 0x0004;
    return revents;
}

/* Send control commands to a device or file */
static int tmpfs_ioctl(void *file, size_t req, void *arg)
{
    tmpfs_file_t *handle = file;

    if (handle->device.ioctl) return handle->device.ioctl(handle->device.ctx, req, arg);
    return -ENOTTY;
}

/* Duplicate a VFS node bound to tmpfs */
vfs_node_t tmpfs_dup(vfs_node_t node)
{
    vfs_node_t copy = vfs_node_alloc(node->parent, node->name);
    copy->handle    = node->handle;
    copy->type      = node->type;
    copy->size      = node->size;
    copy->inode     = node->inode;
    copy->nlink     = node->nlink;
    copy->dev       = node->dev;
    copy->rdev      = node->rdev;
    copy->fsid      = node->fsid;
    if (node->linkname) {
        copy->linkname = strdup(node->linkname);
        if (!copy->linkname) plogk("tmpfs: linkname strdup failed for %s\n", node->name);
    } else
        copy->linkname = 0;
    copy->flags         = node->flags;
    copy->permissions   = node->permissions;
    copy->mode          = node->mode;
    copy->owner         = node->owner;
    copy->group         = node->group;
    copy->child         = NULL;
    copy->realsize      = node->realsize;
    copy->blocks        = node->blocks;
    tmpfs_file_t *inode = node->handle;
    if (inode) {
        spin_lock(&inode->link_lock);
        if (inode->reference_count != UINT32_MAX) inode->reference_count++;
        copy->nlink = inode->link_count;
        spin_unlock(&inode->link_lock);
    }
    return copy;
}

/* Create a symbolic link in tmpfs */
int tmpfs_symlink(void *parent, const char *target, vfs_node_t node)
{
    (void)parent;
    tmpfs_file_t *f = calloc(1, sizeof(tmpfs_file_t));

    if (!f) return -ENOMEM;

    f->type      = TMPFS_SYMLINK;
    f->node_type = file_symlink;
    f->size = node->size = strlen(target);
    f->link_count        = 1;
    f->reference_count   = 1;
    node->handle         = f;
    node->flags |= VFS_NODE_DELETE_SYNC;

    return EOK;
}

/* Free resources of a tmpfs file/directory */
int tmpfs_free(void *handle)
{
    tmpfs_file_t *file = handle;

    if (!file) return EOK;

    spin_lock(&file->link_lock);
    if (file->reference_count > 1) {
        file->reference_count--;
        spin_unlock(&file->link_lock);
        return EOK;
    }
    file->reference_count = 0;
    spin_unlock(&file->link_lock);

    if (file->device.destroy) file->device.destroy(file->device.ctx);
    if (file->type != TMPFS_REGULAR) {
        free(file);
        return EOK;
    }
    for (size_t i = 0; i < file->page_count; i++)
        if (file->pages[i]) free_frames(file->pages[i], 1);

    free(file->pages);
    free(file);
    return EOK;
}

/* Delegate per-open allocation to the device ops. */
static int tmpfs_file_open(vfs_node_t node, uint64_t flags, void **private_data)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return -EINVAL;
    if (__atomic_load_n(&f->device_removed, __ATOMIC_ACQUIRE)) return -ENODEV;
    if (node->rdev && node->root && (node->root->flags & MOUNT_FLAG_NODEV)) return -EACCES;
    if (f->device.open) return f->device.open(node, flags, private_data);
    *private_data = NULL;
    return 0;
}

/* Delegate per-open teardown to the device ops. */
static void tmpfs_file_release(vfs_node_t node, void *private_data)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return;
    if (f->device.release) f->device.release(node, private_data);
}

/* Delegate last-descriptor close to the device ops. */
static void tmpfs_file_descriptor_close(vfs_node_t node, void *private_data)
{
    tmpfs_file_t *f = node->handle;

    if (f && f->device.descriptor_close) f->device.descriptor_close(f->device.ctx, private_data);
}

/* Delegate per-open mmap to the device ops. */
static void *tmpfs_file_mmap(vfs_node_t node, void *private_data, size_t offset, size_t size, int flags, struct vm_area *vma)
{
    tmpfs_file_t *f = node->handle;

    (void)private_data;
    (void)vma;
    if (!f) return NULL;
    if (f->device.mmap) return f->device.mmap(f->device.ctx, private_data, offset, size, flags, vma);

    /* Immutable initramfs data is contiguous; mutable files use pagecache. */
    if (f->external_data && !f->page_count && offset < f->external_size) return (void *)(f->external_data + offset);
    return NULL;
}

/* Delegate per-open read to the device ops. */
static int64_t tmpfs_file_read(vfs_node_t node, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return -EINVAL;
    if (f->device.file_read) return f->device.file_read(f->device.ctx, private_data, flags, addr, offset, size);
    return (int64_t)tmpfs_read(f, addr, offset, size);
}

/* Delegate per-open write to the device ops. */
static int64_t tmpfs_file_write(vfs_node_t node, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return -EINVAL;
    if (f->device.file_write) return f->device.file_write(f->device.ctx, private_data, flags, addr, offset, size);
    int64_t result = (int64_t)tmpfs_write(f, addr, offset, size);
    if (result > 0) node->size = f->size;
    return result;
}

/* Delegate per-open user-buffer read to the device ops. */
static int64_t tmpfs_file_read_user(vfs_node_t node, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc)
{
    tmpfs_file_t *f = node->handle;
    if (!f) return -EINVAL;
    if (f->device.file_read_user) return f->device.file_read_user(f->device.ctx, private_data, flags, addr, offset, size, proc);
    if (!size) return 0;

    size_t   capacity = size < TMPFS_USER_IO_CHUNK ? size : TMPFS_USER_IO_CHUNK;
    uint8_t *tmp      = malloc(capacity);
    if (!tmp) return -ENOMEM;

    size_t  done   = 0;
    int64_t result = 0;
    while (done < size) {
        size_t  chunk = size - done < capacity ? size - done : capacity;
        int64_t ret   = tmpfs_file_read(node, private_data, flags, tmp, offset + done, chunk);
        if (ret < 0) {
            result = done ? (int64_t)done : ret;
            goto out;
        }
        if (!ret) break;
        if ((uint64_t)ret > chunk) {
            result = done ? (int64_t)done : -EIO;
            goto out;
        }
        if (copy_to_user((uint8_t *)addr + done, tmp, (size_t)ret)) {
            result = done ? (int64_t)done : -EFAULT;
            goto out;
        }
        done += (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    result = (int64_t)done;
out:
    free(tmp);
    return result;
}

/* Delegate per-open user-buffer write to the device ops. */
static int64_t tmpfs_file_write_user(vfs_node_t node, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc)
{
    tmpfs_file_t *f = node->handle;
    if (!f) return -EINVAL;
    if (f->device.file_write_user) return f->device.file_write_user(f->device.ctx, private_data, flags, addr, offset, size, proc);

    if (!size) {
        uint8_t empty = 0;
        return tmpfs_file_write(node, private_data, flags, &empty, offset, 0);
    }

    size_t   capacity = size < TMPFS_USER_IO_CHUNK ? size : TMPFS_USER_IO_CHUNK;
    uint8_t *tmp      = malloc(capacity);
    if (!tmp) return -ENOMEM;

    size_t  done   = 0;
    int64_t result = 0;
    while (done < size) {
        size_t chunk = size - done < capacity ? size - done : capacity;
        if (copy_from_user(tmp, (const uint8_t *)addr + done, chunk)) {
            result = done ? (int64_t)done : -EFAULT;
            goto out;
        }
        int64_t ret = tmpfs_file_write(node, private_data, flags, tmp, offset + done, chunk);
        if (ret < 0) {
            result = done ? (int64_t)done : ret;
            goto out;
        }
        if (!ret) break;
        if ((uint64_t)ret > chunk) {
            result = done ? (int64_t)done : -EIO;
            goto out;
        }
        done += (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    result = (int64_t)done;
out:
    free(tmp);
    return result;
}

/* Delegate per-open poll to the device ops. */
static int tmpfs_file_poll(vfs_node_t node, void *private_data, uint64_t flags, size_t events)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return -EINVAL;
    if (f->device.file_poll) return f->device.file_poll(f->device.ctx, private_data, flags, events);
    return tmpfs_poll(f, events);
}

/* Return the device poll source, if any. */
static vfs_poll_source_t *tmpfs_file_poll_source(vfs_node_t node, void *private_data)
{
    tmpfs_file_t *f = node->handle;

    if (!f || !f->device.file_poll_source) return NULL;
    return f->device.file_poll_source(f->device.ctx, private_data);
}

/* Delegate per-open ioctl to the device ops. */
static int tmpfs_file_ioctl(vfs_node_t node, void *private_data, uint64_t flags, size_t req, void *arg)
{
    tmpfs_file_t *f = node->handle;

    if (!f) return -EINVAL;
    if (f->device.file_ioctl) return f->device.file_ioctl(f->device.ctx, private_data, flags, req, arg);
    return tmpfs_ioctl(f, req, arg);
}

/* Report whether a node is stored by tmpfs or one of its filesystem aliases. */
static bool tmpfs_owns_node(vfs_node_t node)
{
    if (!node || !node->fsid || node->fsid >= 256 || !fs_callbacks[node->fsid]) return false;
    return fs_callbacks[node->fsid]->mkfile == tmpfs_mkfile && fs_callbacks[node->fsid]->stat == tmpfs_stat;
}

/* Keep driver code independent of the filesystem's inode representation. */
void *vfs_device_context(vfs_node_t node)
{
    if (!node || !node->handle || !tmpfs_owns_node(node) || !vfs_node_supports_device_nodes(node)) return NULL;
    tmpfs_file_t *file = node->handle;
    return file->device.ctx;
}

/* Bind device operations to a memory-backed file node. */
int tmpfs_bind_device(vfs_node_t node, uint16_t node_type, const vfs_device_ops_t *device)
{
    tmpfs_file_t *handle;

    if (!node || !node->handle || !device) return -EINVAL;
    if (!tmpfs_owns_node(node) || !vfs_node_supports_device_nodes(node)) return -EOPNOTSUPP;
    handle = node->handle;

    handle->device    = *device;
    handle->node_type = node_type;
    node->type        = node_type;
    node->flags |= VFS_NODE_NOCACHE;
    return EOK;
}

/* Override a regular file's reported node type. */
int tmpfs_set_node_type(vfs_node_t node, uint16_t node_type)
{
    if (!node || !node->handle) return -EINVAL;
    if (!tmpfs_owns_node(node)) return -EOPNOTSUPP;
    tmpfs_file_t *handle = node->handle;
    if (handle->type != TMPFS_REGULAR) return -EINVAL;
    handle->node_type = node_type;
    node->type        = node_type;
    return EOK;
}

/* Create special in-memory nodes, currently pathname socket placeholders. */
static int tmpfs_mknod(void *parent, const char *name, vfs_node_t node)
{
    if (!node || !(node->type & file_socket) || !vfs_node_supports_device_nodes(node)) return -EOPNOTSUPP;
    int status = tmpfs_mk(parent, name, node, 0);
    if (status != EOK) return status;
    tmpfs_file_t *handle = node->handle;
    handle->node_type    = node->type;
    return EOK;
}

/* Share only data and device operations. The caller owns its namespace and mount lifetime. */
void tmpfs_init_file_ops(vfs_callback_t ops)
{
    ops->open                  = vfs_stub_open;
    ops->close                 = vfs_stub_close;
    ops->readlink              = vfs_stub_readlink;
    ops->read                  = tmpfs_read;
    ops->write                 = tmpfs_write;
    ops->resize                = tmpfs_resize;
    ops->free                  = tmpfs_free;
    ops->ioctl                 = tmpfs_ioctl;
    ops->poll                  = tmpfs_poll;
    ops->file_open             = tmpfs_file_open;
    ops->file_release          = tmpfs_file_release;
    ops->file_descriptor_close = tmpfs_file_descriptor_close;
    ops->file_mmap             = tmpfs_file_mmap;
    ops->file_read             = tmpfs_file_read;
    ops->file_write            = tmpfs_file_write;
    ops->file_read_user        = tmpfs_file_read_user;
    ops->file_write_user       = tmpfs_file_write_user;
    ops->file_ioctl            = tmpfs_file_ioctl;
    ops->file_poll             = tmpfs_file_poll;
    ops->file_poll_source      = tmpfs_file_poll_source;
}

static struct vfs_callback tmpfs_callbacks = {
    .mount   = tmpfs_mount,
    .unmount = tmpfs_umount,
    .mkdir   = tmpfs_mkdir,
    .mkfile  = tmpfs_mkfile,
    .mknod   = tmpfs_mknod,
    .link    = tmpfs_link,
    .symlink = tmpfs_symlink,
    .stat    = tmpfs_stat,
    .dup     = tmpfs_dup,
    .del     = tmpfs_delete,
    .rename  = tmpfs_rename,
};

/* Register tmpfs with the VFS layer (initialize tmpfs) */
void tmpfs_regist(void)
{
    tmpfs_init_file_ops(&tmpfs_callbacks);
    tmpfs_id = vfs_regist_fs_flags("tmpfs", &tmpfs_callbacks, VFS_FS_NODEV | VFS_FS_DEVICE_NODES | VFS_FS_FIFO);
    if (!(tmpfs_id & ERRNO_MASK)) plogk("tmpfs: Filesystem registered (fsid=%d)\n", tmpfs_id);
    if (tmpfs_id & ERRNO_MASK) plogk("tmpfs: Register error (%d)\n", tmpfs_id);

    /*
     * Virtual filesystems that systemd expects to mount. They are all
     * memory-backed and can be backed by tmpfs for the purposes of
     * providing a mount point. Register them as distinct types so
     * `mount -t securityfs` etc succeeds and shows the correct type in
     * /proc/filesystems and /proc/mounts.
     */
    const char *virt_fs[] = {"securityfs",  "selinuxfs", "bpf",      "bpffs", "debugfs", "tracefs", "hugetlbfs", "mqueue",  "fusectl", "configfs",
                             "binfmt_misc", "autofs",    "efivarfs", "ramfs", "pstore",  "cgroup",  "nsfs",      "overlay", "fuse"};
    for (size_t i = 0; i < sizeof(virt_fs) / sizeof(virt_fs[0]); i++) {
        int id = vfs_regist_fs_flags(virt_fs[i], &tmpfs_callbacks, VFS_FS_NODEV | VFS_FS_FIFO);
        if (id & ERRNO_MASK) plogk("tmpfs: alias %s register failed (%d)\n", virt_fs[i], id);
    }
}
