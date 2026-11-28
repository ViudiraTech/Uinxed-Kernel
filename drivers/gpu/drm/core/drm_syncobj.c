/*
 *
 *      drm_syncobj.c
 *      DRM binary and timeline sync object implementation
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/drm.h>
#include <drivers/gpu/drm/drm_sync_file.h>
#include <drivers/gpu/drm/drm_syncobj.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/stddef.h>
#include <libs/std/stdlib.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <process/fcntl.h>
#include <process/process.h>
#include <process/sched.h>
#include <process/uaccess.h>

#if CONFIG_DRM

#    define SYNCOBJ_COMPACT_THRESHOLD 32
#    define SYNCOBJ_STACK_MAX         32

/* Allocate a fresh syncobj with refcount = 1 (and stub fence if initially signaled). */
static struct drm_syncobj *syncobj_alloc(uint32_t flags)
{
    struct drm_syncobj *so = calloc(1, sizeof(*so));
    if (!so) return NULL;

    __atomic_store_n(&so->refcount, 1, __ATOMIC_RELAXED);
    so->lock.lock   = 0;
    so->lock.rflags = 0;
    wait_queue_init(&so->waitq);
    ilist_init(&so->chain_list);
    if (flags & DRM_SYNCOBJ_CREATE_SIGNALED) so->fence = dma_fence_get_stub();
    return so;
}

/* Increment reference count on @syncobj. */
struct drm_syncobj *drm_syncobj_get(struct drm_syncobj *syncobj)
{
    if (!syncobj) return NULL;
    __atomic_add_fetch(&syncobj->refcount, 1, __ATOMIC_RELAXED);
    return syncobj;
}

/* Decrement reference count on @syncobj and free at zero. */
void drm_syncobj_put(struct drm_syncobj *syncobj)
{
    if (!syncobj) return;
    if (__atomic_sub_fetch(&syncobj->refcount, 1, __ATOMIC_ACQ_REL) != 0) return;

    dma_fence_put(syncobj->fence);
    while (!ilist_is_empty(&syncobj->chain_list)) {
        ilist_node_t             *pos   = syncobj->chain_list.next;
        struct drm_syncobj_chain *entry = container_of(pos, struct drm_syncobj_chain, node);
        (void)ilist_remove(pos);
        dma_fence_put(entry->fence);
        free(entry);
    }
    free(syncobj);
}

static int syncobj_idr_free_cb(uint32_t id, void *ptr, void *data)
{
    (void)id;
    (void)data;
    drm_syncobj_put((struct drm_syncobj *)ptr);
    return 0;
}

/* Initialize per-file syncobj handle tracking inside drm_file_alloc(). */
void drm_syncobj_open(struct drm_file *file_priv)
{
    if (!file_priv) return;
    file_priv->syncobj_lock.lock   = 0;
    file_priv->syncobj_lock.rflags = 0;
    drm_idr_init(&file_priv->syncobj_idr);
}

/* Release all syncobj handles owned by @file_priv during drm_file_free(). */
void drm_syncobj_release(struct drm_file *file_priv)
{
    if (!file_priv) return;
    uint64_t rflags = spin_lock_irqsave(&file_priv->syncobj_lock);
    (void)drm_idr_for_each(&file_priv->syncobj_idr, syncobj_idr_free_cb, NULL);
    drm_idr_destroy(&file_priv->syncobj_idr);
    spin_unlock_irqrestore(&file_priv->syncobj_lock, rflags);
}

/* Look up a syncobj by handle and return an extra reference, or NULL. */
struct drm_syncobj *drm_syncobj_find(struct drm_file *file_priv, uint32_t handle)
{
    if (!file_priv || !handle) return NULL;
    uint64_t            rflags = spin_lock_irqsave(&file_priv->syncobj_lock);
    struct drm_syncobj *so     = drm_idr_find(&file_priv->syncobj_idr, handle);
    if (so) (void)drm_syncobj_get(so);
    spin_unlock_irqrestore(&file_priv->syncobj_lock, rflags);
    return so;
}

