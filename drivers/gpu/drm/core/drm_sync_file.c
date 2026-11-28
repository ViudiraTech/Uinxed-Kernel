/*
 *
 *      drm_sync_file.c
 *      DRM sync_file anonymous VFS file descriptor implementation
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/drm_sync_file.h>
#include <fs/core/vfs.h>
#include <fs/core/vfs_stub.h>
#include <ipc/poll.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/stdlib.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <process/fcntl.h>
#include <process/process.h>
#include <process/uaccess.h>
#include <syscall/ioctl.h>

#if CONFIG_DRM

#    define SYNC_FENCE_STACK_MAX 16

static int sync_file_fsid = -1;

struct sync_file {
        spinlock_t          lock;
        uint32_t            refcount;
        vfs_node_t          node;
        struct dma_fence   *fence;
        struct dma_fence_cb cb;
        char                name[32];
};

static inline void sync_file_get(struct sync_file *sf)
{
    __atomic_add_fetch(&sf->refcount, 1, __ATOMIC_RELAXED);
}

static inline void sync_file_put(struct sync_file *sf)
{
    if (__atomic_sub_fetch(&sf->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        if (sf->fence) dma_fence_put(sf->fence);
        free(sf);
    }
}

/* Wake poll/epoll waiters as soon as the backing dma_fence signals. */
static void sync_file_fence_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct sync_file *sf     = container_of(cb, struct sync_file, cb);
    uint64_t          rflags = spin_lock_irqsave(&sf->lock);
    if (sf->node) vfs_poll_notify(sf->node, POLLIN | POLLRDNORM);
    spin_unlock_irqrestore(&sf->lock, rflags);
    sync_file_put(sf);
}

/* Detach fence callback, clear node pointer under lock, and drop the VFS ref. */
static int sync_file_free_handle(void *handle)
{
    struct sync_file *sf = handle;
    if (!sf) return EOK;
    uint64_t rflags = spin_lock_irqsave(&sf->lock);
    sf->node        = NULL;
    spin_unlock_irqrestore(&sf->lock, rflags);

    uint32_t drops = 1;
    if (sf->fence && dma_fence_remove_callback(sf->fence, &sf->cb)) drops++;
    if (__atomic_sub_fetch(&sf->refcount, drops, __ATOMIC_ACQ_REL) == 0) {
        if (sf->fence) dma_fence_put(sf->fence);
        free(sf);
    }
    return EOK;
}

/* Poll readiness callback: signaled sync_files are immediately readable. */
static int sync_file_poll(void *file, size_t events)
{
    struct sync_file *sf = file;
    if (!sf || !sf->fence) return 0;
    if (!dma_fence_is_signaled(sf->fence)) return 0;
    return (int)(events & (POLLIN | POLLRDNORM));
}

/* Format a human-readable label for SYNC_IOC_FILE_INFO. */
static void sync_file_format_name(struct sync_file *sf, const char *requested)
{
    if (requested && requested[0]) {
        strncpy(sf->name, requested, sizeof(sf->name) - 1);
        sf->name[sizeof(sf->name) - 1] = '\0';
        return;
    }
    const char *drv = (sf->fence->ops && sf->fence->ops->get_driver_name) ? sf->fence->ops->get_driver_name(sf->fence) : "drm";
    const char *tl  = (sf->fence->ops && sf->fence->ops->get_timeline_name) ? sf->fence->ops->get_timeline_name(sf->fence) : "fence";
    (void)snprintf(sf->name, sizeof(sf->name), "%.14s-%.15s", drv, tl);
}

/* Flatten leaf fences of @a and @b into @out (deduplicating identical pointers), returning count. */
static uint32_t collect_unique_leaves(struct dma_fence *a, struct dma_fence *b, struct dma_fence **out, uint32_t cap)
{
    uint32_t          total     = 0;
    struct dma_fence *inputs[2] = {a, b};

    for (int k = 0; k < 2; k++) {
        struct dma_fence *leaves[SYNC_FENCE_STACK_MAX];
        uint32_t          n = dma_fence_get_leaf_fences(inputs[k], leaves, SYNC_FENCE_STACK_MAX);
        if (n > SYNC_FENCE_STACK_MAX) n = SYNC_FENCE_STACK_MAX;
        for (uint32_t i = 0; i < n && total < cap; i++) {
            bool dup = false;
            for (uint32_t j = 0; j < total; j++) {
                if (out[j] == leaves[i]) {
                    dup = true;
                    break;
                }
            }
            if (!dup) out[total++] = leaves[i];
        }
    }
    return total;
}

