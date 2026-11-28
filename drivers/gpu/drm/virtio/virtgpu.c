/*
 *
 *      virtgpu.c
 *      VirtIO-GPU DRM driver (full 3D / render-node / KMS)
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <drivers/bus/virtpci.h>
#include <drivers/gpu/drm/drm_device.h>
#include <drivers/gpu/drm/drm_init.h>
#include <drivers/gpu/drm/drm_sync_file.h>
#include <drivers/gpu/drm/drm_syncobj.h>
#include <drivers/gpu/drm/virtio/virtgpu_drv.h>
#include <drivers/gpu/gpu_drivers.h>
#include <fs/sysfs/pci_sysfs.h>
#include <libs/std/stdlib.h>
#include <mem/frame.h>
#include <process/fcntl.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

/* Probed device singleton, kept driver-private so the DRM core stays generic. */
static struct virtio_gpu_device   *virtio_gpu_probed_device;
const struct drm_framebuffer_funcs virtgpu_fb_funcs;

/* VirtIO GPU ioctl map. */
static int virtgpu_ioctl_map(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl execbuffer. */
static int virtgpu_ioctl_execbuffer(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl getparam. */
static int virtgpu_ioctl_getparam(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl resource create. */
static int virtgpu_ioctl_resource_create(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl resource info. */
static int virtgpu_ioctl_resource_info(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl transfer from host. */
static int virtgpu_ioctl_transfer_from_host(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl transfer to host. */
static int virtgpu_ioctl_transfer_to_host(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl wait. */
static int virtgpu_ioctl_wait(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl get caps. */
static int virtgpu_ioctl_get_caps(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl resource create blob. */
static int virtgpu_ioctl_resource_create_blob(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU ioctl context init. */
static int virtgpu_ioctl_context_init(struct drm_device *dev, void *data, struct drm_file *file_priv);

/* VirtIO GPU dirty fb. */
static int virtgpu_dirty_fb(struct drm_framebuffer *fb, struct drm_file *file_priv, unsigned int flags, unsigned int color, struct drm_clip_rect *clips, unsigned int num_clips);

/* VirtIO GPU rects touch. */
static bool virtgpu_rects_touch(const struct virtio_gpu_rect *a, const struct virtio_gpu_rect *b)
{
    uint64_t ax2 = (uint64_t)a->x + a->width;
    uint64_t ay2 = (uint64_t)a->y + a->height;
    uint64_t bx2 = (uint64_t)b->x + b->width;
    uint64_t by2 = (uint64_t)b->y + b->height;
    return a->x <= bx2 && b->x <= ax2 && a->y <= by2 && b->y <= ay2;
}

/* VirtIO GPU rect union. */
static void virtgpu_rect_union(struct virtio_gpu_rect *dst, const struct virtio_gpu_rect *src)
{
    uint32_t x1 = MIN(dst->x, src->x);
    uint32_t y1 = MIN(dst->y, src->y);
    uint32_t x2 = MAX(dst->x + dst->width, src->x + src->width);
    uint32_t y2 = MAX(dst->y + dst->height, src->y + src->height);
    *dst        = (struct virtio_gpu_rect) {x1, y1, x2 - x1, y2 - y1};
}

/* DRM ioctl table */
static const struct drm_ioctl_desc virtgpu_ioctls[] = {
    {DRM_IOCTL_VIRTGPU_MAP,                  virtgpu_ioctl_map,                  DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_EXECBUFFER,           virtgpu_ioctl_execbuffer,           DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_GETPARAM,             virtgpu_ioctl_getparam,             DRM_RENDER_ALLOW           },
    {DRM_IOCTL_VIRTGPU_RESOURCE_CREATE,      virtgpu_ioctl_resource_create,      DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_RESOURCE_INFO,        virtgpu_ioctl_resource_info,        DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST,   virtgpu_ioctl_transfer_from_host,   DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST,     virtgpu_ioctl_transfer_to_host,     DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_WAIT,                 virtgpu_ioctl_wait,                 DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_GET_CAPS,             virtgpu_ioctl_get_caps,             DRM_RENDER_ALLOW           },
    {DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, virtgpu_ioctl_resource_create_blob, DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_VIRTGPU_CONTEXT_INIT,         virtgpu_ioctl_context_init,         DRM_AUTH | DRM_RENDER_ALLOW},
};

#    define VIRTGPU_NUM_IOCTLS (sizeof(virtgpu_ioctls) / sizeof(virtgpu_ioctls[0]))

/* Open a file: allocate per-file state and assign a context id. */
static int virtgpu_open(struct drm_device *dev, struct drm_file *file)
{
    struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct virtio_gpu_fpriv  *vfpriv;

    vfpriv = malloc(sizeof(*vfpriv));
    if (!vfpriv) return -ENOMEM;
    memset(vfpriv, 0, sizeof(*vfpriv));
    vfpriv->context_lock.lock = 0;

    spin_lock(&vgdev->context_idr_lock);
    vfpriv->ctx_id = vgdev->next_context_id++;
    if (!vfpriv->ctx_id) vfpriv->ctx_id = vgdev->next_context_id++;
    spin_unlock(&vgdev->context_idr_lock);

    file->driver_priv = vfpriv;
    return 0;
}

/* Lazily create the 3D context if it has not been created yet. */
static int virtgpu_ensure_context(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv)
{
    int  ret         = 0;
    bool need_create = false;

    if (!vfpriv || !vgdev->has_virgl) return -EINVAL;

    /*
     * Snapshot the flag, then run the host command outside the spinlock:
     * virtgpu_cmd_ctx_create() sleeps on the host response (the virtqueue
     * wait), and sleeping while holding a spinlock (IRQs masked) stalls the
     * CPU and deadlocks on the default single-CPU target.
     */
    spin_lock(&vfpriv->context_lock);
    need_create = !vfpriv->context_created;
    spin_unlock(&vfpriv->context_lock);

    if (need_create) {
        uint32_t nlen = vfpriv->explicit_debug_name ? (uint32_t)strlen(vfpriv->debug_name) : 0;
        ret           = virtgpu_cmd_ctx_create(vgdev, vfpriv->ctx_id, vfpriv->context_init, vfpriv->explicit_debug_name ? vfpriv->debug_name : NULL, nlen);

        /* Publish under the lock; a racing creator either won or hit an existing context, both success. */
        spin_lock(&vfpriv->context_lock);
        if (!ret && !vfpriv->context_created) vfpriv->context_created = true;
        if (ret && vfpriv->context_created) ret = 0;
        spin_unlock(&vfpriv->context_lock);
    }
    return ret;
}

/* Resource ID management */
uint32_t virtgpu_resource_id_alloc(struct virtio_gpu_device *vgdev)
{
    uint32_t id;

    spin_lock(&vgdev->resource_idr_lock);
    id = vgdev->next_resource_id++;
    if (id == VIRTGPU_RESOURCE_ID_INVALID) id = vgdev->next_resource_id++;
    spin_unlock(&vgdev->resource_idr_lock);
    return id;
}

/* Bind a resource to a context, tracking the attachment locally. */
int virtgpu_object_attach_context(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint32_t ctx_id)
{
    struct virtio_gpu_context_attachment *attachment;
    int                                   ret;

    if (!vgdev || !obj || !ctx_id || !obj->hw_res_handle) return -EINVAL;
    attachment = malloc(sizeof(*attachment));
    if (!attachment) return -ENOMEM;

    /* Check for an existing attachment under the lock, then run the host command outside it (it sleeps on the host response). */
    spin_lock(&obj->context_lock);
    for (struct virtio_gpu_context_attachment *cur = obj->context_attachments; cur; cur = cur->next) {
        if (cur->ctx_id == ctx_id) {
            spin_unlock(&obj->context_lock);
            free(attachment);
            return 0;
        }
    }
    spin_unlock(&obj->context_lock);

    ret = virtgpu_cmd_ctx_attach_resource(vgdev, ctx_id, obj->hw_res_handle);
    if (!ret) {
        spin_lock(&obj->context_lock);

        /* Re-check under the lock: a racing thread may have attached the same ctx_id. */
        for (struct virtio_gpu_context_attachment *cur = obj->context_attachments; cur; cur = cur->next) {
            if (cur->ctx_id == ctx_id) {
                spin_unlock(&obj->context_lock);
                free(attachment);
                return 0;
            }
        }
        attachment->ctx_id       = ctx_id;
        attachment->next         = obj->context_attachments;
        obj->context_attachments = attachment;
        spin_unlock(&obj->context_lock);
    } else {
        free(attachment);
    }
    return ret;
}

/* Unbind a resource from a context and drop the local attachment. */
int virtgpu_object_detach_context(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint32_t ctx_id)
{
    struct virtio_gpu_context_attachment **link;
    struct virtio_gpu_context_attachment  *attachment;
    int                                    ret;

    if (!vgdev || !obj || !ctx_id) return -EINVAL;
    spin_lock(&obj->context_lock);
    link = &obj->context_attachments;
    while (*link && (*link)->ctx_id != ctx_id) link = &(*link)->next;
    if (!*link) {
        spin_unlock(&obj->context_lock);
        return 0;
    }
    attachment = *link;
    spin_unlock(&obj->context_lock);

    /* Host command runs outside the spinlock (it sleeps on the response). */
    ret = obj->hw_res_handle ? virtgpu_cmd_ctx_detach_resource(vgdev, ctx_id, obj->hw_res_handle) : 0;
    spin_lock(&obj->context_lock);

    /*
     * Re-scan: a concurrent detach of the same ctx_id may have removed this
     * attachment while the host command ran.  Only unlink+free if the node
     * found in the first scan is still the one at this position; otherwise
     * the other detach owns the free, and releasing the stale pointer here
     * would double-free it.  The attachment list is short (typically 1-2
     * contexts per object), so the O(n) re-scan is cheap.
     */
    link = &obj->context_attachments;
    while (*link && (*link)->ctx_id != ctx_id) link = &(*link)->next;
    if (*link && !ret && *link == attachment) {
        *link = (*link)->next;
    } else if (*link != attachment) {
        attachment = NULL; // another thread detached and freed it
    }
    spin_unlock(&obj->context_lock);

    if (attachment && !ret) free(attachment);
    return ret;
}

/* Release contexts and attachments owned by this file. */
static void virtgpu_postclose(struct drm_device *dev, struct drm_file *file)
{
    struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)dev->dev_private;

    /* Release any contexts owned by this file */
    if (file->driver_priv) {
        struct virtio_gpu_fpriv *vfpriv = (struct virtio_gpu_fpriv *)file->driver_priv;
        ilist_node_t            *node;
        for (node = file->object_list.next; node && node != &file->object_list; node = node->next) {
            struct drm_gem_handle_entry *entry = container_of(node, struct drm_gem_handle_entry, head);
            struct drm_gem_object       *gem   = entry->obj;
            struct virtio_gpu_object    *obj   = to_virtio_gpu_object(gem);
            virtgpu_object_detach_context(vgdev, obj, vfpriv->ctx_id);
        }
        if (vgdev->has_virgl && vfpriv->context_created) virtgpu_cmd_ctx_destroy(vgdev, vfpriv->ctx_id);
        for (uint32_t i = 0; i < VIRTGPU_MAX_CONTEXT_RINGS; i++) {
            if (vfpriv->ring_fences[i]) {
                virtgpu_fence_drv_fini(vfpriv->ring_fences[i]);
                free(vfpriv->ring_fences[i]);
                vfpriv->ring_fences[i] = NULL;
            }
        }
        free(vfpriv);
        file->driver_priv = NULL;
    }
}

/* Keep the console scanout alive after the last client closes. */
static void virtgpu_lastclose(struct drm_device *dev)
{
    struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)dev->dev_private;

    if (!vgdev) return;
    if (vgdev->kms_crtc && vgdev->kms_crtc->cursor_obj) {
        /* The host composites the cursor over the scanout; it leaves with the client that set it. */
        int ret = virtgpu_cmd_update_cursor(vgdev, (uint32_t)vgdev->kms_crtc->index, NULL, 0, 0, 0, 0);
        if (ret) plogk("virtgpu: failed to clear the client cursor: %d\n", ret);
    }

    /* Take the scanout back before the core removes the client's framebuffers. */
    if (vgdev->console_fb && vgdev->current_fb != vgdev->console_fb) (void)virtgpu_page_flip(vgdev, vgdev->console_fb, NULL);
}

/* Tear down the device and release all driver resources. */
static void virtgpu_release(struct drm_device *dev)
{
    struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)dev->dev_private;

    /* drm_dev_put() already removed the device from the core list. */
    if (vgdev) {
        for (uint32_t i = 0; i < vgdev->num_capsets; i++) free(vgdev->capsets[i].data);
        virtgpu_kms_fini(vgdev);
        drm_vblank_cleanup(dev);

        /*
         * drm_mode_config_cleanup() frees the crtc/plane/connector states
         * and unlinks every KMS object from the mode_config lists; only the
         * outer driver-allocated structs are released below.
         */
        drm_mode_config_cleanup(dev);
        if (vgdev->kms_connector) free(vgdev->kms_connector);
        if (vgdev->kms_encoder) free(vgdev->kms_encoder);
        if (vgdev->kms_crtc) free(vgdev->kms_crtc);
        if (vgdev->kms_primary) free(vgdev->kms_primary);
        virtgpu_vq_fini(vgdev);
        virtgpu_vram_fini(vgdev);

        if (virtio_gpu_probed_device == vgdev) virtio_gpu_probed_device = NULL;
        vp_release_device(vgdev->vp_dev);
        free(vgdev->vp_dev);
        free(vgdev);
        dev->dev_private = NULL;
    }
}

/* DRM driver descriptor */
static struct drm_driver virtgpu_drm_driver = {
    .name            = "virtio_gpu",
    .desc            = "virtio GPU",
    .date            = "0",
    .major           = 0,
    .minor           = 1,
    .patchlevel      = 0,
    .driver_features = DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_GEM | DRIVER_PRIME | DRIVER_RENDER | DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,

    .open      = virtgpu_open,
    .postclose = virtgpu_postclose,
    .lastclose = virtgpu_lastclose,
    .release   = virtgpu_release,

    .ioctls     = virtgpu_ioctls,
    .num_ioctls = VIRTGPU_NUM_IOCTLS,

    .gem_free_object  = virtgpu_gem_free_object,
    .gem_mmap         = virtgpu_gem_mmap,
    .gem_prime_import = virtgpu_gem_prime_import,

    .fb_funcs = &virtgpu_fb_funcs,

    .dumb_create     = virtgpu_gem_dumb_create,
    .dumb_map_offset = virtgpu_gem_dumb_map_offset,
    .dumb_destroy    = drm_gem_dumb_destroy,
};

/* True when @fb is the committed primary framebuffer of an active CRTC. */
static bool virtgpu_fb_is_scanout(struct virtio_gpu_device *vgdev, struct drm_framebuffer *fb)
{
    struct drm_device *dev = vgdev->drm_dev;
    ilist_node_t      *node;

    if (!dev) return false;
    for (node = dev->mode_config.crtc_list.next; node != &dev->mode_config.crtc_list; node = node->next) {
        struct drm_crtc *crtc = container_of(node, struct drm_crtc, head);
        if (crtc->primary && crtc->primary->state && crtc->primary->state->fb == fb && crtc->state && crtc->state->active) return true;
    }
    return false;
}

/* KMS framebuffer damage */
static int virtgpu_dirty_fb(struct drm_framebuffer *fb, struct drm_file *file_priv, unsigned int flags, unsigned int color, struct drm_clip_rect *clips, unsigned int num_clips)
{
    struct virtio_gpu_device *vgdev;
    struct virtio_gpu_object *obj;
    int                       ret;
    struct virtio_gpu_rect    rects[VIRTGPU_DIRTY_MAX_RECTS];
    uint64_t                  offsets[VIRTGPU_DIRTY_MAX_RECTS];
    struct virtio_gpu_rect    flush_rect = {0};
    uint32_t                  rect_count = 0;
    uint32_t                  first      = 0;
    bool                      collapsed  = false;

    (void)file_priv;
    (void)color;
    if (!fb || !fb->obj[0] || !fb->obj[0]->dev) return -EINVAL;
    vgdev = (struct virtio_gpu_device *)fb->obj[0]->dev->dev_private;
    if (!vgdev) return -EINVAL;
    obj = to_virtio_gpu_object(fb->obj[0]);

    /*
     * Off-screen buffers will be uploaded in full when they are flipped
     * onto the scanout, so avoid wasting host bandwidth here.
     */
    if (obj != vgdev->current_scanout_obj && !virtgpu_fb_is_scanout(vgdev, fb)) return 0;
    if (obj->created_3d || obj->created_blob) {
        if (!virtgpu_drm_format_to_virtio(fb->format)) return -EINVAL;
    } else if (!virtgpu_2d_formats_compatible(obj->format, fb->format)) {
        return -EINVAL;
    }
    if (!num_clips) {
        rects[0]   = (struct virtio_gpu_rect) {0, 0, fb->width, fb->height};
        flush_rect = rects[0];
        rect_count = 1;
    } else {
        if (flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) first = 1;
        for (uint32_t i = first; i < num_clips; i += (flags & DRM_MODE_FB_DIRTY_ANNOTATE_COPY) ? 2 : 1) {
            struct drm_clip_rect *clip = &clips[i];
            if (clip->x2 > fb->width || clip->y2 > fb->height || clip->x1 > clip->x2 || clip->y1 > clip->y2) return -EINVAL;
            if (clip->x1 == clip->x2 || clip->y1 == clip->y2) continue;

            struct virtio_gpu_rect damage = {clip->x1, clip->y1, clip->x2 - clip->x1, clip->y2 - clip->y1};
            if (!flush_rect.width) {
                flush_rect = damage;
            } else {
                virtgpu_rect_union(&flush_rect, &damage);
            }

            if (collapsed) continue;
            bool merged = false;
            for (uint32_t j = 0; j < rect_count; j++) {
                if (!virtgpu_rects_touch(&rects[j], &damage)) continue;
                virtgpu_rect_union(&rects[j], &damage);
                merged = true;
                break;
            }
            if (!merged) {
                if (rect_count < VIRTGPU_DIRTY_MAX_RECTS) {
                    rects[rect_count++] = damage;
                } else {
                    collapsed = true;
                }
            }
        }
        if (!flush_rect.width || !flush_rect.height) return 0;
        if (collapsed) {
            rects[0]   = flush_rect;
            rect_count = 1;
        }
    }

    /* A committed primary may have lost the scanout to the console; valid damage takes it back. */
    if (obj != vgdev->current_scanout_obj) {
        ret = virtgpu_page_flip(vgdev, fb, NULL);
        if (ret) return ret;
    }

    /*
     * 3D resources are rendered host-side and blob scanouts share backing
     * directly with the host: never overwrite them via TRANSFER_TO_HOST_2D.
     */
    if (obj->created_3d || (obj->created_blob && !obj->dumb)) return virtgpu_cmd_resource_flush(vgdev, obj, &flush_rect);

    for (uint32_t i = 0; i < rect_count; i++) offsets[i] = fb->offsets[0] + (uint64_t)rects[i].y * obj->stride + (uint64_t)rects[i].x * sizeof(uint32_t);
    return virtgpu_cmd_update_2d_rects(vgdev, obj, rects, offsets, rect_count, &flush_rect);
}

const struct drm_framebuffer_funcs virtgpu_fb_funcs = {
    .dirty = virtgpu_dirty_fb,
};

/* Ioctl: MAP */
static int virtgpu_ioctl_map(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_virtgpu_map   *args = (struct drm_virtgpu_map *)data;
    struct drm_gem_object    *obj;
    struct virtio_gpu_object *vobj;

    (void)dev;
    obj = drm_gem_object_lookup(file_priv, args->handle);
    if (!obj) return -ENOENT;

    vobj = to_virtio_gpu_object(obj);
    if (!vobj->backing_page_count && !vobj->backing_phys && !(vobj->is_vram_blob && (vobj->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE))) {
        drm_gem_object_put(obj);
        return -EINVAL;
    }

    if (!obj->mmap_offset) {
        drm_gem_object_put(obj);
        return -EINVAL;
    }
    args->offset = obj->mmap_offset;
    drm_gem_object_put(obj);
    return 0;
}

/* Wait on incoming fence_fd + syncobjs and reset any SYNCOBJ_RESET entries. */
static int virtgpu_execbuf_wait_deps(struct drm_file *file_priv, const struct drm_virtgpu_execbuffer *args)
{
    int ret = 0;

    if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_IN) {
        struct dma_fence *in_f = sync_file_get_fence(args->fence_fd);
        if (!in_f) return -EINVAL;
        ret = dma_fence_wait(in_f, true, -1);
        dma_fence_put(in_f);
        if (ret < 0) return ret;
    }

    if (!args->num_in_syncobjs) return 0;
    if (args->num_in_syncobjs > 1024U || !args->in_syncobjs) return -EINVAL;

    uint32_t stride = args->syncobj_stride ? args->syncobj_stride : (uint32_t)sizeof(struct drm_virtgpu_execbuffer_syncobj);
    if (stride < 8U || stride > 64U) return -EINVAL;

    for (uint32_t i = 0; i < args->num_in_syncobjs; i++) {
        struct drm_virtgpu_execbuffer_syncobj ent = {0};
        size_t                                cpy = MIN((size_t)stride, sizeof(ent));
        if (copy_from_user(&ent, (const void *)(uintptr_t)(args->in_syncobjs + ((uint64_t)i * stride)), cpy)) return -EFAULT;
        if (ent.flags & ~VIRTGPU_EXECBUF_SYNCOBJ_RESET) return -EINVAL;

        struct dma_fence *f = NULL;
        ret                 = drm_syncobj_find_fence(file_priv, ent.handle, ent.point, 0, &f);
        if (ret < 0) return ret;

        ret = dma_fence_wait(f, true, -1);
        dma_fence_put(f);
        if (ret < 0) return ret;

        if ((ent.flags & VIRTGPU_EXECBUF_SYNCOBJ_RESET) && ent.point == 0) {
            struct drm_syncobj *so = drm_syncobj_find(file_priv, ent.handle);
            if (so) {
                drm_syncobj_replace_fence(so, NULL);
                drm_syncobj_put(so);
            }
        }
    }
    return 0;
}

/* Ioctl: EXECBUFFER (async 3D command submission with fence-fd & syncobj sync) */
static int virtgpu_ioctl_execbuffer(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device      *vgdev  = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_execbuffer *args   = (struct drm_virtgpu_execbuffer *)data;
    struct virtio_gpu_fpriv       *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;

    if (!vgdev->has_virgl) return -EOPNOTSUPP;
    if (!vfpriv) return -EINVAL;
    if (!args->size || args->size > (4U * 1024U * 1024U) || (args->size & 3U) || !args->command) return -EINVAL;
    if (args->flags & ~VIRTGPU_EXECBUF_FLAGS) return -EINVAL;

    bool use_ring = (args->flags & VIRTGPU_EXECBUF_RING_IDX) != 0;
    if (use_ring) {
        if (!vgdev->has_context_init || !vfpriv->num_rings || args->ring_idx >= vfpriv->num_rings) return -EINVAL;
    } else if (args->ring_idx) {
        return -EINVAL;
    }
    /* @bo_handles is only meaningful when @num_bo_handles is non-zero; Mesa leaves it stale otherwise. */
    if (args->num_bo_handles > 4096U || (args->num_bo_handles && !args->bo_handles)) return -EINVAL;
    if (args->num_out_syncobjs > 1024U || (args->num_out_syncobjs && !args->out_syncobjs)) return -EINVAL;

    int ret = virtgpu_ensure_context(vgdev, vfpriv);
    if (ret < 0) return ret;

    uint32_t                stack_handles[16];
    struct drm_gem_object  *stack_bos[16];
    struct drm_syncobj     *stack_out_sos[8];
    uint64_t                stack_out_pts[8];
    uint32_t               *handles = NULL;
    struct drm_gem_object **bos     = NULL;
    struct drm_syncobj    **out_sos = NULL;
    uint64_t               *out_pts = NULL;
    uint32_t                n_out   = args->num_out_syncobjs;

    if (n_out) {
        uint32_t stride = args->syncobj_stride ? args->syncobj_stride : (uint32_t)sizeof(struct drm_virtgpu_execbuffer_syncobj);
        if (stride < 8U || stride > 64U) return -EINVAL;
        out_sos = (n_out <= 8U) ? stack_out_sos : calloc(n_out, sizeof(*out_sos));
        out_pts = (n_out <= 8U) ? stack_out_pts : calloc(n_out, sizeof(*out_pts));
        if (!out_sos || !out_pts) {
            ret = -ENOMEM;
            goto out;
        }
        memset(out_sos, 0, (size_t)n_out * sizeof(*out_sos));
        for (uint32_t i = 0; i < n_out; i++) {
            struct drm_virtgpu_execbuffer_syncobj ent = {0};
            size_t                                cpy = MIN((size_t)stride, sizeof(ent));
            if (copy_from_user(&ent, (const void *)(uintptr_t)(args->out_syncobjs + ((uint64_t)i * stride)), cpy)) {
                ret = -EFAULT;
                goto out;
            }
            if (ent.flags) {
                ret = -EINVAL;
                goto out;
            }
            out_sos[i] = drm_syncobj_find(file_priv, ent.handle);
            if (!out_sos[i]) {
                ret = -ENOENT;
                goto out;
            }
            out_pts[i] = ent.point;
        }
    }

    ret = virtgpu_execbuf_wait_deps(file_priv, args);
    if (ret < 0) goto out;

    if (args->num_bo_handles) {
        uint32_t nb = args->num_bo_handles;
        handles     = (nb <= 16U) ? stack_handles : calloc(nb, sizeof(*handles));
        bos         = (nb <= 16U) ? stack_bos : calloc(nb, sizeof(*bos));
        if (!handles || !bos) {
            ret = -ENOMEM;
            goto out;
        }
        memset(bos, 0, (size_t)nb * sizeof(*bos));
        if (copy_from_user(handles, (const void *)(uintptr_t)args->bo_handles, (size_t)nb * sizeof(*handles))) {
            ret = -EFAULT;
            goto out;
        }
        for (uint32_t i = 0; i < nb; i++) {
            bos[i] = drm_gem_object_lookup(file_priv, handles[i]);
            if (!bos[i]) {
                ret = -ENOENT;
                goto out;
            }
            ret = virtgpu_object_attach_context(vgdev, to_virtio_gpu_object(bos[i]), vfpriv->ctx_id);
            if (ret < 0) goto out;
        }
    }

    struct virtio_gpu_fence_drv *fdrv  = virtgpu_fpriv_get_fence_drv(vgdev, vfpriv, args->ring_idx, use_ring);
    struct virtio_gpu_fence     *fence = virtgpu_fence_alloc(fdrv, args->ring_idx, use_ring);
    if (!fence) {
        ret = -ENOMEM;
        goto out;
    }

    ret = virtgpu_cmd_submit_3d_user(vgdev, vfpriv->ctx_id, args->ring_idx, use_ring, args->command, args->size, fence, bos, args->num_bo_handles);
    if (ret == 0) {
        int out_fd = -1;
        if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) {
            out_fd = sync_file_install_fd(&fence->f, O_RDWR | O_CLOEXEC);
            if (out_fd < 0) ret = out_fd;
        }
        if (ret == 0) {
            for (uint32_t i = 0; i < n_out; i++) (void)drm_syncobj_add_point(out_sos[i], &fence->f, out_pts[i]);
            if (args->flags & VIRTGPU_EXECBUF_FENCE_FD_OUT) args->fence_fd = out_fd;
        }
    }
    dma_fence_put(&fence->f);

out:
    if (bos) {
        for (uint32_t i = 0; i < args->num_bo_handles; i++)
            if (bos[i]) drm_gem_object_put(bos[i]);
        if (bos != stack_bos) free(bos);
    }
    if (handles && handles != stack_handles) free(handles);
    if (out_sos) {
        for (uint32_t i = 0; i < n_out; i++)
            if (out_sos[i]) drm_syncobj_put(out_sos[i]);
        if (out_sos != stack_out_sos) free(out_sos);
    }
    if (out_pts && out_pts != stack_out_pts) free(out_pts);
    return ret;
}

/* Ioctl: GETPARAM */
static int virtgpu_ioctl_getparam(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device    *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_getparam *args  = (struct drm_virtgpu_getparam *)data;

    int value;

    (void)file_priv;
    if (!args->value) return -EFAULT;

    switch (args->param) {
        case DRM_VIRTGPU_PARAM_3D_FEATURES :
            value = vgdev->has_virgl ? 1 : 0;
            break;
        case DRM_VIRTGPU_PARAM_CAPSET_QUERY_FIX :
            value = 1;
            break;
        case DRM_VIRTGPU_PARAM_RESOURCE_BLOB :
            value = vgdev->has_resource_blob ? 1 : 0;
            break;
        case DRM_VIRTGPU_PARAM_HOST_VISIBLE :
            value = vgdev->has_host_visible ? 1 : 0;
            break;
        case DRM_VIRTGPU_PARAM_CROSS_DEVICE :
            value = 0;
            break;
        case DRM_VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME :
        case DRM_VIRTGPU_PARAM_CONTEXT_INIT :
            value = (vgdev->has_context_init && vgdev->has_virgl) ? 1 : 0;
            break;
        case DRM_VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs :
            value = (int)vgdev->capset_id_mask;
            break;
        case DRM_VIRTGPU_PARAM_BLOB_ALIGNMENT :
            value = vgdev->has_resource_blob ? (int)PAGE_4K_SIZE : 0;
            break;
        default :
            return -EINVAL;
    }
    return copy_to_user((void *)(uintptr_t)args->value, &value, sizeof(value)) ? -EFAULT : 0;
}

/* Ioctl: RESOURCE_CREATE (3D resource) */
static int virtgpu_ioctl_resource_create(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device           *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_resource_create *args  = (struct drm_virtgpu_resource_create *)data;
    struct virtio_gpu_object           *obj;
    struct virtio_gpu_fpriv            *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;
    size_t                              size;
    int                                 ret;
    uint32_t                            handle;

    if (!args->width || !args->height || !args->depth || args->bo_handle || !vfpriv) return -EINVAL;
    size = args->size ? args->size : 4096;
    if (size > UINT32_MAX) return -EINVAL;
    if (vgdev->has_virgl) {
        ret = virtgpu_ensure_context(vgdev, vfpriv);
        if (ret) return ret;
    } else {
        if (args->target != 2 || args->depth > 1 || args->array_size > 1 || args->last_level > 1 || args->nr_samples > 1) return -EINVAL;
        if (args->format != VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM && args->format != VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM) return -EINVAL;
        if ((uint64_t)args->width * 4 * args->height > size) return -EINVAL;
    }

    obj = virtgpu_gem_alloc_object(dev, size);
    if (!obj) return -ENOMEM;

    obj->hw_res_handle = virtgpu_resource_id_alloc(vgdev);
    if (vgdev->has_virgl) {
        obj->format = args->format;
    } else if (args->format == VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM) {
        obj->format = DRM_FORMAT_ARGB8888;
    } else {
        obj->format = DRM_FORMAT_XRGB8888;
    }
    obj->width      = args->width;
    obj->height     = args->height;
    obj->stride     = vgdev->has_virgl ? 0 : (args->width * 4);
    obj->depth      = args->depth;
    obj->array_size = args->array_size ? args->array_size : 1;
    obj->dumb       = false;
    obj->ctx_id     = vgdev->has_virgl ? vfpriv->ctx_id : 0;
    obj->created_3d = vgdev->has_virgl;

    ret = vgdev->has_virgl ? virtgpu_cmd_create_resource_3d(vgdev, obj, args) : virtgpu_cmd_create_resource_2d(vgdev, obj);
    if (ret) {
        obj->hw_res_handle = 0;
        drm_gem_object_put(&obj->base);
        return ret;
    }

    ret = virtgpu_cmd_attach_backing(vgdev, obj);
    if (ret) {
        drm_gem_object_put(&obj->base);
        return ret;
    }
    obj->backing_attached = true;

    ret = drm_gem_handle_create(file_priv, &obj->base, &handle);
    if (ret) {
        drm_gem_object_put(&obj->base);
        return ret;
    }

    args->bo_handle  = handle;
    args->res_handle = obj->hw_res_handle;
    args->size       = (uint32_t)size;
    drm_gem_object_put(&obj->base);
    return 0;
}

/* Ioctl: RESOURCE_INFO */
static int virtgpu_ioctl_resource_info(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_virtgpu_resource_info *args = (struct drm_virtgpu_resource_info *)data;
    struct drm_gem_object            *obj;

    (void)dev;
    obj = drm_gem_object_lookup(file_priv, args->bo_handle);
    if (!obj) return -ENOENT;

    args->size       = obj->size;
    args->res_handle = ((struct virtio_gpu_object *)obj)->hw_res_handle;
    args->blob_mem   = ((struct virtio_gpu_object *)obj)->blob_mem;

    drm_gem_object_put(obj);
    return 0;
}

/* Validate a 3D transfer box against resource dimensions (including texture arrays). */
static bool virtgpu_validate_transfer_3d_box(const struct virtio_gpu_object *obj, const struct drm_virtgpu_3d_transfer *xf)
{
    if (!xf->box.w || !xf->box.h || !xf->box.d || xf->level > 31) return false;
    if (obj->created_blob) return true;

    uint32_t mip_w = (obj->width >> xf->level) ? (obj->width >> xf->level) : 1U;
    uint32_t mip_h = (obj->height >> xf->level) ? (obj->height >> xf->level) : 1U;
    uint32_t mip_d = (obj->depth >> xf->level) ? (obj->depth >> xf->level) : 1U;
    uint32_t max_z = MAX(mip_d, obj->array_size ? obj->array_size : 1U);

    if (xf->box.x >= mip_w || xf->box.y >= mip_h || xf->box.z >= max_z) return false;
    if (xf->box.w > mip_w - xf->box.x || xf->box.h > mip_h - xf->box.y || xf->box.d > max_z - xf->box.z) return false;
    return true;
}

/* Ioctl: TRANSFER_FROM_HOST / TRANSFER_TO_HOST */
static int virtgpu_ioctl_transfer_from_host(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device       *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_3d_transfer *args  = (struct drm_virtgpu_3d_transfer *)data;
    struct drm_gem_object          *gem_obj;
    struct virtio_gpu_object       *obj;
    struct virtio_gpu_fpriv        *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;
    int                             ret;

    if (!vfpriv) return -EINVAL;
    if (!vgdev->has_virgl) return -EOPNOTSUPP;
    ret = virtgpu_ensure_context(vgdev, vfpriv);
    if (ret) return ret;

    gem_obj = drm_gem_object_lookup(file_priv, args->bo_handle);
    if (!gem_obj) return -ENOENT;

    obj = to_virtio_gpu_object(gem_obj);
    if (!obj->created_3d && !(obj->created_blob && obj->blob_mem != VIRTIO_GPU_BLOB_MEM_GUEST)) {
        drm_gem_object_put(gem_obj);
        return -EINVAL;
    }
    if (!virtgpu_validate_transfer_3d_box(obj, args)) {
        drm_gem_object_put(gem_obj);
        return -EINVAL;
    }
    ret = virtgpu_object_attach_context(vgdev, obj, vfpriv->ctx_id);
    if (!ret) {
        struct virtio_gpu_fence *fence = virtgpu_fence_alloc(&vgdev->fence_drv, 0, false);
        if (!fence) {
            ret = -ENOMEM;
        } else {
            ret = virtgpu_cmd_transfer_3d(vgdev, obj, vfpriv->ctx_id, args, false, fence);
            dma_fence_put(&fence->f);
        }
    }

    drm_gem_object_put(gem_obj);
    return ret;
}

/* DRM_VIRTGPU_TRANSFER_TO_HOST ioctl handler. */
static int virtgpu_ioctl_transfer_to_host(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device       *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_3d_transfer *args  = (struct drm_virtgpu_3d_transfer *)data;
    struct drm_gem_object          *gem_obj;
    struct virtio_gpu_object       *obj;
    struct virtio_gpu_fpriv        *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;
    int                             ret;

    gem_obj = drm_gem_object_lookup(file_priv, args->bo_handle);
    if (!gem_obj) return -ENOENT;

    obj = to_virtio_gpu_object(gem_obj);

    if (obj->created_3d || (obj->created_blob && obj->blob_mem != VIRTIO_GPU_BLOB_MEM_GUEST)) {
        if (!vgdev->has_virgl || !vfpriv) {
            drm_gem_object_put(gem_obj);
            return -EINVAL;
        }
        if (!virtgpu_validate_transfer_3d_box(obj, args)) {
            drm_gem_object_put(gem_obj);
            return -EINVAL;
        }
        ret = virtgpu_ensure_context(vgdev, vfpriv);
        if (!ret) ret = virtgpu_object_attach_context(vgdev, obj, vfpriv->ctx_id);
        if (!ret) {
            struct virtio_gpu_fence *fence = virtgpu_fence_alloc(&vgdev->fence_drv, 0, false);
            if (!fence) {
                ret = -ENOMEM;
            } else {
                ret = virtgpu_cmd_transfer_3d(vgdev, obj, vfpriv->ctx_id, args, true, fence);
                dma_fence_put(&fence->f);
            }
        }
    } else if (obj->created_blob) {
        ret = -EINVAL;
    } else {
        ret = virtgpu_cmd_transfer_to_host_2d_rect(vgdev, obj, args);
    }

    drm_gem_object_put(gem_obj);
    return ret;
}

/* Ioctl: WAIT (wait on latest fence attached to GEM handle, or NOWAIT -EBUSY) */
static int virtgpu_ioctl_wait(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_virtgpu_3d_wait *args = (struct drm_virtgpu_3d_wait *)data;
    struct drm_gem_object      *gem_obj;

    (void)dev;

    if (args->flags & ~VIRTGPU_WAIT_NOWAIT) return -EINVAL;
    gem_obj = drm_gem_object_lookup(file_priv, args->handle);
    if (!gem_obj) return -ENOENT;

    struct virtio_gpu_object *obj   = to_virtio_gpu_object(gem_obj);
    struct dma_fence         *fence = virtgpu_object_fence_get(obj);
    drm_gem_object_put(gem_obj);

    if (!fence) return 0;

    int ret = 0;
    if (!dma_fence_is_signaled(fence)) {
        if (args->flags & VIRTGPU_WAIT_NOWAIT)
            ret = -EBUSY;
        else
            ret = dma_fence_wait(fence, true, -1);
    }
    dma_fence_put(fence);
    return ret;
}

/* Ioctl: GET_CAPS */
static int virtgpu_ioctl_get_caps(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device       *vgdev     = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_get_caps    *args      = (struct drm_virtgpu_get_caps *)data;
    void                           *caps_data = NULL;
    void                           *user_copy = NULL;
    uint32_t                        max_size  = 0, copy_size;
    struct virtio_gpu_capset_cache *cache     = NULL;
    bool                            found     = false;
    int                             ret;

    (void)file_priv;

    if (!vgdev->num_capsets) return -EOPNOTSUPP;
    if (!args->addr || !args->size || args->pad) return -EINVAL;

    for (uint32_t i = 0; i < vgdev->num_capsets; i++) {
        if (vgdev->capsets[i].id == args->cap_set_id && args->cap_set_ver <= vgdev->capsets[i].max_version) {
            cache    = &vgdev->capsets[i];
            max_size = cache->max_size;
            found    = true;
            break;
        }
    }
    if (!found || !max_size) return -EINVAL;
    copy_size = args->size < max_size ? args->size : max_size;

    /* Fast path: cached capability data. */
    spin_lock(&vgdev->capset_lock);
    if (cache->data && cache->cached_version == args->cap_set_ver) {
        caps_data = cache->data;
    } else {
        spin_unlock(&vgdev->capset_lock);

        caps_data = malloc(max_size);
        if (!caps_data) return -ENOMEM;

        /* The host command sleeps on the response; it must not run under a spinlock (IRQs masked) or the single-CPU target deadlocks. */
        ret = virtgpu_cmd_get_capset(vgdev, args->cap_set_id, args->cap_set_ver, caps_data, max_size);
        if (ret) {
            free(caps_data);
            return ret;
        }

        /* Publish the cache under the lock; a racing ioctl may have already cached the same (or a newer) version, in which case it wins. */
        spin_lock(&vgdev->capset_lock);
        if (!cache->data || cache->cached_version != args->cap_set_ver) {
            free(cache->data);
            cache->data           = caps_data;
            cache->cached_version = args->cap_set_ver;
        } else {
            free(caps_data);
            caps_data = cache->data;
        }
    }

    user_copy = malloc(copy_size);
    if (!user_copy) {
        spin_unlock(&vgdev->capset_lock);
        return -ENOMEM;
    }

    /* Copy out under the lock so the cached buffer cannot be freed or replaced concurrently. */
    memcpy(user_copy, caps_data, copy_size);
    spin_unlock(&vgdev->capset_lock);
    ret = copy_to_user((void *)(uintptr_t)args->addr, user_copy, copy_size) ? -EFAULT : 0;
    free(user_copy);
    return ret;
}

/* Ioctl: RESOURCE_CREATE_BLOB */
static int virtgpu_ioctl_resource_create_blob(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device                *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_resource_create_blob *args  = (struct drm_virtgpu_resource_create_blob *)data;
    struct virtio_gpu_object                *obj;
    struct virtio_gpu_fpriv                 *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;
    bool                                     guest_blob, host3d_blob;
    void                                    *cmd_buf = NULL;
    int                                      ret;
    uint32_t                                 handle;

    if (!vgdev->has_resource_blob) return -EINVAL;
    if (!args->size || args->size > UINT32_MAX || args->pad || args->pad2 || args->bo_handle || !vfpriv) return -EINVAL;
    if (args->blob_flags & ~(VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE | VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE | VIRTIO_GPU_BLOB_FLAG_USE_CROSS_DEVICE)) return -EINVAL;
    if (args->blob_hints & ~DRM_VIRTGPU_BLOB_FLAG_HINT_DEFER_MAPPING) return -EINVAL;
    if (args->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_CROSS_DEVICE) return -EINVAL;

    guest_blob  = args->blob_mem == VIRTIO_GPU_BLOB_MEM_GUEST || args->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST;
    host3d_blob = args->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D || args->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST;
    if (!guest_blob && !host3d_blob) return -EINVAL;
    if (host3d_blob) {
        if (!vgdev->has_virgl || (args->cmd_size & 3) || args->cmd_size > 65536 || (args->cmd_size && !args->cmd)) return -EINVAL;
        ret = virtgpu_ensure_context(vgdev, vfpriv);
        if (ret) return ret;
        if (args->cmd_size) {
            cmd_buf = malloc(args->cmd_size);
            if (!cmd_buf) return -ENOMEM;
            if (copy_from_user(cmd_buf, (const void *)(uintptr_t)args->cmd, args->cmd_size)) {
                free(cmd_buf);
                return -EFAULT;
            }
            ret = virtgpu_cmd_submit_3d(vgdev, vfpriv->ctx_id, 0, false, cmd_buf, args->cmd_size, NULL);
            free(cmd_buf);
            if (ret) return ret;
        }
    } else if (args->blob_id || args->cmd_size || args->cmd)
        return -EINVAL;

    /*
     * Only a HOST3D blob with USE_MAPPABLE lives in the host-visible shared
     * memory BAR; HOST3D_GUEST keeps its guest backing.
     */
    bool vram_blob = args->blob_mem == VIRTIO_GPU_BLOB_MEM_HOST3D && (args->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE);
    if (vram_blob && !vgdev->has_host_visible) return -EINVAL;

    obj = virtgpu_gem_alloc_object_ex(dev, guest_blob ? args->size : 0, false);
    if (!obj) return -ENOMEM;

    if (!guest_blob) obj->base.size = (uint32_t)args->size;
    if (vram_blob) {
        if (drm_gem_create_mmap_offset(&obj->base)) {
            drm_gem_object_put(&obj->base);
            return -ENOMEM;
        }
        obj->is_vram_blob = true;
        mutex_init(&obj->vram_lock);
    }
    obj->hw_res_handle = virtgpu_resource_id_alloc(vgdev);
    obj->created_blob  = true;
    obj->blob_mem      = args->blob_mem;
    obj->blob_flags    = args->blob_flags;
    obj->blob_id       = args->blob_id;
    obj->ctx_id        = host3d_blob ? vfpriv->ctx_id : 0;
    obj->width         = (uint32_t)args->size;
    obj->height        = 1;
    obj->format        = 0;
    obj->depth         = 1;

    ret = virtgpu_cmd_create_blob(vgdev, obj, args);
    if (ret) {
        obj->hw_res_handle = 0;
        drm_gem_object_put(&obj->base);
        return ret;
    }

    ret = drm_gem_handle_create(file_priv, &obj->base, &handle);
    if (ret) {
        drm_gem_object_put(&obj->base);
        return ret;
    }

    args->bo_handle  = handle;
    args->res_handle = obj->hw_res_handle;
    drm_gem_object_put(&obj->base);
    return 0;
}

/* Ioctl: CONTEXT_INIT */
static int virtgpu_ioctl_context_init(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct virtio_gpu_device            *vgdev  = (struct virtio_gpu_device *)dev->dev_private;
    struct drm_virtgpu_context_init     *args   = (struct drm_virtgpu_context_init *)data;
    struct virtio_gpu_fpriv             *vfpriv = (struct virtio_gpu_fpriv *)file_priv->driver_priv;
    struct drm_virtgpu_context_set_param params[4];
    uint32_t                             context_init = 0, num_rings = 0;
    uint64_t                             ring_mask = 0;
    char                                 debug_name[VIRTGPU_DEBUG_NAME_MAX];
    bool                                 seen_capset = false, seen_rings = false, seen_mask = false, seen_name = false;
    int                                  ret;

    if (!vgdev->has_virgl || !vgdev->has_context_init) return -EINVAL;
    if (!vfpriv || args->pad || args->num_params > 4 || (args->num_params && !args->ctx_set_params)) return -EINVAL;
    memset(params, 0, sizeof(params));
    memset(debug_name, 0, sizeof(debug_name));
    if (args->num_params && copy_from_user(params, (const void *)(uintptr_t)args->ctx_set_params, args->num_params * sizeof(params[0]))) return -EFAULT;

    for (uint32_t i = 0; i < args->num_params; i++) {
        switch (params[i].param) {
            case VIRTGPU_CONTEXT_PARAM_CAPSET_ID :
                if (seen_capset || params[i].value >= 64) return -EINVAL;
                if (params[i].value && !(vgdev->capset_id_mask & (1ULL << params[i].value))) return -EINVAL;
                seen_capset  = true;
                context_init = (uint32_t)params[i].value;
                break;
            case VIRTGPU_CONTEXT_PARAM_NUM_RINGS :
                if (seen_rings || !params[i].value || params[i].value > VIRTGPU_MAX_CONTEXT_RINGS) return -EINVAL;
                seen_rings = true;
                num_rings  = (uint32_t)params[i].value;
                break;
            case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK :
                if (seen_mask) return -EINVAL;
                seen_mask = true;
                ring_mask = params[i].value;
                break;
            case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME : {
                int n;
                if (seen_name || !params[i].value) return -EINVAL;
                n = strncpy_from_user(debug_name, (const char *)(uintptr_t)params[i].value, sizeof(debug_name));
                if (n < 0) return -EFAULT;
                if ((uint32_t)n >= sizeof(debug_name)) return -EINVAL;
                seen_name = true;
                break;
            }
            default :
                return -EINVAL;
        }
    }
    if (ring_mask && (!num_rings || (num_rings < 64 && (ring_mask >> num_rings)))) return -EINVAL;

    spin_lock(&vfpriv->context_lock);
    if (vfpriv->context_created) {
        spin_unlock(&vfpriv->context_lock);
        return -EEXIST;
    }
    vfpriv->context_init = context_init;
    /* Single default ring when the client does not ask for a ring count. */
    vfpriv->num_rings           = num_rings ? num_rings : 1U;
    vfpriv->ring_idx_mask       = ring_mask;
    vfpriv->explicit_debug_name = seen_name;
    if (seen_name) memcpy(vfpriv->debug_name, debug_name, sizeof(debug_name));
    spin_unlock(&vfpriv->context_lock);

    /* The host command sleeps on the response; it must not run under a spinlock (IRQs masked) or the single-CPU target deadlocks. */
    ret = virtgpu_cmd_ctx_create(vgdev, vfpriv->ctx_id, context_init, seen_name ? vfpriv->debug_name : NULL, seen_name ? (uint32_t)strlen(vfpriv->debug_name) : 0);

    /* Publish under the lock; a racing creator that won sets the flag. */
    spin_lock(&vfpriv->context_lock);
    if (!ret && !vfpriv->context_created) vfpriv->context_created = true;
    if (ret && vfpriv->context_created) ret = 0;
    spin_unlock(&vfpriv->context_lock);
    if (ret) return ret;

    return 0;
}

/*
 * DRM fourcc -> VirtIO GPU format constant.  The spec's B8G8R8X8/B8G8R8A8
 * byte-order names are the little-endian x86 images of XRGB8888/ARGB8888;
 * scanout exposes only those two 2D formats and must not silently
 * reinterpret anything else.  Returns 0 if unsupported.
 */
uint32_t virtgpu_drm_format_to_virtio(uint32_t drm_fourcc)
{
    switch (drm_fourcc) {
        case DRM_FORMAT_XRGB8888 :
            return VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
        case DRM_FORMAT_ARGB8888 :
            return VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM;
        default :
            return 0;
    }
}

/*
 * XRGB8888 and ARGB8888 have the same byte and colour-channel layout; only
 * the meaning of the high byte differs.  A final scanout is opaque, so a 2D
 * XRGB resource can safely back an ARGB framebuffer view (and vice versa).
 */
bool virtgpu_2d_formats_compatible(uint32_t resource_format, uint32_t framebuffer_format)
{
    if (resource_format == framebuffer_format) return true;

    return (resource_format == DRM_FORMAT_XRGB8888 && framebuffer_format == DRM_FORMAT_ARGB8888) || (resource_format == DRM_FORMAT_ARGB8888 && framebuffer_format == DRM_FORMAT_XRGB8888);
}

/* Page-flip: switch scanout to a new framebuffer (called from KMS) */
int virtgpu_page_flip(struct virtio_gpu_device *vgdev, struct drm_framebuffer *fb, struct drm_framebuffer *old_fb)
{
    struct drm_gem_object    *gem_obj    = fb ? fb->obj[0] : NULL;
    struct virtio_gpu_object *obj        = NULL;
    int                       scanout_id = 0;
    int                       ret;

    (void)old_fb;

    if (gem_obj) {
        if (!vgdev) return -EINVAL;
        obj = to_virtio_gpu_object(gem_obj);

        if (!obj) return -EINVAL;
        if (obj->created_blob) {
            obj->width  = fb->width;
            obj->height = fb->height;
            obj->format = fb->format;
            obj->stride = fb->pitches[0];
            ret         = virtgpu_cmd_set_scanout_blob(vgdev, scanout_id, obj);
            if (ret) {
                plogk("virtgpu: flip: blob update failed: %d\n", ret);
                return ret;
            }
            vgdev->current_scanout_obj    = obj;
            vgdev->current_fb             = fb;
            vgdev->current_scanout_width  = fb->width;
            vgdev->current_scanout_height = fb->height;
            vgdev->current_scanout_stride = fb->pitches[0];
            vgdev->current_scanout_offset = fb->offsets[0];
            return 0;
        }

        bool layout_changed = !vgdev->current_scanout_obj || vgdev->current_scanout_width != fb->width || vgdev->current_scanout_height != fb->height || vgdev->current_scanout_stride != fb->pitches[0]
                              || vgdev->current_scanout_offset != fb->offsets[0];
        bool need_scanout   = (obj != vgdev->current_scanout_obj || old_fb == NULL || layout_changed);

        if (obj->created_3d) {
            if (fb->width > obj->width || fb->height > obj->height || fb->offsets[0] || !virtgpu_drm_format_to_virtio(fb->format)) return -EINVAL;
            ret = virtgpu_cmd_update_scanout_3d(vgdev, scanout_id, obj, fb->width, fb->height, need_scanout);
        } else {
            /*
             * A 2D resource has an implicit packed row stride.  Userspace may
             * expose a smaller top-left framebuffer view of an over-allocated
             * resource, but the view must fit and preserve the resource layout.
             */
            if (fb->width > obj->width || fb->height > obj->height || fb->pitches[0] != obj->stride || fb->offsets[0] || !virtgpu_2d_formats_compatible(obj->format, fb->format)) return -EINVAL;
            ret = virtgpu_cmd_update_scanout_2d(vgdev, scanout_id, obj, fb->width, fb->height, need_scanout);
        }
        if (ret) {
            plogk("virtgpu: flip: batched update failed: %d\n", ret);
            return ret;
        }

        vgdev->current_scanout_obj    = obj;
        vgdev->current_scanout_width  = fb->width;
        vgdev->current_scanout_height = fb->height;
        vgdev->current_scanout_stride = fb->pitches[0];
        vgdev->current_scanout_offset = fb->offsets[0];
    } else {
        /* Disable scanout */
        ret = virtgpu_cmd_set_scanout(vgdev, scanout_id, NULL);
        if (ret) {
            plogk("virtgpu: flip: scanout disable failed: %d\n", ret);
            return ret;
        }
        vgdev->current_scanout_obj   = NULL;
        vgdev->current_scanout_width = vgdev->current_scanout_height = 0;
        vgdev->current_scanout_stride = vgdev->current_scanout_offset = 0;
    }

    vgdev->current_fb = fb;
    return 0;
}

/* DebugFS - simple feature dump */
static void virtgpu_debugfs_info(struct virtio_gpu_device *vgdev)
{
    plogk("virtgpu: Virgl=%d, edid=%d, blob=%d, ctx_init=%d\n", vgdev->has_virgl, vgdev->has_edid, vgdev->has_resource_blob, vgdev->has_context_init);
    plogk("virtgpu: %d scanout(s), ctrlq %d, cursorq %d\n", vgdev->num_scanouts, vgdev->ctrlq.num_max, vgdev->cursorq.num_max);
}

/* Module init / probe */
int virtio_gpu_driver_init(bool *display_owned)
{
    struct virtio_gpu_device *vgdev;
    struct vp_device         *vp;
    uint64_t                  features;
    struct virtio_gpu_config  gpu_config;
    int                       ret;

    vp = malloc(sizeof(*vp));
    if (!vp) {
        plogk("virtgpu: out of memory allocating virtio-pci device state.\n");
        return -ENOMEM;
    }

    ret = vp_find_device(PCI_VENDOR_ID_REDHAT, PCI_DEVICE_ID_VIRTIO_GPU, vp);
    if (ret) {
        free(vp);
        return ret;
    }

    vp_setup_device(vp);

    /* Negotiate features */
    features = (1ULL << VIRTIO_RING_F_INDIRECT_DESC) | (1ULL << VIRTIO_GPU_F_VIRGL) | (1ULL << VIRTIO_GPU_F_EDID) | (1ULL << VIRTIO_GPU_F_RESOURCE_UUID) | (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB)
               | (1ULL << VIRTIO_GPU_F_CONTEXT_INIT);

    ret = vp_negotiate_features(vp, features, &features);
    if (ret) {
        vp_release_device(vp);
        free(vp);
        return ret;
    }

    /* Allocate the virtio-gpu device */
    vgdev = malloc(sizeof(*vgdev));
    if (!vgdev) {
        plogk("virtgpu: out of memory allocating GPU device state.\n");
        vp_release_device(vp);
        free(vp);
        return -ENOMEM;
    }
    memset(vgdev, 0, sizeof(*vgdev));

    vgdev->vp_dev    = vp;
    vp->private_data = vgdev;

    vgdev->has_virgl         = !!(features & (1ULL << VIRTIO_GPU_F_VIRGL));
    vgdev->has_edid          = !!(features & (1ULL << VIRTIO_GPU_F_EDID));
    vgdev->has_resource_blob = !!(features & (1ULL << VIRTIO_GPU_F_RESOURCE_BLOB));
    vgdev->has_context_init  = vgdev->has_virgl && !!(features & (1ULL << VIRTIO_GPU_F_CONTEXT_INIT));

    vgdev->resource_idr_lock.lock = 0;
    vgdev->context_idr_lock.lock  = 0;
    mutex_init(&vgdev->cursorq_cmd_lock);
    wait_queue_init(&vgdev->cursorq_complete_wait);
    vgdev->irq_vector = -1;
    virtgpu_fence_drv_init(&vgdev->fence_drv, dma_fence_context_alloc(1));
    vgdev->next_resource_id = 1;
    vgdev->next_context_id  = 1;
    vgdev->num_scanouts     = 0;
    vgdev->capset_lock.lock = 0;

    /*
     * VirtIO spec 3.1.1: step 5 - set FEATURES_OK and verify.
     * DRIVER_OK must be set LAST, after all virtqueues are configured.
     */
    vp_set_status(vp, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);
    compiler_barrier();
    {
        uint8_t s = vp_get_status(vp);
        if (!(s & VIRTIO_STATUS_FEATURES_OK)) {
            plogk("virtgpu: Device rejected feature negotiation (status=0x%02x)\n", s);
            vp_release_device(vp);
            free(vgdev);
            return -ENODEV;
        }
    }

    /* Set up virtqueues (must be done before DRIVER_OK) */
    ret = virtgpu_vq_init(vgdev);
    if (ret) {
        vp_release_device(vp);
        free(vgdev);
        return ret;
    }

    /*
     * VirtIO spec 3.1.1: step 8 - set DRIVER_OK after queues are ready.
     * Use a write barrier to ensure all virtqueue setup stores are visible
     * to the device before the status write reaches it.
     */
    compiler_barrier();
    vp_set_status(vp, vp_get_status(vp) | VIRTIO_STATUS_DRIVER_OK);
    compiler_barrier();

    /* Host-visible blobs live in the device's shared memory BAR region. */
    if (vgdev->has_resource_blob) {
        uint64_t shm_phys = 0, shm_len = 0;

        if (vp_get_shm_region(vp, VIRTIO_GPU_SHM_ID_HOST_VISIBLE, &shm_phys, &shm_len) && shm_len >= PAGE_4K_SIZE) {
            if (virtgpu_vram_init(vgdev, shm_phys, shm_len) == 0) {
                vgdev->has_host_visible = true;
                plogk("virtgpu: host-visible SHM at phys 0x%llx (0x%llx bytes), host_visible=1\n", (unsigned long long)shm_phys, (unsigned long long)shm_len);
            }
        }
    }

    memset(&gpu_config, 0, sizeof(gpu_config));
    vp_read_device_config(vp, &gpu_config, 0, sizeof(gpu_config));
    vgdev->num_scanouts = gpu_config.num_scanouts > 16 ? 16 : (int)gpu_config.num_scanouts;

    /*
     * capset_index is 32-bit, but an untrusted device must not force an
     * unbounded probe loop.  The advertised UAPI mask has 64 bits.
     */
    vgdev->num_capsets = gpu_config.num_capsets > 64 ? 64 : gpu_config.num_capsets;
    for (uint32_t i = 0; i < vgdev->num_capsets; i++) {
        uint32_t id, version, size;
        if (!virtgpu_cmd_get_capset_info(vgdev, i, &id, &version, &size)) {
            vgdev->capsets[i].id          = id;
            vgdev->capsets[i].max_version = version;
            vgdev->capsets[i].max_size    = size;
            if (id < 64) vgdev->capset_id_mask |= 1ULL << id;
        }
    }

    /* Allocate the DRM device that carries driver-private state. */
    vgdev->drm_dev = drm_dev_alloc(&virtgpu_drm_driver);
    if (!vgdev->drm_dev) {
        DRM_ERROR("failed to allocate DRM device.\n");
        virtgpu_vq_fini(vgdev);
        vp_release_device(vp);
        free(vgdev);
        return -ENOMEM;
    }

    vgdev->drm_dev->dev_private = vgdev;
    if (vp->pci_dev && vp->pci_dev->device) {
        vgdev->drm_dev->parent_dev = pci_sysfs_find_device(vp->pci_dev->device->domain, (uint8_t)vp->pci_dev->device->bus, (uint8_t)vp->pci_dev->device->slot, (uint8_t)vp->pci_dev->device->func);
    }

    /*
     * Initialise the GPU first (display info, EDID, KMS pipeline and the
     * initial modeset) and only then publish the device to the DRM core.
     * The boot log shows the virtio-gpu info before the
     * "drm: Initialized virtio_gpu" banner.
     */
    ret = virtgpu_kms_init(vgdev);
    if (ret) {
        /*
         * Teardown resets the device, which destroys every host resource
         * and scanout; a restored boot framebuffer would not survive.
         */
        DRM_ERROR("KMS init failed: %d\n", ret);

        /* Stay unregistered so simpledrm can take the display. */
        drm_dev_unregister(vgdev->drm_dev);
        return ret;
    }

    /* Debug info */
    virtgpu_debugfs_info(vgdev);

    /* Publishes the /dev/dri nodes, sysfs and the core device list. */
    ret = drm_dev_register(vgdev->drm_dev, 0);
    if (ret) {
        /* drm_dev_unregister() releases every KMS/vq/pci resource. */
        drm_dev_unregister(vgdev->drm_dev);
        return ret;
    }

    /* drm_dev_register() already published the device to the DRM core. */
    virtio_gpu_probed_device = vgdev;
    plogk("virtgpu: VirtIO GPU driver registered (card/render node, 3D=%d, blob=%d)\n", vgdev->has_virgl, vgdev->has_resource_blob);

    if (display_owned) *display_owned = true;
    return 0;
}

/* GPU probe callback; reports whether KMS took the display. */
int virtio_gpu_probe(bool *display_owned)
{ return virtio_gpu_driver_init(display_owned); }

/* Return the probed virtio-gpu device, or NULL if no device was found. This is driver-private state; the DRM core itself never needs it. */
void *virtio_gpu_get_device(void)
{ return virtio_gpu_probed_device; }

/* Module exit hook. */
void virtio_gpu_module_exit(void)
{ /* No-op: device lifecycle is managed by the DRM release callback. */ }

#endif