/* Free a detached list of chain nodes outside syncobj->lock. */
static void syncobj_free_retired_list(ilist_node_t *retired)
{
    while (!ilist_is_empty(retired)) {
        ilist_node_t             *pos = retired->next;
        struct drm_syncobj_chain *cn  = container_of(pos, struct drm_syncobj_chain, node);
        (void)ilist_remove(pos);
        dma_fence_put(cn->fence);
        free(cn);
    }
}

/* Advance signaled_point and move retired prefix nodes to @retired under syncobj->lock. */
static void syncobj_compact_locked(struct drm_syncobj *so, bool force, ilist_node_t *retired)
{
    uint32_t count = 0;
    for (ilist_node_t *p = so->chain_list.next; p != &so->chain_list; p = p->next) count++;

    while (!ilist_is_empty(&so->chain_list)) {
        struct drm_syncobj_chain *head = container_of(so->chain_list.next, struct drm_syncobj_chain, node);
        if (!dma_fence_is_signaled(head->fence)) break;
        if (head->point > so->signaled_point) so->signaled_point = head->point;
        if (!force && count <= SYNCOBJ_COMPACT_THRESHOLD) {
            /* Keep advancing signaled_point across remaining contiguous signaled nodes. */
            ilist_node_t *cur = head->node.next;
            while (cur != &so->chain_list) {
                struct drm_syncobj_chain *cn = container_of(cur, struct drm_syncobj_chain, node);
                if (!dma_fence_is_signaled(cn->fence)) break;
                if (cn->point > so->signaled_point) so->signaled_point = cn->point;
                cur = cur->next;
            }
            break;
        }
        (void)ilist_remove(&head->node);
        (void)ilist_insert_before(retired, &head->node);
        count--;
    }
}

/* Replace binary fence (point == 0) on @syncobj and wake submit waiters. */
void drm_syncobj_replace_fence(struct drm_syncobj *syncobj, struct dma_fence *fence)
{
    if (!syncobj) return;
    struct dma_fence *new_fence = dma_fence_get(fence);
    ilist_node_t      retired;
    ilist_init(&retired);

    uint64_t          rflags = spin_lock_irqsave(&syncobj->lock);
    struct dma_fence *old    = syncobj->fence;
    syncobj->fence           = new_fence;
    while (!ilist_is_empty(&syncobj->chain_list)) {
        ilist_node_t *pos = syncobj->chain_list.next;
        (void)ilist_remove(pos);
        (void)ilist_insert_before(&retired, pos);
    }
    syncobj->signaled_point = 0;
    syncobj->last_submitted = 0;
    spin_unlock_irqrestore(&syncobj->lock, rflags);

    dma_fence_put(old);
    syncobj_free_retired_list(&retired);
    (void)wait_queue_wake_all(&syncobj->waitq);
}

/* Attach @fence at timeline @point (or binary if @point == 0). */
int drm_syncobj_add_point(struct drm_syncobj *syncobj, struct dma_fence *fence, uint64_t point)
{
    if (!syncobj || !fence) return -EINVAL;
    if (point == 0) {
        drm_syncobj_replace_fence(syncobj, fence);
        return 0;
    }

    struct drm_syncobj_chain *item = calloc(1, sizeof(*item));
    if (!item) return -ENOMEM;

    ilist_init(&item->node);
    item->point = point;
    item->fence = dma_fence_get(fence);

    ilist_node_t retired;
    ilist_init(&retired);

    uint64_t rflags = spin_lock_irqsave(&syncobj->lock);
    if (point <= syncobj->signaled_point) {
        spin_unlock_irqrestore(&syncobj->lock, rflags);
        dma_fence_put(item->fence);
        free(item);
        return 0;
    }

    ilist_node_t *insert_pos = &syncobj->chain_list;
    for (ilist_node_t *p = syncobj->chain_list.next; p != &syncobj->chain_list; p = p->next) {
        struct drm_syncobj_chain *cn = container_of(p, struct drm_syncobj_chain, node);
        if (cn->point == point) {
            struct dma_fence *old = cn->fence;
            cn->fence             = item->fence;
            if (point > syncobj->last_submitted) syncobj->last_submitted = point;
            syncobj_compact_locked(syncobj, true, &retired);
            spin_unlock_irqrestore(&syncobj->lock, rflags);
            dma_fence_put(old);
            free(item);
            syncobj_free_retired_list(&retired);
            (void)wait_queue_wake_all(&syncobj->waitq);
            return 0;
        }
        if (cn->point > point) {
            insert_pos = p;
            break;
        }
    }

    (void)ilist_insert_before(insert_pos, &item->node);
    if (point > syncobj->last_submitted) syncobj->last_submitted = point;
    syncobj_compact_locked(syncobj, false, &retired);
    spin_unlock_irqrestore(&syncobj->lock, rflags);

    syncobj_free_retired_list(&retired);
    (void)wait_queue_wake_all(&syncobj->waitq);
    return 0;
}

