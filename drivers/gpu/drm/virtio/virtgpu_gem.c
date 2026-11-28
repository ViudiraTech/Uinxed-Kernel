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
#include <libs/std/stdlib.h>
#include <mem/frame.h>
#include <mem/mmap.h>
#include <mem/page.h>
#include <process/process.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

struct virtgpu_unref_cookie {
        bool                         backing_contiguous;
        uint64_t                     backing_phys;
        uint64_t                    *backing_pages;
        size_t                       backing_page_count;
        struct virtio_gpu_mem_entry *entries;
};

static void virtgpu_free_backing_arrays(bool contiguous, uint64_t backing_phys, uint64_t *backing_pages, size_t page_count, struct virtio_gpu_mem_entry *entries)
{
    free(entries);
    if (contiguous) {
        if (backing_phys) free_frames(backing_phys, page_count);
    } else if (backing_pages) {
        for (size_t i = 0; i < page_count; i++)
            if (backing_pages[i]) free_frames(backing_pages[i], 1);
        free(backing_pages);
    }
}

static void virtgpu_unref_free_cb(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    (void)vgdev;
    struct virtgpu_unref_cookie *c = vbuf->cb_data;
    if (!c) return;
    virtgpu_free_backing_arrays(c->backing_contiguous, c->backing_phys, c->backing_pages, c->backing_page_count, c->entries);
    free(c);
    vbuf->cb_data = NULL;
}

/* VRAM range released after the host completed RESOURCE_UNMAP_BLOB. */
struct virtgpu_vram_unmap_cookie {
        struct virtio_gpu_device *vgdev;
        uint64_t                  offset;
        uint64_t                  size;
};

static void virtgpu_vram_unmap_cb(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    struct virtgpu_vram_unmap_cookie *c = vbuf->cb_data;
    if (!c) return;
    (void)vgdev;

    /*
     * Only recycle the BAR range once the host really unmapped it.  On a
     * failed command the device state is unknown, so leaking the range is
     * safer than letting another blob reuse it while still mapped.
     */
    if (!vbuf->error) virtgpu_vram_free(c->vgdev, c->offset, c->size);
    free(c);
    vbuf->cb_data = NULL;
}