/* Allocate a sync_file wrapper node + callback around a retained reference on @fence. */
static int sync_file_alloc_node(struct dma_fence *fence, const char *name, vfs_node_t *out_node)
{
    if (!fence || !out_node || sync_file_fsid < 0) return -ENODEV;

    struct sync_file *sf = calloc(1, sizeof(*sf));
    if (!sf) return -ENOMEM;

    vfs_node_t node = vfs_node_alloc(NULL, "sync_file");
    if (!node) {
        free(sf);
        return -ENOMEM;
    }

    node->fsid   = (uint16_t)sync_file_fsid;
    node->type   = file_stream;
    node->handle = sf;
    node->mode   = 0600;

    __atomic_store_n(&sf->refcount, 1, __ATOMIC_RELAXED);
    sf->node  = node;
    sf->fence = dma_fence_get(fence);
    sync_file_format_name(sf, name);

    /* Hold a reference for the async callback; non-mmap fds use refcount=0 on node. */
    sync_file_get(sf);
    if (dma_fence_add_callback(sf->fence, &sf->cb, sync_file_fence_cb) != 0) sync_file_put(sf);
    *out_node = node;
    return 0;
}

/* Install a named sync_file fd into the current process. */
static int sync_file_install_named(struct dma_fence *fence, const char *name, uint64_t fd_flags)
{
    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    vfs_node_t node = NULL;
    int        ret  = sync_file_alloc_node(fence, name, &node);
    if (ret < 0) return ret;

    int fd = process_fd_install(proc, node, fd_flags);
    if (fd < 0) {
        (void)vfs_close(node);
        return fd;
    }
    return fd;
}

/* Implement SYNC_IOC_MERGE. */
static int sync_file_ioctl_merge(struct sync_file *sf, void *arg)
{
    struct sync_merge_data data;
    if (!arg || copy_from_user(&data, arg, sizeof(data))) return -EFAULT;
    if (data.flags || data.pad) return -EINVAL;

    data.name[sizeof(data.name) - 1] = '\0';
    struct dma_fence *fence2         = sync_file_get_fence(data.fd2);
    if (!fence2) return -EINVAL;

    struct dma_fence *merged = NULL;
    if (sf->fence == fence2) {
        merged = dma_fence_get(sf->fence);
    } else {
        struct dma_fence *leaves[SYNC_FENCE_STACK_MAX * 2];
        uint32_t          n = collect_unique_leaves(sf->fence, fence2, leaves, SYNC_FENCE_STACK_MAX * 2);
        merged              = dma_fence_array_create(n, leaves);
    }
    dma_fence_put(fence2);
    if (!merged) return -ENOMEM;

    int fd = sync_file_install_named(merged, data.name, O_RDWR | O_CLOEXEC);
    dma_fence_put(merged);
    if (fd < 0) return fd;

    data.fence = fd;
    if (copy_to_user(arg, &data, sizeof(data))) {
        process_t *proc = process_current();
        if (proc) (void)process_fd_close(proc, fd);
        return -EFAULT;
    }
    return 0;
}

/* Fill one sync_fence_info record from a dma_fence. */
static void fill_fence_info(struct sync_fence_info *out, struct dma_fence *fence)
{
    memset(out, 0, sizeof(*out));
    const char *drv = (fence->ops && fence->ops->get_driver_name) ? fence->ops->get_driver_name(fence) : "drm";
    const char *tl  = (fence->ops && fence->ops->get_timeline_name) ? fence->ops->get_timeline_name(fence) : "fence";
    strncpy(out->driver_name, drv, sizeof(out->driver_name) - 1);
    strncpy(out->obj_name, tl, sizeof(out->obj_name) - 1);
    if (fence->error < 0)
        out->status = fence->error;
    else
        out->status = dma_fence_is_signaled(fence) ? 1 : 0;
    out->timestamp_ns = fence->timestamp_ns;
}