/* Extract a fence covering @point while caller does NOT hold syncobj->lock. Returns 0, -ENOENT (not yet submitted), or -ENOMEM. */
static int syncobj_snapshot_fence(struct drm_syncobj *so, uint64_t point, struct dma_fence **out_fence)
{
    ilist_node_t retired;
    ilist_init(&retired);

    uint64_t rflags = spin_lock_irqsave(&so->lock);

    if (point == 0) {
        if (so->fence) {
            *out_fence = dma_fence_get(so->fence);
            spin_unlock_irqrestore(&so->lock, rflags);
            return 0;
        }
        if (ilist_is_empty(&so->chain_list)) {
            if (so->signaled_point > 0) {
                *out_fence = dma_fence_get_stub();
                spin_unlock_irqrestore(&so->lock, rflags);
                return 0;
            }
            spin_unlock_irqrestore(&so->lock, rflags);
            return -ENOENT;
        }
    } else {
        syncobj_compact_locked(so, false, &retired);
        if (point <= so->signaled_point) {
            *out_fence = dma_fence_get_stub();
            spin_unlock_irqrestore(&so->lock, rflags);
            syncobj_free_retired_list(&retired);
            return 0;
        }
        if (so->last_submitted < point) {
            spin_unlock_irqrestore(&so->lock, rflags);
            syncobj_free_retired_list(&retired);
            return -ENOENT;
        }
    }

    struct dma_fence *stack_fences[SYNCOBJ_STACK_MAX];
    uint32_t          count = 0;
    for (ilist_node_t *p = so->chain_list.next; p != &so->chain_list && count < SYNCOBJ_STACK_MAX; p = p->next) {
        struct drm_syncobj_chain *cn = container_of(p, struct drm_syncobj_chain, node);
        if (point != 0 && cn->point > point) break;
        if (!dma_fence_is_signaled(cn->fence)) stack_fences[count++] = dma_fence_get(cn->fence);
    }
    spin_unlock_irqrestore(&so->lock, rflags);
    syncobj_free_retired_list(&retired);

    if (count == 0) {
        *out_fence = dma_fence_get_stub();
        return 0;
    }

    struct dma_fence *res = dma_fence_array_create(count, stack_fences);
    for (uint32_t i = 0; i < count; i++) dma_fence_put(stack_fences[i]);
    if (!res) return -ENOMEM;
    *out_fence = res;
    return 0;
}

/*
 * Resolve a dma_fence representing @point on handle @handle (0 = binary).
 * Supports DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT when point is not yet attached.
 */
int drm_syncobj_find_fence(struct drm_file *file_priv, uint32_t handle, uint64_t point, uint64_t flags, struct dma_fence **fence)
{
    if (!file_priv || !fence) return -EINVAL;

    struct drm_syncobj *so = drm_syncobj_find(file_priv, handle);
    if (!so) return -ENOENT;

    int ret = syncobj_snapshot_fence(so, point, fence);
    if (ret == -ENOENT && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
        drm_syncobj_put(so);
        return -EINVAL;
    }

    while (ret == -ENOENT) {
        if (signal_has_interrupting_pending_current()) {
            drm_syncobj_put(so);
            return -ERESTARTSYS;
        }
        wait_queue_prepare(&so->waitq);
        ret = syncobj_snapshot_fence(so, point, fence);
        if (ret != -ENOENT) {
            wait_queue_cancel(&so->waitq);
            break;
        }
        wait_queue_sleep();
        ret = syncobj_snapshot_fence(so, point, fence);
    }

    drm_syncobj_put(so);
    return ret;
}

