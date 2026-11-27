/*
 *
 *      virtgpu_gem.c
 *      VirtIO-GPU GEM object management
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/virtio/virtgpu_drv.h>
#include <drivers/gpu/drm/virtio/virtgpu_kms.h>
#include <mem/frame.h>
#include <mem/mmap.h>
#include <mem/page.h>
#include <process/process.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

/* Free backing frames and entry arrays on an object. */
static void virtgpu_gem_release_backing(struct virtio_gpu_object *obj)
{
    if (!obj) return;
    free(obj->entries);
    obj->entries     = NULL;
    obj->num_entries = 0;

    if (obj->backing_contiguous) {
        if (obj->backing_phys) free_frames(obj->backing_phys, obj->backing_page_count);
        obj->backing_phys = 0;
    } else if (obj->backing_pages) {
        for (size_t i = 0; i < obj->backing_page_count; i++)
            if (obj->backing_pages[i]) free_frames(obj->backing_pages[i], 1);
        free(obj->backing_pages);
        obj->backing_pages = NULL;
    }
    obj->backing_page_count = 0;
    obj->base.backing       = NULL;
}

/* Allocate single 4K pages and coalesce physically contiguous runs into virtio_gpu_mem_entry[]. */
static int virtgpu_gem_alloc_sg_backing(struct virtio_gpu_object *obj, size_t size)
{
    size_t page_count  = ALIGN_UP(size, PAGE_4K_SIZE) / PAGE_4K_SIZE;
    obj->backing_pages = calloc(page_count, sizeof(uint64_t));
    if (!obj->backing_pages) return -ENOMEM;

    obj->backing_page_count = page_count;
    for (size_t i = 0; i < page_count; i++) {
        uint64_t frame = alloc_frames(1);
        if (!frame) {
            virtgpu_gem_release_backing(obj);
            return -ENOMEM;
        }
        obj->backing_pages[i] = frame;
        memset(phys_to_virt(frame), 0, PAGE_4K_SIZE);
    }

    uint32_t segs    = 1;
    uint32_t cur_len = PAGE_4K_SIZE;
    for (size_t i = 1; i < page_count; i++) {
        if (obj->backing_pages[i] != obj->backing_pages[i - 1] + PAGE_4K_SIZE || cur_len > UINT32_MAX - PAGE_4K_SIZE) {
            segs++;
            cur_len = PAGE_4K_SIZE;
        } else {
            cur_len += PAGE_4K_SIZE;
        }
    }

    obj->entries = calloc(segs, sizeof(struct virtio_gpu_mem_entry));
    if (!obj->entries) {
        virtgpu_gem_release_backing(obj);
        return -ENOMEM;
    }

    uint32_t out_idx   = 0;
    uint64_t run_start = obj->backing_pages[0];
    uint32_t run_len   = PAGE_4K_SIZE;
    for (size_t i = 1; i < page_count; i++) {
        if (obj->backing_pages[i] == run_start + run_len && run_len <= UINT32_MAX - PAGE_4K_SIZE) {
            run_len += PAGE_4K_SIZE;
        } else {
            if (out_idx >= segs) {
                virtgpu_gem_release_backing(obj);
                return -EINVAL;
            }
            obj->entries[out_idx++] = (struct virtio_gpu_mem_entry) {.addr = run_start, .length = run_len, .padding = 0};
            run_start               = obj->backing_pages[i];
            run_len                 = PAGE_4K_SIZE;
        }
    }
    if (out_idx >= segs) {
        virtgpu_gem_release_backing(obj);
        return -EINVAL;
    }
    obj->entries[out_idx++] = (struct virtio_gpu_mem_entry) {.addr = run_start, .length = run_len, .padding = 0};
    obj->num_entries        = out_idx;
    return 0;
}

/* Allocate a GEM object backed by either scatter-gather 4K pages or contiguous frames (console_fb). */
struct virtio_gpu_object *virtgpu_gem_alloc_object_ex(struct drm_device *dev, size_t size, bool contiguous)
{
    struct virtio_gpu_object *obj = malloc(sizeof(*obj));
    if (!obj) return NULL;
    memset(obj, 0, sizeof(*obj));
    obj->context_lock.lock  = 0;
    obj->backing_contiguous = contiguous;

    drm_gem_object_init(dev, &obj->base, size);

