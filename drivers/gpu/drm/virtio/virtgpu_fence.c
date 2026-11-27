/*
 *
 *      virtgpu_fence.c
 *      VirtIO-GPU DMA fence and per-context timeline management
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/virtio/virtgpu_drv.h>
#include <libs/std/stdlib.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

static const char *virtgpu_fence_driver_name(struct dma_fence *fence)
{
    (void)fence;
    return "virtio_gpu";
}

static const char *virtgpu_fence_timeline_name(struct dma_fence *fence)
{
    (void)fence;
    return "controlq";
}

static void virtgpu_fence_release(struct dma_fence *fence)
{
    struct virtio_gpu_fence *vf = container_of(fence, struct virtio_gpu_fence, f);
    free(vf);
}

static const struct dma_fence_ops virtgpu_fence_ops = {
    .get_driver_name   = virtgpu_fence_driver_name,
    .get_timeline_name = virtgpu_fence_timeline_name,
    .release           = virtgpu_fence_release,
};

/* Initialize a VirtIO-GPU fence timeline driver. */
void virtgpu_fence_drv_init(struct virtio_gpu_fence_drv *drv, uint64_t context)
{
    if (!drv) return;
    drv->lock.lock        = 0;
    drv->lock.rflags      = 0;
    drv->context          = context;
    drv->last_fence_id    = 0;
    drv->current_fence_id = 0;
    ilist_init(&drv->fences);
    drv->initialized = true;
}

/* Signal any remaining pending fences with -ENODEV during teardown. */
void virtgpu_fence_drv_fini(struct virtio_gpu_fence_drv *drv)
{
    if (!drv || !drv->initialized) return;

    ilist_node_t leftovers;
    ilist_init(&leftovers);

    uint64_t rflags = spin_lock_irqsave(&drv->lock);
    while (!ilist_is_empty(&drv->fences)) {
        ilist_node_t *pos = drv->fences.next;
        (void)ilist_remove(pos);
        (void)ilist_insert_before(&leftovers, pos);
    }
    spin_unlock_irqrestore(&drv->lock, rflags);

    while (!ilist_is_empty(&leftovers)) {
        ilist_node_t            *pos = leftovers.next;
        struct virtio_gpu_fence *vf  = container_of(pos, struct virtio_gpu_fence, node);
        (void)ilist_remove(pos);
        (void)dma_fence_signal_error(&vf->f, -ENODEV);
        dma_fence_put(&vf->f);
    }
    drv->initialized = false;
}

/* Obtain the device timeline or lazy per-ring timeline for @vfpriv. */
struct virtio_gpu_fence_drv *virtgpu_fpriv_get_fence_drv(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv, uint32_t ring_idx, bool use_ring_idx)
{
    if (!vgdev) return NULL;
    if (!use_ring_idx || !vfpriv || ring_idx >= VIRTGPU_MAX_CONTEXT_RINGS) return &vgdev->fence_drv;

    spin_lock(&vfpriv->context_lock);
    struct virtio_gpu_fence_drv *drv = vfpriv->ring_fences[ring_idx];
    spin_unlock(&vfpriv->context_lock);
    if (drv) return drv;

    struct virtio_gpu_fence_drv *new_drv = calloc(1, sizeof(*new_drv));
    if (!new_drv) return &vgdev->fence_drv;
    virtgpu_fence_drv_init(new_drv, dma_fence_context_alloc(1));

    spin_lock(&vfpriv->context_lock);
    if (vfpriv->ring_fences[ring_idx]) {
        drv = vfpriv->ring_fences[ring_idx];
        spin_unlock(&vfpriv->context_lock);
        virtgpu_fence_drv_fini(new_drv);
        free(new_drv);
        return drv;
    }
    vfpriv->ring_fences[ring_idx] = new_drv;
    spin_unlock(&vfpriv->context_lock);
    return new_drv;
}

/* Allocate an un-emitted VirtIO-GPU DMA fence on @drv with refcount = 1. */
struct virtio_gpu_fence *virtgpu_fence_alloc(struct virtio_gpu_fence_drv *drv, uint32_t ring_idx, bool use_ring_idx)
{
    if (!drv) return NULL;
    struct virtio_gpu_fence *vf = calloc(1, sizeof(*vf));
    if (!vf) return NULL;