/* Compute relative timeout_ns from an absolute CLOCK_MONOTONIC deadline. */
static int64_t abs_deadline_to_rel_ns(int64_t timeout_nsec)
{
    if (timeout_nsec == INT64_MAX) return -1;
    uint64_t now = timer_monotonic_ns();
    if (timeout_nsec <= 0 || (uint64_t)timeout_nsec <= now) return 0;
    uint64_t diff = (uint64_t)timeout_nsec - now;
    return (diff > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)diff;
}

/* Common implementation of binary and timeline SYNCOBJ_WAIT ioctls. */
static int syncobj_wait_common(struct drm_file *file_priv, uint64_t handles_ptr, uint64_t points_ptr, uint32_t count, int64_t abs_timeout_nsec, uint32_t flags, uint32_t *first_signaled_out)
{
    if (count == 0) return -EINVAL;
    if (flags & ~(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)) return -EINVAL;
    if (!handles_ptr) return -EFAULT;

    uint32_t *handles = calloc(count, sizeof(*handles));
    uint64_t *points  = calloc(count, sizeof(*points));
    if (!handles || !points) {
        free(points);
        free(handles);
        return -ENOMEM;
    }

    int err = copy_from_user(handles, (const void *)(uintptr_t)handles_ptr, (size_t)count * sizeof(*handles));
    if (!err && points_ptr) err = copy_from_user(points, (const void *)(uintptr_t)points_ptr, (size_t)count * sizeof(*points));
    if (err) {
        free(points);
        free(handles);
        return -EFAULT;
    }

    struct drm_syncobj **sos = calloc(count, sizeof(*sos));
    if (!sos) {
        free(points);
        free(handles);
        return -ENOMEM;
    }

    for (uint32_t i = 0; i < count; i++) {
        sos[i] = drm_syncobj_find(file_priv, handles[i]);
        if (!sos[i]) {
            for (uint32_t j = 0; j < i; j++) drm_syncobj_put(sos[j]);
            free(sos);
            free(points);
            free(handles);
            return -ENOENT;
        }
    }

    struct dma_fence **fences = calloc(count, sizeof(*fences));
    if (!fences) {
        for (uint32_t i = 0; i < count; i++) drm_syncobj_put(sos[i]);
        free(sos);
        free(points);
        free(handles);
        return -ENOMEM;
    }

    int ret = 0;
    for (;;) {
        bool     wait_all  = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
        bool     any_ready = false;
        bool     all_ready = true;
        uint32_t ready_idx = 0;
        uint32_t missing   = 0;

        for (uint32_t i = 0; i < count; i++) {
            struct dma_fence *f = NULL;
            int               s = syncobj_snapshot_fence(sos[i], points[i], &f);
            if (s == 0) {
                fences[i] = f;
                if ((flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) || dma_fence_is_signaled(f)) {
                    /* WAIT_AVAILABLE succeeds as soon as a fence is attached; otherwise require signaled. */
                    if (!any_ready) ready_idx = i;
                    any_ready = true;
                } else {
                    all_ready = false;
                }
            } else if (s == -ENOENT) {
                fences[i] = NULL;
                all_ready = false;
                missing++;
            } else {
                ret = s;
                break;
            }
        }
        if (ret < 0) break;

        if ((wait_all && all_ready) || (!wait_all && any_ready)) {
            if (!wait_all && first_signaled_out) *first_signaled_out = ready_idx;
            ret = 0;
            break;
        }

        if (missing && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)) {
            ret = -EINVAL;
            break;
        }

        int64_t rel_ns = abs_deadline_to_rel_ns(abs_timeout_nsec);
        if (rel_ns == 0) {
            ret = -ETIME;
            break;
        }

        if (missing == 0 && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE)) {
            if (wait_all) {
                for (uint32_t i = 0; i < count && ret == 0; i++) {
                    if (!dma_fence_is_signaled(fences[i])) {
                        int64_t rem = abs_deadline_to_rel_ns(abs_timeout_nsec);
                        ret         = dma_fence_wait(fences[i], true, rem);
                    }
                }
            } else {
                uint32_t sig_i = 0;
                ret            = dma_fence_wait_any(fences, count, true, rel_ns, &sig_i);
                if (ret == 0 && first_signaled_out) *first_signaled_out = sig_i;
            }
            if (ret == -ETIMEDOUT) ret = -ETIME;
            break;
        }

        /* At least one fence is missing (WAIT_FOR_SUBMIT): sleep briefly on the first missing syncobj. */
        struct drm_syncobj *wait_so = NULL;
        for (uint32_t i = 0; i < count; i++) {
            if (!fences[i]) {
                wait_so = sos[i];
                break;
            }
        }
        for (uint32_t i = 0; i < count; i++) {
            dma_fence_put(fences[i]);
            fences[i] = NULL;
        }

        if (signal_has_interrupting_pending_current()) {
            ret = -ERESTARTSYS;
            break;
        }
        wait_queue_prepare(&wait_so->waitq);
        struct dma_fence *probe = NULL;
        uint32_t          idx   = 0;
        while (idx < count && sos[idx] != wait_so) idx++;
        if (syncobj_snapshot_fence(wait_so, points[idx], &probe) == 0) {
            dma_fence_put(probe);
            wait_queue_cancel(&wait_so->waitq);
            continue;
        }
        if (rel_ns < 0) {
            wait_queue_sleep();
        } else {
            uint64_t deadline = sched_ticks() + timer_ns_to_ticks_ceil((uint64_t)rel_ns);
            if (wait_queue_wait_timed(&wait_so->waitq, deadline) == -ETIMEDOUT && abs_deadline_to_rel_ns(abs_timeout_nsec) == 0) {
                ret = -ETIME;
                break;
            }
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        dma_fence_put(fences[i]);
        drm_syncobj_put(sos[i]);
    }
    free(fences);
    free(sos);
    free(points);
    free(handles);
    return ret;
}

