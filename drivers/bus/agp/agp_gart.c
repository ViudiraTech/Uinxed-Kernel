/*
 *
 *      agp_gart.c
 *      AGP aperture allocation and graphics address remapping
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/bus/agp/agp_internal.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>

/* Serialize aperture operations against suspend and mapping changes. */
static int agp_acquire_aperture(const agp_device_t *target, agp_endpoint_t **out)
{
    agp_endpoint_t *ep = agp_endpoint(target);
    if (!ep || target->role != AGP_TARGET) return -EINVAL;
    if (__atomic_test_and_set(&ep->busy, __ATOMIC_SEQ_CST)) return -EBUSY;
    if (agp_is_frozen()) {
        __atomic_clear(&ep->busy, __ATOMIC_RELEASE);
        return -EBUSY;
    }
    *out = ep;
    return 0;
}

/* Release the aperture and return the operation status. */
static int agp_release_aperture(agp_endpoint_t *ep, int ret)
{
    __atomic_clear(&ep->busy, __ATOMIC_RELEASE);
    return ret;
}

/* Register the target's aperture and page table operations. */
int agp_aperture_register(const agp_device_t *target, const agp_aperture_t *aperture)
{
    if (!aperture || !aperture->update || !aperture->size) return -EINVAL;
    if ((aperture->base | aperture->size) & AGP_PAGE_MASK) return -EINVAL;
    if (aperture->base > ~(uint64_t)0 - aperture->size) return -EINVAL;
    if (aperture->dma_mask < AGP_PAGE_MASK || (aperture->dma_mask & (aperture->dma_mask + 1))) return -EINVAL;

    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);
    if (ret) return ret;
    if (ep->aperture.update) return agp_release_aperture(ep, -EEXIST);

    ep->aperture = *aperture;
    return agp_release_aperture(ep, 0);
}

/* Remove an aperture after all mappings have been released. */
int agp_aperture_unregister(const agp_device_t *target)
{
    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);
    if (ret) return ret;
    if (!ep->aperture.update) return agp_release_aperture(ep, -ENODEV);
    if (ep->maps) return agp_release_aperture(ep, -EBUSY);
    ep->aperture = (agp_aperture_t) {0};
    return agp_release_aperture(ep, 0);
}

/* Return the aperture bounds and available space in bytes. */
int agp_aperture_info(const agp_device_t *target, uint64_t *base, uint64_t *size, uint64_t *free_bytes)
{
    if (!base || !size || !free_bytes) return -EINVAL;
    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);

    if (ret) return ret;
    if (!ep->aperture.update) return agp_release_aperture(ep, -ENODEV);
    *base = ep->aperture.base;
    *size = *free_bytes = ep->aperture.size;

    for (agp_mapping_t *mapping = ep->maps; mapping; mapping = mapping->next) *free_bytes -= mapping->count * AGP_PAGE_SIZE;
    return agp_release_aperture(ep, 0);
}

/* Map physical pages into a contiguous range of bus addresses. */
int agp_bind_pages(const agp_device_t *target, uint64_t offset, const uint64_t *pages, size_t count, uint64_t *address)
{
    int automatic = offset == AGP_OFFSET_AUTO;
    if (!pages || !count || !address || (!automatic && (offset & AGP_PAGE_MASK))) return -EINVAL;

    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);
    if (ret) return ret;
    const agp_aperture_t *aperture = &ep->aperture;
    if (!aperture->update) return agp_release_aperture(ep, -ENODEV);
    if (count > aperture->size / AGP_PAGE_SIZE) return agp_release_aperture(ep, -ENOSPC);

    uint64_t bytes = count * AGP_PAGE_SIZE;
    if (automatic) offset = 0;

    /* Offset order lets AGP_OFFSET_AUTO take the first gap that fits. */
    agp_mapping_t **slot = &ep->maps;
    while (*slot) {
        agp_mapping_t *mapping = *slot;
        if (offset <= mapping->offset && bytes <= mapping->offset - offset) break;
        uint64_t end = mapping->offset + (mapping->count * AGP_PAGE_SIZE);
        if (offset < end) {
            if (!automatic) return agp_release_aperture(ep, -EBUSY);
            offset = end;
        }
        slot = &mapping->next;
    }
    if (offset > aperture->size - bytes) return agp_release_aperture(ep, -ENOSPC);
    for (size_t i = 0; i < count; i++)
        if ((pages[i] & AGP_PAGE_MASK) || (pages[i] | AGP_PAGE_MASK) > aperture->dma_mask) return agp_release_aperture(ep, -ERANGE);

    agp_mapping_t *mapping = malloc(sizeof(*mapping) + (count * sizeof(*pages)));
    if (!mapping) return agp_release_aperture(ep, -ENOMEM);
    mapping->offset = offset;
    mapping->count  = count;
    mapping->next   = *slot;

    /* Resume can rebuild the GART long after the caller releases its array. */
    memcpy(mapping->pages, pages, count * sizeof(*pages));

    ret = aperture->update(aperture->context, offset / AGP_PAGE_SIZE, mapping->pages, count);
    if (ret)
        free(mapping);
    else {
        *slot    = mapping;
        *address = aperture->base + offset;
    }
    return agp_release_aperture(ep, ret);
}