/* Free backing frames and entry arrays on an object. */
static void virtgpu_gem_release_backing(struct virtio_gpu_object *obj)
{
    if (!obj) return;
    virtgpu_free_backing_arrays(obj->backing_contiguous, obj->backing_phys, obj->backing_pages, obj->backing_page_count, obj->entries);
    obj->entries            = NULL;
    obj->num_entries        = 0;
    obj->backing_phys       = 0;
    obj->backing_pages      = NULL;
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
{ return virtgpu_gem_alloc_object_ex(dev, size, false); }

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

    if (obj->is_vram_blob) {
        struct virtio_gpu_device *vgdev = (struct virtio_gpu_device *)gem->dev->dev_private;

        /* Host-visible VRAM must be shared: MAP_PRIVATE would give the VMA COW semantics on device memory. */
        if (!(vma->flags & VM_SHARED)) return -EINVAL;
        if (!(obj->blob_flags & VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE)) return -EINVAL;
        if (!vgdev || !vgdev->has_host_visible) return -EINVAL;

        uint64_t obj_size = ALIGN_UP((uint64_t)obj->base.size, PAGE_4K_SIZE);
        if (!obj_size || obj_offset >= obj_size || size > obj_size - obj_offset) return -EINVAL;

        int ret = virtgpu_vram_map_object(vgdev, obj);
        if (ret) return ret;
        if (obj->vram_size < obj_offset + size) return -EINVAL;

        vma->flags = (vma->flags & ~(VM_WC | VM_UC)) | VM_PFNMAP;
        switch (obj->map_info & VIRTIO_GPU_MAP_CACHE_MASK) {
            case VIRTIO_GPU_MAP_CACHE_WC :
            case VIRTIO_GPU_MAP_CACHE_NONE :
                vma->flags |= VM_WC;
                break;
            case VIRTIO_GPU_MAP_CACHE_UNCACHED :
                vma->flags |= VM_UC;
                break;
            default :
                /* VIRTIO_GPU_MAP_CACHE_CACHED: keep write-back. */
                break;
        }

        uint64_t pte_flags = vm_flags_to_pte(vma->flags);
        size_t   npages    = size / PAGE_4K_SIZE;
        for (size_t mapped = 0; mapped < npages; mapped++) {
            /* PCI MMIO memory, not frame-allocator memory: map without retaining a frame reference. */
            uint64_t pfn_phys = vgdev->host_visible_phys + obj->vram_offset + obj_offset + (mapped * PAGE_4K_SIZE);
            if (page_map_new_to(proc->user_page_dir, vma->start + (mapped * PAGE_4K_SIZE), pfn_phys, pte_flags) < 0) {
                for (size_t j = 0; j < mapped; j++) (void)page_unmap_release(proc->user_page_dir, vma->start + (j * PAGE_4K_SIZE));
                return -ENOMEM;
            }
        }
        return 0;
    }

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

/* Release the host resource and free the GEM object (deferring backing release until async UNREF completes). */
void virtgpu_gem_free_object(struct drm_gem_object *gem_obj)
{
    struct virtio_gpu_object *obj = to_virtio_gpu_object(gem_obj);
    struct virtio_gpu_device *vgdev;

    if (!obj) return;
    vgdev = (struct virtio_gpu_device *)gem_obj->dev->dev_private;

    uint64_t          rflags = spin_lock_irqsave(&obj->fence_lock);
    struct dma_fence *lf     = obj->last_fence;
    obj->last_fence          = NULL;
    spin_unlock_irqrestore(&obj->fence_lock, rflags);
    dma_fence_put(lf);

    bool use_async = vgdev && obj->hw_res_handle && !__atomic_load_n(&vgdev->shutting_down, __ATOMIC_ACQUIRE) && !vgdev->ctrlq.broken && __atomic_load_n(&vgdev->vq_worker_running, __ATOMIC_ACQUIRE);

    /*
     * A mapped host-visible blob must be unmapped before RESOURCE_UNREF, and
     * the BAR range must not return to the allocator until the host really
     * completed the unmap (the async callback does the release).
     */
    if (vgdev && obj->hw_res_handle && obj->is_vram_blob && obj->vram_mapped) {
        bool async_unmap = false;

        if (use_async) {
            struct virtgpu_vram_unmap_cookie *vc = calloc(1, sizeof(*vc));
            if (vc) {
                vc->vgdev  = vgdev;
                vc->offset = obj->vram_offset;
                vc->size   = obj->vram_size;
                if (virtgpu_cmd_resource_unmap_blob_async(vgdev, obj->hw_res_handle, virtgpu_vram_unmap_cb, vc) == 0) {
                    async_unmap = true;
                } else {
                    free(vc);
                }
            }
        }
        obj->vram_mapped = false;
        if (!async_unmap) {
            (void)virtgpu_cmd_resource_unmap_blob(vgdev, obj->hw_res_handle);
            virtgpu_vram_free(vgdev, obj->vram_offset, obj->vram_size);
        }
    }

    if (obj->hw_res_handle) {
        while (obj->context_attachments) {
            struct virtio_gpu_context_attachment *att = obj->context_attachments;
            obj->context_attachments                  = att->next;
            if (use_async)
                (void)virtgpu_cmd_ctx_detach_resource_async(vgdev, att->ctx_id, obj->hw_res_handle);
            else
                (void)virtgpu_cmd_ctx_detach_resource(vgdev, att->ctx_id, obj->hw_res_handle);
            free(att);
        }

        if (use_async) {
            struct virtgpu_unref_cookie *cookie = calloc(1, sizeof(*cookie));
            if (cookie) {
                cookie->backing_contiguous = obj->backing_contiguous;
                cookie->backing_phys       = obj->backing_phys;
                cookie->backing_pages      = obj->backing_pages;
                cookie->backing_page_count = obj->backing_page_count;
                cookie->entries            = obj->entries;

                obj->entries            = NULL;
                obj->num_entries        = 0;
                obj->backing_phys       = 0;
                obj->backing_pages      = NULL;
                obj->backing_page_count = 0;
                obj->base.backing       = NULL;

                if (virtgpu_cmd_unref_resource_async(vgdev, obj->hw_res_handle, virtgpu_unref_free_cb, cookie) == 0) {
                    free(obj);
                    return;
                }
                virtgpu_free_backing_arrays(cookie->backing_contiguous, cookie->backing_phys, cookie->backing_pages, cookie->backing_page_count, cookie->entries);
                free(cookie);
                free(obj);
                return;
            }
        }

        if (obj->backing_attached) (void)virtgpu_cmd_detach_backing(vgdev, obj->hw_res_handle);
        (void)virtgpu_cmd_unref_resource(vgdev, obj->hw_res_handle);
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