/* Implement SYNC_IOC_FILE_INFO. */
static int sync_file_ioctl_info(struct sync_file *sf, void *arg)
{
    struct sync_file_info info;
    if (!arg || copy_from_user(&info, arg, sizeof(info))) return -EFAULT;

    if (info.flags || info.pad) return -EINVAL;

    struct dma_fence *leaves[SYNC_FENCE_STACK_MAX * 2];
    uint32_t          num_fences = dma_fence_get_leaf_fences(sf->fence, leaves, SYNC_FENCE_STACK_MAX * 2);
    uint32_t          actual_arr = MIN(num_fences, (uint32_t)(SYNC_FENCE_STACK_MAX * 2));

    if (info.num_fences) {
        if (info.num_fences < num_fences) return -ENOMEM;
        if (!info.sync_fence_info) return -EFAULT;

        size_t                  bytes = (size_t)actual_arr * sizeof(struct sync_fence_info);
        struct sync_fence_info *kinfo = calloc(actual_arr ? actual_arr : 1, sizeof(*kinfo));
        if (!kinfo) return -ENOMEM;

        for (uint32_t i = 0; i < actual_arr; i++) fill_fence_info(&kinfo[i], leaves[i]);
        int err = copy_to_user((void *)(uintptr_t)info.sync_fence_info, kinfo, bytes);
        free(kinfo);
        if (err) return -EFAULT;
    }

    memcpy(info.name, sf->name, sizeof(info.name));
    if (sf->fence->error < 0)
        info.status = sf->fence->error;
    else
        info.status = dma_fence_is_signaled(sf->fence) ? 1 : 0;
    info.num_fences = num_fences;

    return copy_to_user(arg, &info, sizeof(info)) ? -EFAULT : 0;
}

/* Implement SYNC_IOC_SET_DEADLINE. */
static int sync_file_ioctl_set_deadline(struct sync_file *sf, void *arg)
{
    struct sync_set_deadline dl;
    if (!arg || copy_from_user(&dl, arg, sizeof(dl))) return -EFAULT;
    if (dl.pad) return -EINVAL;
    dma_fence_set_deadline(sf->fence, dl.deadline_ns);
    return 0;
}

/* VFS ioctl dispatch for sync_file descriptors. */
static int sync_file_ioctl(void *file, size_t req, void *arg)
{
    struct sync_file *sf = file;
    if (!sf || !sf->fence) return -EBADF;

    switch ((unsigned int)_IOC_NR(req)) {
        case 3 :
            return sync_file_ioctl_merge(sf, arg);
        case 4 :
            return sync_file_ioctl_info(sf, arg);
        case 5 :
            return sync_file_ioctl_set_deadline(sf, arg);
        default :
            return -ENOTTY;
    }
}

/* Register the anonymous sync_file VFS filesystem. */
void sync_file_init(void)
{
    vfs_callback_t cb = calloc(1, sizeof(struct vfs_callback));
    if (!cb) return;

    cb->close  = vfs_stub_close;
    cb->read   = vfs_stub_read;
    cb->write  = vfs_stub_write;
    cb->ioctl  = sync_file_ioctl;
    cb->poll   = sync_file_poll;
    cb->free   = sync_file_free_handle;
    cb->delete = vfs_stub_del;
    cb->rename = vfs_stub_rename;

    sync_file_fsid = vfs_regist_fs("sync_file", cb);
    if (sync_file_fsid < 0) {
        plogk("sync_file: Failed to register VFS callback.\n");
        free(cb);
        return;
    }
    plogk("sync_file: Registered sync_file subsystem (fsid=%d)\n", sync_file_fsid);
}

/* Wrap @fence in an anonymous sync_file VFS node and install it into current's fd table. */
int sync_file_install_fd(struct dma_fence *fence, uint64_t fd_flags)
{
    return sync_file_install_named(fence, NULL, fd_flags);
}

/* Retrieve a retained dma_fence reference from a sync_file file descriptor, or NULL. */
struct dma_fence *sync_file_get_fence(int fd)
{
    if (fd < 0 || sync_file_fsid < 0) return NULL;
    process_t *proc = process_current();
    if (!proc) return NULL;

    process_file_t *file = process_fd_get(proc, fd);
    if (!file) return NULL;

    struct dma_fence *fence = NULL;
    if (file->node && (int)file->node->fsid == sync_file_fsid && file->node->handle) {
        struct sync_file *sf = file->node->handle;
        if (sf->fence) fence = dma_fence_get(sf->fence);
    }
    process_file_put(file);
    return fence;
}

#endif // CONFIG_DRM