/* Remove a complete mapping by bus address and page count. */
int agp_unbind_pages(const agp_device_t *target, uint64_t address, size_t count)
{
    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);
    if (ret) return ret;
    const agp_aperture_t *aperture = &ep->aperture;
    if (!aperture->update) return agp_release_aperture(ep, -ENODEV);
    for (agp_mapping_t **slot = &ep->maps; *slot; slot = &(*slot)->next) {
        agp_mapping_t *mapping = *slot;
        if (aperture->base + mapping->offset != address || count != mapping->count) continue;
        ret = aperture->update(aperture->context, mapping->offset / AGP_PAGE_SIZE, 0, count);
        if (!ret) {
            *slot = mapping->next;
            free(mapping);
        }
        return agp_release_aperture(ep, ret);
    }
    return agp_release_aperture(ep, -ENOENT);
}

/* Only called with the bus frozen and all prior updates drained. */
int agp_replay_maps(agp_endpoint_t *ep)
{
    for (agp_mapping_t *mapping = ep->maps; mapping; mapping = mapping->next) {
        int ret = ep->aperture.update(ep->aperture.context, mapping->offset / AGP_PAGE_SIZE, mapping->pages, mapping->count);
        if (ret) return ret;
    }
    return 0;
}

/* Enhanced register set (AGP 3.5). Never size a live BAR by writing ones. */
int agp_read_aperture(const agp_device_t *target, uint64_t *base, uint64_t *size)
{
    if (!base || !size) return -EINVAL;
    agp_endpoint_t *ep;
    int             ret = agp_acquire_aperture(target, &ep);

    if (ret) return ret;
    if (target->major != 3 || target->minor < 5 || target->capability > 0xe8) return agp_release_aperture(ep, -EOPNOTSUPP);
    uint32_t value = read_pci((pci_device_reg_t) {target->pci, target->capability + 0x14});
    uint32_t low   = read_pci((pci_device_reg_t) {target->pci, 0x10});

    if (value == 0xffffffffu || (low & 3)) return agp_release_aperture(ep, -EIO);
    if ((value >> 28) != 0) return agp_release_aperture(ep, -EOPNOTSUPP);

    /* Bits 7:6 form a reserved hole in the ten-bit aperture mask. */
    unsigned mask  = (value & 63) | ((value & 0xf00) >> 2);
    unsigned units = 1024 - mask;
    if ((value & 0xc0) || (units & (units - 1))) return agp_release_aperture(ep, -EINVAL);

    uint64_t bytes = (uint64_t)units << 22;
    uint64_t start = low & ~15u;
    if (low & 4) start |= (uint64_t)read_pci((pci_device_reg_t) {target->pci, 0x14}) << 32;
    if (!start || (start & (bytes - 1)) || start > ~(uint64_t)0 - bytes) return agp_release_aperture(ep, -ERANGE);

    *base = start;
    *size = bytes;
    return agp_release_aperture(ep, 0);
}