/* Guard syncobj ioctl execution behind driver feature flags. */
static int syncobj_check_support(struct drm_device *dev, bool timeline)
{
    if (!dev || !dev->driver) return -ENODEV;
    if (!(dev->driver->driver_features & DRIVER_SYNCOBJ)) return -EOPNOTSUPP;
    if (timeline && !(dev->driver->driver_features & DRIVER_SYNCOBJ_TIMELINE)) return -EOPNOTSUPP;
    return 0;
}

/* DRM_IOCTL_SYNCOBJ_CREATE */
int drm_syncobj_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, false);
    if (sup < 0) return sup;
    struct drm_syncobj_create *args = data;
    if (!args || !file_priv) return -EINVAL;
    if (args->flags & ~DRM_SYNCOBJ_CREATE_SIGNALED) return -EINVAL;

    struct drm_syncobj *so = syncobj_alloc(args->flags);
    if (!so) return -ENOMEM;

    uint32_t handle = 0;
    uint64_t rflags = spin_lock_irqsave(&file_priv->syncobj_lock);
    int      ret    = drm_idr_alloc(&file_priv->syncobj_idr, so, 1, 0, &handle);
    spin_unlock_irqrestore(&file_priv->syncobj_lock, rflags);
    if (ret < 0) {
        drm_syncobj_put(so);
        return ret;
    }

    args->handle = handle;
    return 0;
}

/* DRM_IOCTL_SYNCOBJ_DESTROY */
int drm_syncobj_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, false);
    if (sup < 0) return sup;
    struct drm_syncobj_destroy *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;

    uint64_t            rflags = spin_lock_irqsave(&file_priv->syncobj_lock);
    struct drm_syncobj *so     = drm_idr_remove(&file_priv->syncobj_idr, args->handle);
    spin_unlock_irqrestore(&file_priv->syncobj_lock, rflags);
    if (!so) return -EINVAL;

    drm_syncobj_put(so);
    return 0;
}

/* DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD (supports EXPORT_SYNC_FILE). */
int drm_syncobj_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_syncobj_handle *args = data;
    if (!args || !file_priv) return -EINVAL;
    int sup = syncobj_check_support(dev, (args->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE) != 0);
    if (sup < 0) return sup;
    if (args->pad) return -EINVAL;

    if (args->flags & ~(DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE | DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE)) return -EINVAL;
    if (!(args->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE)) return -EINVAL;

    uint64_t          pt    = (args->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_TIMELINE) ? args->point : 0;
    struct dma_fence *fence = NULL;
    int               ret   = drm_syncobj_find_fence(file_priv, args->handle, pt, 0, &fence);
    if (ret < 0) return ret;

    int fd = sync_file_install_fd(fence, O_RDWR | O_CLOEXEC);
    dma_fence_put(fence);
    if (fd < 0) return fd;

    args->fd = fd;
    return 0;
}

/* DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE (supports IMPORT_SYNC_FILE). */
int drm_syncobj_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_syncobj_handle *args = data;
    if (!args || !file_priv) return -EINVAL;
    int sup = syncobj_check_support(dev, (args->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE) != 0);
    if (sup < 0) return sup;
    if (args->pad) return -EINVAL;

    if (args->flags & ~(DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE | DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE)) return -EINVAL;
    if (!(args->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE)) return -EINVAL;

    struct drm_syncobj *so = drm_syncobj_find(file_priv, args->handle);
    if (!so) return -ENOENT;

    struct dma_fence *fence = sync_file_get_fence(args->fd);
    if (!fence) {
        drm_syncobj_put(so);
        return -EINVAL;
    }

    int ret = 0;
    if (args->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_TIMELINE)
        ret = drm_syncobj_add_point(so, fence, args->point);
    else
        drm_syncobj_replace_fence(so, fence);

    dma_fence_put(fence);
    drm_syncobj_put(so);
    return ret;
}

/* DRM_IOCTL_SYNCOBJ_WAIT */
int drm_syncobj_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, false);
    if (sup < 0) return sup;
    struct drm_syncobj_wait *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;
    return syncobj_wait_common(file_priv, args->handles, 0, args->count_handles, args->timeout_nsec, args->flags, &args->first_signaled);
}

/* DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT */
int drm_syncobj_timeline_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, true);
    if (sup < 0) return sup;
    struct drm_syncobj_timeline_wait *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;
    return syncobj_wait_common(file_priv, args->handles, args->points, args->count_handles, args->timeout_nsec, args->flags, &args->first_signaled);
}

/* Apply a callback operation to an array of syncobj handles. */
static int syncobj_array_apply(struct drm_file *file_priv, uint64_t handles_ptr, uint32_t count, struct dma_fence *new_fence)
{
    if (!count) return -EINVAL;
    if (!handles_ptr) return -EFAULT;

    uint32_t *handles = calloc(count, sizeof(*handles));
    if (!handles) return -ENOMEM;
    if (copy_from_user(handles, (const void *)(uintptr_t)handles_ptr, (size_t)count * sizeof(*handles))) {
        free(handles);
        return -EFAULT;
    }

    struct drm_syncobj **sos = calloc(count, sizeof(*sos));
    if (!sos) {
        free(handles);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < count; i++) {
        sos[i] = drm_syncobj_find(file_priv, handles[i]);
        if (!sos[i]) {
            for (uint32_t j = 0; j < i; j++) drm_syncobj_put(sos[j]);
            free(sos);
            free(handles);
            return -ENOENT;
        }
    }

    for (uint32_t i = 0; i < count; i++) {
        drm_syncobj_replace_fence(sos[i], new_fence);
        drm_syncobj_put(sos[i]);
    }
    free(sos);
    free(handles);
    return 0;
}

/* DRM_IOCTL_SYNCOBJ_RESET */
int drm_syncobj_reset_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, false);
    if (sup < 0) return sup;
    struct drm_syncobj_array *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;
    return syncobj_array_apply(file_priv, args->handles, args->count_handles, NULL);
}

/* DRM_IOCTL_SYNCOBJ_SIGNAL */
int drm_syncobj_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, false);
    if (sup < 0) return sup;
    struct drm_syncobj_array *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;
    return syncobj_array_apply(file_priv, args->handles, args->count_handles, dma_fence_get_stub());
}

/* DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL */
int drm_syncobj_timeline_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, true);
    if (sup < 0) return sup;
    struct drm_syncobj_timeline_array *args = data;
    if (!args || !file_priv || !args->count_handles || args->flags) return -EINVAL;
    if (!args->handles || !args->points) return -EFAULT;

    uint32_t *handles = calloc(args->count_handles, sizeof(*handles));
    uint64_t *points  = calloc(args->count_handles, sizeof(*points));
    if (!handles || !points) {
        free(points);
        free(handles);
        return -ENOMEM;
    }

    if (copy_from_user(handles, (const void *)(uintptr_t)args->handles, (size_t)args->count_handles * sizeof(*handles))
        || copy_from_user(points, (const void *)(uintptr_t)args->points, (size_t)args->count_handles * sizeof(*points))) {
        free(points);
        free(handles);
        return -EFAULT;
    }

    int ret = 0;
    for (uint32_t i = 0; i < args->count_handles; i++) {
        struct drm_syncobj *so = drm_syncobj_find(file_priv, handles[i]);
        if (!so) {
            ret = -ENOENT;
            break;
        }
        ret = drm_syncobj_add_point(so, dma_fence_get_stub(), points[i]);
        drm_syncobj_put(so);
        if (ret < 0) break;
    }

    free(points);
    free(handles);
    return ret;
}

/* DRM_IOCTL_SYNCOBJ_QUERY */
int drm_syncobj_query_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    int sup = syncobj_check_support(dev, true);
    if (sup < 0) return sup;
    struct drm_syncobj_timeline_array *args = data;
    if (!args || !file_priv || !args->count_handles) return -EINVAL;
    if (args->flags & ~DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) return -EINVAL;
    if (!args->handles || !args->points) return -EFAULT;

    uint32_t *handles = calloc(args->count_handles, sizeof(*handles));
    uint64_t *points  = calloc(args->count_handles, sizeof(*points));
    if (!handles || !points) {
        free(points);
        free(handles);
        return -ENOMEM;
    }

    if (copy_from_user(handles, (const void *)(uintptr_t)args->handles, (size_t)args->count_handles * sizeof(*handles))) {
        free(points);
        free(handles);
        return -EFAULT;
    }

    bool last_sub = (args->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) != 0;
    int  ret      = 0;
    for (uint32_t i = 0; i < args->count_handles; i++) {
        struct drm_syncobj *so = drm_syncobj_find(file_priv, handles[i]);
        if (!so) {
            ret = -ENOENT;
            break;
        }
        ilist_node_t retired;
        ilist_init(&retired);
        uint64_t rflags = spin_lock_irqsave(&so->lock);
        syncobj_compact_locked(so, false, &retired);
        if (last_sub) {
            points[i] = so->last_submitted;
        } else {
            uint64_t sig = so->signaled_point;
            for (ilist_node_t *p = so->chain_list.next; p != &so->chain_list; p = p->next) {
                struct drm_syncobj_chain *cn = container_of(p, struct drm_syncobj_chain, node);
                if (!dma_fence_is_signaled(cn->fence)) break;
                if (cn->point > sig) sig = cn->point;
            }
            points[i] = sig;
        }
        spin_unlock_irqrestore(&so->lock, rflags);
        syncobj_free_retired_list(&retired);
        drm_syncobj_put(so);
    }

    if (ret == 0 && copy_to_user((void *)(uintptr_t)args->points, points, (size_t)args->count_handles * sizeof(*points))) ret = -EFAULT;

    free(points);
    free(handles);
    return ret;
}

/* DRM_IOCTL_SYNCOBJ_TRANSFER */
int drm_syncobj_transfer_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_syncobj_transfer *args = data;
    if (!args || !file_priv || args->pad) return -EINVAL;
    int sup = syncobj_check_support(dev, args->src_point != 0 || args->dst_point != 0);
    if (sup < 0) return sup;

    struct dma_fence *fence = NULL;
    int               ret   = drm_syncobj_find_fence(file_priv, args->src_handle, args->src_point, args->flags, &fence);
    if (ret < 0) return ret;

    struct drm_syncobj *dst = drm_syncobj_find(file_priv, args->dst_handle);
    if (!dst) {
        dma_fence_put(fence);
        return -ENOENT;
    }

    ret = drm_syncobj_add_point(dst, fence, args->dst_point);
    dma_fence_put(fence);
    drm_syncobj_put(dst);
    return ret;
}

#endif // CONFIG_DRM