    if (size > 0) {
        if (size > UINT32_MAX || size > SIZE_MAX - (PAGE_4K_SIZE - 1)) {
            free(obj);
            return NULL;
        }
        if (contiguous) {
            obj->backing_page_count = ALIGN_UP(size, PAGE_4K_SIZE) / PAGE_4K_SIZE;
            obj->backing_phys       = alloc_frames(obj->backing_page_count);
            if (!obj->backing_phys) {
                DRM_ERROR("GEM contiguous backing allocation failed (%zu pages)\n", obj->backing_page_count);
                free(obj);
                return NULL;
            }
            obj->base.backing = phys_to_virt(obj->backing_phys);
            memset(obj->base.backing, 0, obj->backing_page_count * PAGE_4K_SIZE);

            obj->num_entries = 1;
            obj->entries     = malloc(sizeof(struct virtio_gpu_mem_entry));
            if (!obj->entries) {
                DRM_ERROR("GEM memory entry allocation failed (size=%zu)\n", size);
                virtgpu_gem_release_backing(obj);
                free(obj);
                return NULL;
            }
            obj->entries[0].addr    = obj->backing_phys;
            obj->entries[0].length  = (uint32_t)size;
            obj->entries[0].padding = 0;
        } else {
            if (virtgpu_gem_alloc_sg_backing(obj, size) < 0) {
                DRM_ERROR("GEM SG backing allocation failed (size=%zu)\n", size);
                free(obj);
                return NULL;
            }
        }
    }

    if (size && drm_gem_create_mmap_offset(&obj->base)) {
        DRM_ERROR("GEM mmap offset allocation failed (size=%zu)\n", size);
        virtgpu_gem_release_backing(obj);
        free(obj);
        return NULL;
    }

    return obj;
}

/* Allocate a GEM object backed by scatter-gather 4K frames. */
struct virtio_gpu_object *virtgpu_gem_alloc_object(struct drm_device *dev, size_t size)
{
    return virtgpu_gem_alloc_object_ex(dev, size, false);
}

/* Map scatter-gather or contiguous GEM backing pages directly into a userspace VMA. */
int virtgpu_gem_mmap(struct drm_device *dev, struct drm_gem_object *gem, struct vm_area *vma, size_t obj_offset, size_t size, int flags)
{
    (void)dev;
    (void)flags;

    if (!gem || !vma || !size) return -EINVAL;
    if ((obj_offset & (PAGE_4K_SIZE - 1)) || (size & (PAGE_4K_SIZE - 1))) return -EINVAL;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    struct virtio_gpu_object *obj = to_virtio_gpu_object(gem);
    if (!obj->backing_page_count) return -EINVAL;
    if (obj->backing_contiguous && !obj->backing_phys) return -EINVAL;
    if (!obj->backing_contiguous && !obj->backing_pages) return -EINVAL;

    size_t start_pg = obj_offset / PAGE_4K_SIZE;
    size_t npages   = size / PAGE_4K_SIZE;
    if (start_pg > obj->backing_page_count || npages > obj->backing_page_count - start_pg) return -EINVAL;

    uint64_t pte_flags = vm_flags_to_pte(vma->flags);
    size_t   mapped    = 0;
    for (; mapped < npages; mapped++) {
        uint64_t frame    = obj->backing_contiguous ? (obj->backing_phys + ((start_pg + mapped) * PAGE_4K_SIZE)) : obj->backing_pages[start_pg + mapped];
        bool     retained = frame && frame_retain_range(frame, 1) == 0;
        if (!retained || page_map_new_to(proc->user_page_dir, vma->start + (mapped * PAGE_4K_SIZE), frame, pte_flags) < 0) {
            if (retained) (void)frame_release_range(frame, 1);
            for (size_t j = 0; j < mapped; j++) (void)page_unmap_release(proc->user_page_dir, vma->start + (j * PAGE_4K_SIZE));
            return -ENOMEM;
        }
    }

    return 0;
}

/* Release the host resource and free the GEM object. */
void virtgpu_gem_free_object(struct drm_gem_object *gem_obj)
{
    struct virtio_gpu_object *obj = to_virtio_gpu_object(gem_obj);
    struct virtio_gpu_device *vgdev;

    if (!obj) return;
    vgdev = (struct virtio_gpu_device *)gem_obj->dev->dev_private;

    /* Release host-side resource */
    if (obj->hw_res_handle) {
        while (obj->context_attachments) {
            uint32_t ctx_id = obj->context_attachments->ctx_id;
            if (virtgpu_object_detach_context(vgdev, obj, ctx_id)) {
                struct virtio_gpu_context_attachment *stale = obj->context_attachments;
                obj->context_attachments                    = stale->next;
                free(stale);
            }
        }
        if (obj->backing_attached) virtgpu_cmd_detach_backing(vgdev, obj->hw_res_handle);
        virtgpu_cmd_unref_resource(vgdev, obj->hw_res_handle);
    }

    virtgpu_gem_release_backing(obj);
    free(obj);
}