    vf->drv          = drv;
    vf->fence_id     = 0;
    vf->ring_idx     = ring_idx;
    vf->use_ring_idx = use_ring_idx;
    ilist_init(&vf->node);
    dma_fence_init(&vf->f, &virtgpu_fence_ops, drv->context, 0);
    return vf;
}

/* Assign a monotonic fence sequence ID on @drv and stamp the virtio command header. */
void virtgpu_fence_emit(struct virtio_gpu_fence *fence, struct virtio_gpu_ctrl_hdr *hdr)
{
    if (!fence || !fence->drv || !hdr) return;
    struct virtio_gpu_fence_drv *drv = fence->drv;

    uint64_t rflags = spin_lock_irqsave(&drv->lock);
    uint64_t fid    = ++drv->last_fence_id;
    if (!fid) fid = ++drv->last_fence_id;
    fence->fence_id = fid;
    fence->f.seqno  = fid;
    (void)dma_fence_get(&fence->f);
    (void)ilist_insert_before(&drv->fences, &fence->node);
    spin_unlock_irqrestore(&drv->lock, rflags);

    hdr->flags |= VIRTIO_GPU_FLAG_FENCE;
    hdr->fence_id = fid;
    if (fence->use_ring_idx) {
        hdr->flags |= VIRTIO_GPU_FLAG_INFO_RING_IDX;
        hdr->ring_idx = (uint8_t)fence->ring_idx;
    }
}

/* Complete and signal a single completed VirtIO-GPU fence (safe from worker/process context). */
void virtgpu_fence_signal_one(struct virtio_gpu_fence *fence, int error)
{
    if (!fence) return;
    struct virtio_gpu_fence_drv *drv     = fence->drv;
    bool                         removed = false;

    if (drv) {
        uint64_t rflags = spin_lock_irqsave(&drv->lock);
        if (ilist_is_linked(&fence->node)) {
            (void)ilist_remove(&fence->node);
            removed = true;
        }
        if (fence->fence_id > drv->current_fence_id) drv->current_fence_id = fence->fence_id;
        spin_unlock_irqrestore(&drv->lock, rflags);
    }

    (void)dma_fence_signal_error(&fence->f, error);
    if (removed) dma_fence_put(&fence->f);
}

/* Record @fence as the latest fence referencing @obj (combining cross-context fences). */
void virtgpu_object_fence_update(struct virtio_gpu_object *obj, struct dma_fence *fence)
{
    if (!obj || !fence) return;

    uint64_t          rflags = spin_lock_irqsave(&obj->fence_lock);
    struct dma_fence *old    = obj->last_fence;
    if (!old || dma_fence_is_signaled(old) || (old->context == fence->context && old->seqno <= fence->seqno)) {
        obj->last_fence = dma_fence_get(fence);
        spin_unlock_irqrestore(&obj->fence_lock, rflags);
        dma_fence_put(old);
        return;
    }
    /* Unsignaled fence on a different context/ring: retain old alongside loop before dropping lock. */
    (void)dma_fence_get(old);
    spin_unlock_irqrestore(&obj->fence_lock, rflags);

    struct dma_fence *pair[2] = {old, fence};
    struct dma_fence *arr     = dma_fence_array_create(2, pair);
    dma_fence_put(old);
    if (!arr) return;

    rflags                 = spin_lock_irqsave(&obj->fence_lock);
    struct dma_fence *prev = obj->last_fence;
    obj->last_fence        = arr;
    spin_unlock_irqrestore(&obj->fence_lock, rflags);
    dma_fence_put(prev);
}

/* Return a retained reference to @obj's latest fence, or NULL if idle/signaled. */
struct dma_fence *virtgpu_object_fence_get(struct virtio_gpu_object *obj)
{
    if (!obj) return NULL;
    uint64_t          rflags = spin_lock_irqsave(&obj->fence_lock);
    struct dma_fence *f      = dma_fence_get(obj->last_fence);
    spin_unlock_irqrestore(&obj->fence_lock, rflags);
    return f;
}

#endif
