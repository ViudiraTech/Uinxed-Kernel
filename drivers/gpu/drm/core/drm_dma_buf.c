/*
 *
 *      drm_dma_buf.c
 *      DRM PRIME dma-buf anonymous VFS file descriptor implementation
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/drm.h>
#include <drivers/gpu/drm/drm_dma_buf.h>
#include <fs/core/vfs.h>
#include <fs/core/vfs_stub.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/stdlib.h>
#include <mem/heap.h>
#include <process/fcntl.h>
#include <process/process.h>
#include <process/uaccess.h>
#include <syscall/ioctl.h>

#if CONFIG_DRM

static int dmabuf_fsid = -1;

struct drm_dma_buf {
        struct drm_gem_object *obj;
};

/* Drop the GEM reference held by the dma-buf on node teardown. */
static int dmabuf_free_handle(void *handle)
{
    struct drm_dma_buf *db = handle;
    if (!db) return EOK;
    if (db->obj) drm_gem_object_put(db->obj);
    free(db);
    return EOK;
}

/* Refresh VFS size metadata for fstat / lseek(SEEK_END). */
static int dmabuf_stat(void *file, vfs_node_t node)
{
    struct drm_dma_buf *db = file;
    if (!db || !db->obj || !node) return -EINVAL;
    node->size     = db->obj->size;
    node->realsize = db->obj->size;
    return EOK;
}

/* Support DMA_BUF_IOCTL_SYNC cache/ordering brackets. */
static int dmabuf_ioctl(void *file, size_t req, void *arg)
{
    struct drm_dma_buf *db = file;
    if (!db || !db->obj) return -EBADF;

    if ((unsigned int)_IOC_TYPE(req) == 'b' && (unsigned int)_IOC_NR(req) == 0) {
        struct dma_buf_sync sync;
        if (!arg || copy_from_user(&sync, arg, sizeof(sync))) return -EFAULT;
        if (sync.flags & ~DMA_BUF_SYNC_VALID_FLAGS_MASK) return -EINVAL;
        __sync_synchronize();
        return 0;
    }
    return -ENOTTY;
}

/* Delegate mmap(dmabuf_fd, ...) to the backing GEM object's mmap helper. */
static void *dmabuf_file_mmap(vfs_node_t node, void *private_data, size_t offset, size_t size, int flags, struct vm_area *vma)
{
    (void)private_data;
    if (!node || !node->handle) return NULL;
    struct drm_dma_buf *db = node->handle;
    if (!db->obj) return NULL;
    drm_gem_object_get(db->obj);
    return drm_gem_mmap_obj(db->obj, offset, size, flags, vma);
}

/* Register the anonymous dmabuf VFS filesystem. */
void drm_dma_buf_init(void)
{
    vfs_callback_t cb = calloc(1, sizeof(struct vfs_callback));
    if (!cb) return;

    cb->close     = vfs_stub_close;
    cb->read      = vfs_stub_read;
    cb->write     = vfs_stub_write;
    cb->stat      = dmabuf_stat;
    cb->ioctl     = dmabuf_ioctl;
    cb->file_mmap = dmabuf_file_mmap;
    cb->free      = dmabuf_free_handle;
    cb->delete    = vfs_stub_del;
    cb->rename    = vfs_stub_rename;

    dmabuf_fsid = vfs_regist_fs("dmabuf", cb);
    if (dmabuf_fsid < 0) {
        plogk("dmabuf: Failed to register VFS callback.\n");
        free(cb);
        return;
    }
    plogk("dmabuf: Registered dma-buf subsystem (fsid=%d)\n", dmabuf_fsid);
}

/* Export @obj as an anonymous dmabuf VFS file descriptor installed into current's fd table. */
int drm_dma_buf_export_fd(struct drm_gem_object *obj, uint32_t flags, int *fd_out)
{
    if (!obj || !fd_out || dmabuf_fsid < 0) return -ENODEV;
    if (flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    struct drm_dma_buf *db = calloc(1, sizeof(*db));
    if (!db) return -ENOMEM;

    vfs_node_t node = vfs_node_alloc(NULL, "dmabuf");
    if (!node) {
        free(db);
        return -ENOMEM;
    }

    drm_gem_object_get(obj);
    db->obj = obj;

    /*
     * Mmap retains vma->vm_file and drops it on munmap: start refcount at 1
     * (matching memfd) so munmap never destroys the node while the fd is open.
     */
    node->refcount = 1;
    node->fsid     = (uint16_t)dmabuf_fsid;
    node->type     = file_none;
    node->flags |= VFS_NODE_NOCACHE;
    node->handle   = db;
    node->mode     = 0600;
    node->size     = obj->size;
    node->realsize = obj->size;

    uint64_t fd_flags = (flags & DRM_RDWR) ? O_RDWR : O_RDONLY;
    if (flags & DRM_CLOEXEC) fd_flags |= O_CLOEXEC;

    int fd = process_fd_install(proc, node, fd_flags);
    if (fd < 0) {
        drm_gem_object_put(db->obj);
        free(db);
        node->handle = NULL;
        vfs_free(node);
        return fd;
    }

    *fd_out = fd;
    return 0;
}

/* Resolve a dmabuf fd back to its retained struct drm_gem_object, or NULL. */
struct drm_gem_object *drm_dma_buf_get_obj(int fd)
{
    if (fd < 0 || dmabuf_fsid < 0) return NULL;
    process_t *proc = process_current();
    if (!proc) return NULL;

    process_file_t *file = process_fd_get(proc, fd);
    if (!file) return NULL;

    struct drm_gem_object *obj = NULL;
    if (file->node && (int)file->node->fsid == dmabuf_fsid && file->node->handle) {
        struct drm_dma_buf *db = file->node->handle;
        if (db->obj) {
            drm_gem_object_get(db->obj);
            obj = db->obj;
        }
    }
    process_file_put(file);
    return obj;
}

#endif // CONFIG_DRM