/* Create a dumb-buffer backed by a host-side 2D resource. */
int virtgpu_gem_dumb_create(struct drm_file *file_priv, struct drm_device *dev, struct drm_mode_create_dumb *args)
{
    struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)dev->dev_private;
    struct virtio_gpu_object *obj;
    size_t                    size;
    int                       ret;
    uint32_t                  handle;

    if (!args || !args->width || !args->height || args->bpp != 32 || args->flags) return -EINVAL;
    if (args->width > dev->mode_config.max_width || args->height > dev->mode_config.max_height) return -EINVAL;
    if (args->width > UINT32_MAX / 4) return -EINVAL;

    /* Round up pitch to alignment */
    args->pitch = ALIGN_UP(args->width * (args->bpp / 8), VIRTGPU_STRIDE_ALIGN);
    args->size  = (uint64_t)args->pitch * args->height;
    size        = args->size;

    obj = virtgpu_gem_alloc_object(dev, size);
    if (!obj) return -ENOMEM;

    obj->format     = DRM_FORMAT_XRGB8888;
    obj->width      = args->width;
    obj->height     = args->height;
    obj->stride     = args->pitch;
    obj->depth      = 24;
    obj->dumb       = true;
    obj->created_3d = false;

    /* Allocate a host-side resource ID */
    obj->hw_res_handle = virtgpu_resource_id_alloc(vgdev);

    /* Create 2D resource on host */
    ret = virtgpu_cmd_create_resource_2d(vgdev, obj);
    if (ret) {
        DRM_ERROR("Dumb_create: host 2D resource creation failed (ret=%d, %ux%u)\n", ret, args->width, args->height);
        obj->hw_res_handle = 0;
        drm_gem_object_put(&obj->base);
        return ret;
    }

    /* Attach backing storage */
    ret = virtgpu_cmd_attach_backing(vgdev, obj);
    if (ret) {
        DRM_ERROR("Dumb_create: backing attach failed (ret=%d, res_id=%u)\n", ret, obj->hw_res_handle);
        drm_gem_object_put(&obj->base);
        return ret;
    }
    obj->backing_attached = true;

    /* Create GEM handle for userspace */
    ret = drm_gem_handle_create(file_priv, &obj->base, &handle);
    if (ret) {
        DRM_ERROR("Dumb_create: GEM handle creation failed (ret=%d)\n", ret);
        drm_gem_object_put(&obj->base);
        return ret;
    }

    args->handle = handle;
    drm_gem_object_put(&obj->base);
    return 0;
}

/* Return the mmap offset for a dumb-buffer handle. */
int virtgpu_gem_dumb_map_offset(struct drm_file *file_priv, struct drm_device *dev, uint32_t handle, uint64_t *offset)
{
    struct drm_gem_object *gem_obj;

    (void)dev;
    gem_obj = drm_gem_object_lookup(file_priv, handle);
    if (!gem_obj) return -ENOENT;

    /*
     * Use the GEM object's backing memory address as the mmap offset.
     * The core DRM mmap handler (drm_dev_file_mmap) will look it up.
     */
    if (!gem_obj->mmap_offset) {
        drm_gem_object_put(gem_obj);
        return -EINVAL;
    }
    *offset = gem_obj->mmap_offset;

    drm_gem_object_put(gem_obj);
    return 0;
}

/* Export a GEM object as a PRIME dma-buf fd. */
int virtgpu_gem_prime_export(struct drm_device *dev, struct drm_gem_object *obj, int *prime_fd)
{
    (void)obj;
    return drm_gem_prime_handle_to_fd(dev, NULL, 0, DRM_PRIME_CAP_EXPORT, prime_fd);
}

/* Import a dma-buf as a GEM object owned by this device. */
struct drm_gem_object *virtgpu_gem_prime_import(struct drm_device *dev, void *dma_buf)
{
    struct drm_gem_object *obj = (struct drm_gem_object *)dma_buf;

    if (!obj || obj->dev != dev) return NULL;
    drm_gem_object_get(obj);
    return obj;
}

#endif
