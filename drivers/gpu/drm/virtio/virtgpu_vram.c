/*
 *
 *      virtgpu_vram.c
 *      VirtIO-GPU host-visible blob VRAM manager
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/virtio/virtgpu_drv.h>
#include <libs/std/stdlib.h>
#include <mem/page.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

/* Allocate one free-interval node. */
static struct virtgpu_vram_range *virtgpu_vram_node_alloc(uint64_t start, uint64_t end)
{
    struct virtgpu_vram_range *range = malloc(sizeof(*range));
    if (!range) return NULL;
    range->start = start;
    range->end   = end;
    range->next  = NULL;
    return range;
}

/* Initialise the allocator over [0, size) of the host-visible region at @phys. */
int virtgpu_vram_init(struct virtio_gpu_device *vgdev, uint64_t phys, uint64_t size)
{
    if (!vgdev || !phys || !size) return -EINVAL;

    size = ALIGN_DOWN(size, PAGE_4K_SIZE);
    if (!size) return -EINVAL;

    struct virtgpu_vram_range *range = virtgpu_vram_node_alloc(0, size);
    if (!range) return -ENOMEM;

    uint64_t                   rflags = spin_lock_irqsave(&vgdev->vram_alloc_lock);
    struct virtgpu_vram_range *old    = vgdev->vram_free_list;
    vgdev->vram_free_list             = range;
    vgdev->host_visible_phys          = phys;
    vgdev->host_visible_size          = size;
    spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);

    while (old) {
        struct virtgpu_vram_range *next = old->next;
        free(old);
        old = next;
    }
    return 0;
}

/* Release the allocator state. */
void virtgpu_vram_fini(struct virtio_gpu_device *vgdev)
{
    if (!vgdev) return;

    uint64_t                   rflags = spin_lock_irqsave(&vgdev->vram_alloc_lock);
    struct virtgpu_vram_range *range  = vgdev->vram_free_list;
    vgdev->vram_free_list             = NULL;
    vgdev->host_visible_phys          = 0;
    vgdev->host_visible_size          = 0;
    vgdev->has_host_visible           = false;
    spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);

    while (range) {
        struct virtgpu_vram_range *next = range->next;
        free(range);
        range = next;
    }
}

/* First-fit allocation of @size bytes; the size is rounded up to a page. */
int virtgpu_vram_alloc(struct virtio_gpu_device *vgdev, uint64_t size, uint64_t *offset_out)
{
    if (!vgdev || !offset_out) return -EINVAL;
    if (!size || size > UINT64_MAX - (PAGE_4K_SIZE - 1)) return -EINVAL;

    size = ALIGN_UP(size, PAGE_4K_SIZE);

    uint64_t rflags = spin_lock_irqsave(&vgdev->vram_alloc_lock);
    for (struct virtgpu_vram_range **link = &vgdev->vram_free_list; *link; link = &(*link)->next) {
        struct virtgpu_vram_range *range = *link;

        if (range->end - range->start < size) continue;

        uint64_t                   offset  = range->start;
        struct virtgpu_vram_range *removed = NULL;
        if (range->end - range->start == size) {
            *link   = range->next;
            removed = range;
        } else {
            range->start += size;
        }
        spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);
        free(removed);
        *offset_out = offset;
        return 0;
    }
    spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);
    return -ENOSPC;
}

/* Return @size bytes at @offset, coalescing with neighbouring free intervals. */
void virtgpu_vram_free(struct virtio_gpu_device *vgdev, uint64_t offset, uint64_t size)
{
    if (!vgdev || !size) return;

    offset = ALIGN_DOWN(offset, PAGE_4K_SIZE);
    size   = ALIGN_UP(size, PAGE_4K_SIZE);
    if (offset > UINT64_MAX - size) return;
    uint64_t end = offset + size;

    /* Pre-allocate outside the spinlock since heap ops may sleep/lock. */
    struct virtgpu_vram_range *spare        = virtgpu_vram_node_alloc(offset, end);
    struct virtgpu_vram_range *merged_free  = NULL;
    bool                       alloc_failed = false;

    uint64_t                   rflags = spin_lock_irqsave(&vgdev->vram_alloc_lock);
    struct virtgpu_vram_range *prev   = NULL;
    struct virtgpu_vram_range *cur    = vgdev->vram_free_list;
    while (cur && cur->start < offset) {
        prev = cur;
        cur  = cur->next;
    }

    /* Refuse overlapping ranges: the caller handed us a range twice. */
    if ((prev && prev->end > offset) || (cur && cur->start < end)) {
        spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);
        free(spare);
        return;
    }

    if (prev && prev->end == offset) {
        prev->end = end;
        if (cur && cur->start == end) {
            prev->end   = cur->end;
            prev->next  = cur->next;
            merged_free = cur;
        }
    } else if (cur && cur->start == end) {
        cur->start = offset;
    } else if (!spare) {
        alloc_failed = true;
    } else {
        spare->next = cur;
        if (prev) {
            prev->next = spare;
        } else {
            vgdev->vram_free_list = spare;
        }
        spare = NULL;
    }
    spin_unlock_irqrestore(&vgdev->vram_alloc_lock, rflags);

    free(spare);
    free(merged_free);
    if (alloc_failed) plogk("virtgpu: VRAM free-list node allocation failed (offset=0x%llx size=0x%llx)\n", (unsigned long long)offset, (unsigned long long)size);
}

/* Map a VRAM blob into the host-visible region (lazy, once per object). */
int virtgpu_vram_map_object(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj)
{
    if (!vgdev || !obj || !obj->is_vram_blob || !obj->hw_res_handle) return -EINVAL;
    if (!vgdev->has_host_visible) return -EINVAL;

    mutex_lock(&obj->vram_lock);
    if (obj->vram_mapped) {
        mutex_unlock(&obj->vram_lock);
        return 0;
    }

    uint64_t size = ALIGN_UP((uint64_t)obj->base.size, PAGE_4K_SIZE);
    if (!size) {
        mutex_unlock(&obj->vram_lock);
        return -EINVAL;
    }

    uint64_t offset = 0;
    int      ret    = virtgpu_vram_alloc(vgdev, size, &offset);
    if (ret) {
        mutex_unlock(&obj->vram_lock);
        return ret;
    }

    uint32_t map_info = 0;
    ret               = virtgpu_cmd_resource_map_blob(vgdev, obj->hw_res_handle, offset, &map_info);
    if (ret) {
        virtgpu_vram_free(vgdev, offset, size);
        mutex_unlock(&obj->vram_lock);
        return ret;
    }

    obj->vram_offset = offset;
    obj->vram_size   = size;
    obj->map_info    = map_info;
    obj->vram_mapped = true;
    mutex_unlock(&obj->vram_lock);
    return 0;
}

#endif
