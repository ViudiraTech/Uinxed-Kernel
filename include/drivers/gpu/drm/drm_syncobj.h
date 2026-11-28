/*
 *
 *      drm_syncobj.h
 *      DRM binary and timeline sync object header
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DRM_SYNCOBJ_H_
#define INCLUDE_DRM_SYNCOBJ_H_

#include <drivers/gpu/drm/drm_device.h>
#include <drivers/gpu/drm/drm_fence.h>
#include <libs/list/intrusive_list.h>
#include <libs/std/stdint.h>
#include <process/task.h>
#include <sync/spin_lock.h>

struct drm_syncobj_chain {
        ilist_node_t      node;
        uint64_t          point;
        struct dma_fence *fence;
};

struct drm_syncobj {
        uint32_t          refcount;
        spinlock_t        lock;
        wait_queue_t      waitq;
        struct dma_fence *fence;          // binary slot / point 0
        ilist_node_t      chain_list;     // ascending timeline points (> 0)
        uint64_t          signaled_point; // highest compacted signaled point
        uint64_t          last_submitted; // highest point ever attached
};

#if CONFIG_DRM

/* Initialize per-file syncobj handle tracking inside drm_file_alloc(). */
void drm_syncobj_open(struct drm_file *file_priv);

/* Release all syncobj handles owned by @file_priv during drm_file_free(). */
void drm_syncobj_release(struct drm_file *file_priv);

/* Look up a syncobj by handle and return an extra reference, or NULL. */
struct drm_syncobj *drm_syncobj_find(struct drm_file *file_priv, uint32_t handle);

/* Increment reference count on @syncobj. */
struct drm_syncobj *drm_syncobj_get(struct drm_syncobj *syncobj);

/* Decrement reference count on @syncobj and free at zero. */
void drm_syncobj_put(struct drm_syncobj *syncobj);

/*
 * Resolve a dma_fence representing @point on handle @handle (0 = binary).
 * Supports DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT when point is not yet attached.
 */
int drm_syncobj_find_fence(struct drm_file *file_priv, uint32_t handle, uint64_t point, uint64_t flags, struct dma_fence **fence);

/* Replace binary fence (point == 0) on @syncobj and wake submit waiters. */
void drm_syncobj_replace_fence(struct drm_syncobj *syncobj, struct dma_fence *fence);

/* Attach @fence at timeline @point (or binary if @point == 0). */
int drm_syncobj_add_point(struct drm_syncobj *syncobj, struct dma_fence *fence, uint64_t point);

/* Core DRM SYNCOBJ ioctl handlers. */
int drm_syncobj_create_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_destroy_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_reset_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_timeline_wait_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_query_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_transfer_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);
int drm_syncobj_timeline_signal_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv);

#else

static inline void drm_syncobj_open(struct drm_file *file_priv)
{
    (void)file_priv;
}

static inline void drm_syncobj_release(struct drm_file *file_priv)
{
    (void)file_priv;
}

#endif // CONFIG_DRM

#endif // INCLUDE_DRM_SYNCOBJ_H_
