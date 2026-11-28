/*
 *
 *      virtpci.c
 *      VirtIO PCI transport layer
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <drivers/bus/virtpci.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/frame.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <mem/page.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_PCI

/* Return the MMIO virtual address for a given PCI capability. Maps the BAR fully (if not yet mapped) and returns bar_base + cap->offset. */
static volatile void *vp_map_cap_bar(struct vp_device *dev, struct vp_cap *cap)
{
    pci_bar_t bar;

    if (pci_map_bar(dev->pci_dev, cap->bar, &bar) < 0) {
        plogk("virtpci: BAR %u for device %04x:%04x is not a usable memory BAR.\n", cap->bar, dev->vendor_id, dev->device_id);
        return NULL;
    }

    /*
     * pci_map_bar maps the BAR uncacheable (PTE_PCD) into the HHDM window.
     * Without PCD, the CPU caches all MMIO accesses (Write-Back),
     * so writes to device registers never reach the PCI bus and
     * the device never sees status updates, queue configs, or
     * notify doorbell kicks.
     */
    return (volatile void *)((uintptr_t)bar.virt + cap->offset);
}

/* Scan the vendor-defined PCI capability list. */
static int vp_scan_caps(struct vp_device *dev)
{
    pci_device_cache_t *pci = dev->pci_dev;
    pci_device_reg_t    reg = {pci, 0x34};
    uint32_t            cap_off;
    int                 found_common = 0, found_notify = 0, found_isr = 0;

    reg.offset = 0x34;
    cap_off    = read_pci(reg) & 0xfc;

    if (!cap_off) {
        plogk("virtpci: No PCI capabilities found (not a modern virtio device)\n");
        return -ENODEV;
    }
    while (cap_off) {
        struct vp_cap cap;
        uint32_t      cap_data[4];
        int           i;

        /*
         * Read the full virtio_pci_cap (16 bytes):
         *   dword 0: cap_vndr(1) + cap_next(1) + cap_len(1) + cfg_type(1)
         *   dword 1: bar(1) + padding(3)
         *   dword 2: offset (le32)
         *   dword 3: length (le32)
         */
        for (i = 0; i < 4; i++) {
            reg.offset  = cap_off + i * 4;
            cap_data[i] = read_pci(reg);
        }

        cap.cap_vndr = cap_data[0] & 0xff;
        cap.cap_next = (cap_data[0] >> 8) & 0xff;
        cap.cfg_type = (cap_data[0] >> 24) & 0xff;
        cap.bar      = cap_data[1] & 0xff;
        cap.offset   = cap_data[2];
        cap.length   = cap_data[3];

        if (cap.cap_vndr != 0x09) {
            cap_off = cap.cap_next;
            continue;
        }
        switch (cap.cfg_type) {
            case VIRTIO_PCI_CAP_COMMON_CFG :
                dev->common = vp_map_cap_bar(dev, &cap);
                if (dev->common) {
                    found_common = 1;
                    plogk("virtpci: Common cfg at BAR%u+0x%x (len %u)\n", cap.bar, cap.offset, cap.length);
                }
                break;
            case VIRTIO_PCI_CAP_NOTIFY_CFG : {
                uint32_t ndata;

                /* notify_off_multiplier is at cap_off + 16 */
                reg.offset = cap_off + 16;
                ndata      = read_pci(reg);

                dev->notify_base           = vp_map_cap_bar(dev, &cap);
                dev->notify_off_multiplier = ndata;
                found_notify               = 1;
                plogk("virtpci: Notify cfg at BAR%u+0x%x (mult %u)\n", cap.bar, cap.offset, ndata);
                break;
            }
            case VIRTIO_PCI_CAP_ISR_CFG :
                dev->isr = vp_map_cap_bar(dev, &cap);
                if (dev->isr) {
                    found_isr = 1;
                    plogk("virtpci: Isr cfg at BAR%u+0x%x\n", cap.bar, cap.offset);
                }
                break;
            case VIRTIO_PCI_CAP_DEVICE_CFG :
                dev->device_cfg = vp_map_cap_bar(dev, &cap);
                if (dev->device_cfg) plogk("virtpci: Device cfg at BAR%u+0x%x (len %u)\n", cap.bar, cap.offset, cap.length);
                break;
            case VIRTIO_PCI_CAP_SHARED_MEMORY_CFG : {
                /*
                 * virtio_pci_cap64: the low offset/length dwords follow the
                 * common capability header; the high dwords follow at +16
                 * and +20 when cap_len >= 24.
                 *
                 * Read the BAR base straight from config space.  Probing the
                 * BAR size with get_base_address_register() would write all
                 * ones into the live BAR, and QEMU happily relocates the
                 * memory region to 0xffffffff00000000, which fails KVM
                 * memory-slot registration and kills the VM.
                 */
                uint8_t  shm_id  = (uint8_t)((cap_data[1] >> 8) & 0xff);
                uint8_t  cap_len = (uint8_t)((cap_data[0] >> 16) & 0xff);
                uint64_t shm_off = cap_data[2];
                uint64_t shm_len = cap_data[3];
                uint32_t bar_lo;
                uint64_t bar_phys;

                if (dev->num_shm_regions >= VP_MAX_SHM_REGIONS) break;
                if (cap_len >= 24) {
                    reg.offset = cap_off + 16;
                    shm_off |= (uint64_t)read_pci(reg) << 32;
                    reg.offset = cap_off + 20;
                    shm_len |= (uint64_t)read_pci(reg) << 32;
                }
                if (cap.bar >= 6 || !shm_len) break;

                bar_lo = read_bar_n(dev->pci_dev, cap.bar);
                if (bar_lo == 0xFFFFFFFFU || (bar_lo & 1U)) break;
                bar_phys = bar_lo & ~(uint64_t)0xF;
                if ((bar_lo & 0x6U) == 0x4U) {
                    if (cap.bar + 1 >= 6) break;
                    reg.offset = PCI_CONF_BAR0 + (4 * (cap.bar + 1));
                    bar_phys |= (uint64_t)read_pci(reg) << 32;
                }
                if (!bar_phys) break;
                if (bar_phys > UINT64_MAX - shm_off || bar_phys + shm_off > UINT64_MAX - shm_len) break;

                dev->shm_regions[dev->num_shm_regions].id    = shm_id;
                dev->shm_regions[dev->num_shm_regions].phys  = bar_phys + shm_off;
                dev->shm_regions[dev->num_shm_regions].len   = shm_len;
                dev->shm_regions[dev->num_shm_regions].valid = true;
                dev->num_shm_regions++;
                plogk("virtpci: SHM region id=%u at phys 0x%llx len 0x%llx (BAR%u+0x%llx)\n", shm_id, (unsigned long long)(bar_phys + shm_off), (unsigned long long)shm_len, cap.bar,
                      (unsigned long long)shm_off);
                break;
            }
            default :
                break;
        }
        cap_off = cap.cap_next;
    }
    if (!found_common || !found_notify || !found_isr) {
        plogk("virtpci: Missing required capabilities (common=%d notify=%d isr=%d)\n", found_common, found_notify, found_isr);
        return -ENODEV;
    }

    return 0;
}

/* Write the device status register. */
void vp_set_status(struct vp_device *dev, uint8_t status)
{
    if (dev->common) dev->common->device_status = status;
}

/* Read the device status register. */
uint8_t vp_get_status(struct vp_device *dev)
{
    if (!dev->common) return 0xff;
    return dev->common->device_status;
}

/* Look up a shared memory region by VirtIO SHM id. */
bool vp_get_shm_region(struct vp_device *dev, uint8_t id, uint64_t *phys_out, uint64_t *len_out)
{
    if (!dev) return false;
    for (uint32_t i = 0; i < dev->num_shm_regions && i < VP_MAX_SHM_REGIONS; i++) {
        if (!dev->shm_regions[i].valid || dev->shm_regions[i].id != id) continue;
        if (phys_out) *phys_out = dev->shm_regions[i].phys;
        if (len_out) *len_out = dev->shm_regions[i].len;
        return true;
    }
    return false;
}

/* Reset the device by setting the RESET status and reading it back. */
void vp_reset_device(struct vp_device *dev)
{
    vp_set_status(dev, VIRTIO_STATUS_RESET);

    /* Read back to flush the write */
    vp_get_status(dev);
}

/* Negotiate a feature set with the device and store the result. */
int vp_negotiate_features(struct vp_device *dev, uint64_t guest_features, uint64_t *negotiated)
{
    uint32_t lo, hi;
    if (!dev->common) return -ENODEV;

    /* Device features (must be read in two phases) */
    dev->common->device_feature_select = 0;
    lo                                 = dev->common->device_feature;
    dev->common->device_feature_select = 1;
    hi                                 = dev->common->device_feature;

    plogk("virtpci: Device features: 0x%016llx\n", (((uint64_t)hi << 32) | lo));

    /* Mask with guest-requested features */
    lo &= (uint32_t)(guest_features);
    hi &= (uint32_t)(guest_features >> 32);

    /* Write back driver features */
    dev->common->driver_feature_select = 0;
    dev->common->driver_feature        = lo;
    dev->common->driver_feature_select = 1;
    dev->common->driver_feature        = hi;
    dev->features                      = ((uint64_t)hi << 32) | lo;

    if (negotiated) *negotiated = dev->features;

    plogk("virtpci: Negotiated features: 0x%016llx\n", dev->features);
    return 0;
}

/* Read len bytes from the device configuration space. */
void vp_read_device_config(struct vp_device *dev, void *buf, int offset, int len)
{
    volatile uint8_t *cfg = dev->device_cfg;
    uint8_t          *dst = (uint8_t *)buf;
    int               i;

    if (!cfg) return;
    for (i = 0; i < len; i++) dst[i] = cfg[offset + i];
}

/* Write len bytes into the device configuration space. */
void vp_write_device_config(struct vp_device *dev, const void *buf, int offset, int len)
{
    volatile uint8_t *cfg = dev->device_cfg;
    const uint8_t    *src = (const uint8_t *)buf;
    int               i;

    if (!cfg) return;
    for (i = 0; i < len; i++) cfg[offset + i] = src[i];
}

/* Allocate and initialise a single virtqueue. num must be a power of two. */
int vp_setup_vq(struct vp_device *dev, int index, int num, struct vp_virtqueue *vq)
{
    int                            alloc_size;
    int                            i;
    struct vp_common_cfg volatile *common = dev->common;

    if (!common || index >= common->num_queues) return -EINVAL;

    /* Select the queue */
    common->queue_select = index;

    if (!common->queue_size) {
        plogk("virtpci: Queue %d size is 0\n", index);
        return -ENODEV;
    }
    if (num > common->queue_size) num = common->queue_size;
    if (num & (num - 1)) {
        /* round down to power of two */
        while (num & (num - 1)) num &= num - 1;
    }
    if (num < 2) num = 2;

    /*
     * Write the actual queue size back to the device before configuring
     * the rest of the queue.  VirtIO spec 4.1.4.3.1: "The driver MAY
     * write a smaller value to inform the device that it will use fewer
     * descriptors."  QEMU requires this for correct operation.
     */
    common->queue_size = num;

    memset(vq, 0, sizeof(*vq));
    vq->index            = index;
    vq->num_max          = num;
    vq->num_free         = num;
    vq->free_head        = 0;
    vq->avail_idx_shadow = 0;
    vq->used_idx         = 0;
    vq->lock.lock        = 0;
    vq->vp               = dev;
    vq->notify_off       = common->queue_notify_off;

    /* Allocate descriptor table, available ring, used ring as one block */
    alloc_size = num * sizeof(struct vring_desc) + sizeof(struct vring_avail) + num * sizeof(uint16_t) + sizeof(struct vring_used) + num * sizeof(struct vring_used_elem);

    /* Align to page */
    alloc_size = (alloc_size + 4095) & ~4095;

    vq->queue_page_count = (size_t)alloc_size / PAGE_4K_SIZE;
    vq->queue_phys       = alloc_frames(vq->queue_page_count);
    if (!vq->queue_phys) {
        plogk("virtpci: Failed to allocate queue memory for queue %d\n", index);
        return -ENOMEM;
    }
    vq->queue_mem = phys_to_virt(vq->queue_phys);
    memset(vq->queue_mem, 0, alloc_size);

    vq->desc  = (struct vring_desc *)vq->queue_mem;
    vq->avail = (struct vring_avail *)((uint8_t *)vq->desc + num * sizeof(struct vring_desc));
    vq->used  = (struct vring_used *)((uint8_t *)vq->avail + sizeof(struct vring_avail) + num * sizeof(uint16_t));

    /* Initialize free descriptor list and indirect table tracking */
    vq->free_descs     = malloc((size_t)num * sizeof(uint16_t));
    vq->desc_data      = malloc((size_t)num * sizeof(void *));
    vq->indirect_phys  = calloc((size_t)num, sizeof(uint64_t));
    vq->indirect_pages = calloc((size_t)num, sizeof(size_t));
    vq->use_indirect   = !!(dev->features & (1ULL << VIRTIO_RING_F_INDIRECT_DESC));

    if (!vq->free_descs || !vq->desc_data || !vq->indirect_phys || !vq->indirect_pages) {
        plogk("virtpci: Failed to allocate descriptor lists for queue %d\n", index);
        free(vq->free_descs);
        free(vq->desc_data);
        free(vq->indirect_phys);
        free(vq->indirect_pages);
        free_frames(vq->queue_phys, vq->queue_page_count);
        vq->queue_mem = NULL;
        return -ENOMEM;
    }

    /*
     * Build the initial LIFO free-descriptor chain.
     * free_descs[i] stores the NEXT free descriptor index after i.
     * Allocation pops from free_head, deallocation pushes back:
     *   alloc:  head = free_head; free_head = free_descs[head]; num_free--;
     *   free:   free_descs[head] = free_head; free_head = head;  num_free++;
     *
     * Initial chain: free_head -> 0 -> 1 -> 2 -> ... -> num-1
     */
    for (i = 0; i < num; i++) vq->free_descs[i] = (uint16_t)(i + 1);

    /*
     * The last descriptor has no next - its free_descs entry is never
     * read until it has first been pushed back (which overwrites it).
     */

    /*
     * Program the queue into common config (physical addresses).
     * Write barrier before queue_enable: the device must see the
     * descriptor/avail/used addresses before the enable flag.
     * VirtIO spec 4.1.4.3.1: "The driver MUST write the queue
     * address registers before setting the queue_enable bit."
     */
    common->queue_desc  = vq->queue_phys + (uintptr_t)((uint8_t *)vq->desc - (uint8_t *)vq->queue_mem);
    common->queue_avail = vq->queue_phys + (uintptr_t)((uint8_t *)vq->avail - (uint8_t *)vq->queue_mem);
    common->queue_used  = vq->queue_phys + (uintptr_t)((uint8_t *)vq->used - (uint8_t *)vq->queue_mem);
    compiler_barrier();
    common->queue_enable = 1;

    return 0;
}

/* Tear down a virtqueue and release its memory. */
void vp_del_vq(struct vp_virtqueue *vq)
{
    if (!vq) return;
    if (vq->indirect_phys && vq->indirect_pages) {
        for (int i = 0; i < vq->num_max; i++)
            if (vq->indirect_phys[i] && vq->indirect_pages[i]) free_frames(vq->indirect_phys[i], vq->indirect_pages[i]);
    }
    free(vq->free_descs);
    free(vq->desc_data);
    free(vq->indirect_phys);
    free(vq->indirect_pages);

    if (vq->queue_phys && vq->queue_page_count) free_frames(vq->queue_phys, vq->queue_page_count);
    memset(vq, 0, sizeof(*vq));
}

/* Queue a single descriptor into the available ring. */
int virtqueue_add(struct vp_virtqueue *vq, void *data, int len, int write)
{
    uint16_t head;
    if (!vq || !data || len <= 0) return -EINVAL;

    spin_lock(&vq->lock);
    if (vq->broken) {
        spin_unlock(&vq->lock);
        return -ENODEV;
    }
    if (vq->num_free < 1) {
        spin_unlock(&vq->lock);
        return -ENOSPC;
    }

    head          = vq->free_head;
    vq->free_head = vq->free_descs[head];
    vq->num_free--;

    vq->desc[head].addr  = (uint64_t)(uintptr_t)virt_any_to_phys((uintptr_t)data);
    vq->desc[head].len   = len;
    vq->desc[head].flags = write ? VRING_DESC_F_WRITE : 0;
    vq->desc[head].next  = 0;
    vq->desc_data[head]  = data;

    /* Update avail ring */
    vq->avail->ring[vq->avail_idx_shadow & (vq->num_max - 1)] = head;
    vq->avail_idx_shadow++;

    compiler_barrier();
    vq->avail->idx = vq->avail_idx_shadow;

    spin_unlock(&vq->lock);
    return 0;
}

/* Queue an out descriptor chained to an in descriptor. */
int virtqueue_add_out_in(struct vp_virtqueue *vq, void *out_data, int out_len, void *in_data, int in_len)
{
    uint16_t head, out_desc, in_desc;
    if (!vq || !out_data || !in_data || out_len <= 0 || in_len <= 0) return -EINVAL;

    spin_lock(&vq->lock);
    if (vq->broken) {
        spin_unlock(&vq->lock);
        return -ENODEV;
    }
    if (vq->num_free < 2) {
        spin_unlock(&vq->lock);
        return -ENOSPC;
    }

    head          = vq->free_head;
    out_desc      = head;
    vq->free_head = vq->free_descs[out_desc];
    in_desc       = vq->free_head;
    vq->free_head = vq->free_descs[in_desc];
    vq->num_free -= 2;

    /* out descriptor: driver -> device (device reads) */
    vq->desc[out_desc].addr  = (uint64_t)(uintptr_t)virt_any_to_phys((uintptr_t)out_data);
    vq->desc[out_desc].len   = out_len;
    vq->desc[out_desc].flags = VRING_DESC_F_NEXT;
    vq->desc[out_desc].next  = in_desc;

    /* in descriptor: device -> driver (device writes) */
    vq->desc[in_desc].addr  = (uint64_t)(uintptr_t)virt_any_to_phys((uintptr_t)in_data);
    vq->desc[in_desc].len   = in_len;
    vq->desc[in_desc].flags = VRING_DESC_F_WRITE;
    vq->desc[in_desc].next  = 0;
    vq->desc_data[out_desc] = out_data;
    vq->desc_data[in_desc]  = in_data;

    /* Update avail ring */
    vq->avail->ring[vq->avail_idx_shadow & (vq->num_max - 1)] = head;
    vq->avail_idx_shadow++;

    compiler_barrier();
    vq->avail->idx = vq->avail_idx_shadow;

    spin_unlock(&vq->lock);
    return 0;
}

/* Add a chain of segments to a virtqueue; out segments must precede in segments. */
int virtqueue_add_chain(struct vp_virtqueue *vq, void *cookie, const struct vp_virtq_seg *segs, int count)
{
    uint16_t head = 0;
    uint16_t prev = 0;

    if (!vq || !segs || count < 1) return -EINVAL;

    /* Validate everything before a single descriptor is consumed. */
    for (int i = 0; i < count; i++) {
        if (!segs[i].data || segs[i].len == 0) return -EINVAL;
    }

    spin_lock(&vq->lock);

    if (vq->broken) {
        spin_unlock(&vq->lock);
        return -ENODEV;
    }
    if (vq->num_free < count) {
        spin_unlock(&vq->lock);
        return -ENOSPC;
    }
    for (int i = 0; i < count; i++) {
        uint16_t id = vq->free_head;

        vq->free_head = vq->free_descs[id];
        vq->num_free--;
        vq->desc[id].addr  = (uint64_t)(uintptr_t)virt_any_to_phys((uintptr_t)segs[i].data);
        vq->desc[id].len   = segs[i].len;
        vq->desc[id].flags = segs[i].write ? VRING_DESC_F_WRITE : 0;
        vq->desc[id].next  = 0;
        vq->desc_data[id]  = segs[i].data;

        if (i == 0) {
            head = id;
        } else {
            vq->desc[prev].flags |= VRING_DESC_F_NEXT;
            vq->desc[prev].next = id;
        }
        prev = id;
    }

    /* The chain head carries the caller's cookie for virtqueue_get_buf(). */
    vq->desc_data[head] = cookie ? cookie : segs[0].data;

    /* Update avail ring */
    vq->avail->ring[vq->avail_idx_shadow & (vq->num_max - 1)] = head;
    vq->avail_idx_shadow++;

    compiler_barrier();
    vq->avail->idx = vq->avail_idx_shadow;

    spin_unlock(&vq->lock);
    return 0;
}

/* Fill a descriptor entry array from (out_sgs, in_sgs). */
static void vp_fill_sg_descs(struct vring_desc *desc, uint16_t *next_ids, const struct vp_sg_entry *out_sgs, uint32_t out_num, const struct vp_sg_entry *in_sgs, uint32_t in_num)
{
    uint32_t total = out_num + in_num;
    for (uint32_t i = 0; i < total; i++) {
        const struct vp_sg_entry *sg = (i < out_num) ? &out_sgs[i] : &in_sgs[i - out_num];
        uint32_t                  id = next_ids ? next_ids[i] : i;
        desc[id].addr                = sg->phys;
        desc[id].len                 = sg->len;
        desc[id].flags               = (i >= out_num) ? VRING_DESC_F_WRITE : 0;
        if (i + 1 < total) {
            desc[id].flags |= VRING_DESC_F_NEXT;
            desc[id].next = next_ids ? next_ids[i + 1] : (uint16_t)(i + 1);
        } else {
            desc[id].next = 0;
        }
    }
}

/* Add physical scatter-gather segments (using indirect descriptor tables when beneficial). */
int virtqueue_add_sgs(struct vp_virtqueue *vq, const struct vp_sg_entry *out_sgs, uint32_t out_num, const struct vp_sg_entry *in_sgs, uint32_t in_num, void *cookie)
{
    if (!vq) return -EINVAL;
    uint32_t total = out_num + in_num;
    if (!total || total > UINT16_MAX) return -EINVAL;
    if ((out_num && !out_sgs) || (in_num && !in_sgs)) return -EINVAL;

    for (uint32_t i = 0; i < out_num; i++)
        if (!out_sgs[i].phys || !out_sgs[i].len) return -EINVAL;
    for (uint32_t i = 0; i < in_num; i++)
        if (!in_sgs[i].phys || !in_sgs[i].len) return -EINVAL;

    /* Try indirect path immediately when long chain or device prefers indirect. */
    bool try_indirect = vq->use_indirect && total > 4;

retry_indirect:;
    uint64_t ind_phys  = 0;
    size_t   ind_pages = 0;
    if (try_indirect) {
        size_t ind_bytes = (size_t)total * sizeof(struct vring_desc);
        ind_pages        = ALIGN_UP(ind_bytes, PAGE_4K_SIZE) / PAGE_4K_SIZE;
        ind_phys         = alloc_frames(ind_pages);
        if (!ind_phys) return -ENOMEM;
        struct vring_desc *ind = phys_to_virt(ind_phys);
        memset(ind, 0, ind_pages * PAGE_4K_SIZE);
        vp_fill_sg_descs(ind, NULL, out_sgs, out_num, in_sgs, in_num);
        dma_write_barrier();
    }

    spin_lock(&vq->lock);
    if (vq->broken) {
        spin_unlock(&vq->lock);
        if (ind_phys) free_frames(ind_phys, ind_pages);
        return -ENODEV;
    }

    if (!try_indirect && vq->num_free < (int)total) {
        bool fallback = vq->use_indirect && total > 1 && vq->num_free >= 1;
        spin_unlock(&vq->lock);
        if (fallback) {
            try_indirect = true;
            goto retry_indirect;
        }
        return -ENOSPC;
    }

    uint16_t head;
    if (try_indirect) {
        if (vq->num_free < 1) {
            spin_unlock(&vq->lock);
            free_frames(ind_phys, ind_pages);
            return -ENOSPC;
        }
        head          = vq->free_head;
        vq->free_head = vq->free_descs[head];
        vq->num_free--;
        vq->desc[head].addr      = ind_phys;
        vq->desc[head].len       = total * (uint32_t)sizeof(struct vring_desc);
        vq->desc[head].flags     = VRING_DESC_F_INDIRECT;
        vq->desc[head].next      = 0;
        vq->desc_data[head]      = cookie;
        vq->indirect_phys[head]  = ind_phys;
        vq->indirect_pages[head] = ind_pages;
    } else {
        uint16_t  stack_ids[16];
        uint16_t *ids = (total <= 16) ? stack_ids : malloc(total * sizeof(uint16_t));
        if (!ids) {
            spin_unlock(&vq->lock);
            return -ENOMEM;
        }
        for (uint32_t i = 0; i < total; i++) {
            uint16_t id   = vq->free_head;
            vq->free_head = vq->free_descs[id];
            vq->num_free--;
            ids[i]            = id;
            vq->desc_data[id] = NULL;
        }
        head = ids[0];
        vp_fill_sg_descs(vq->desc, ids, out_sgs, out_num, in_sgs, in_num);
        vq->desc_data[head] = cookie;
        if (ids != stack_ids) free(ids);
    }

    vq->avail->ring[vq->avail_idx_shadow & (vq->num_max - 1)] = head;
    vq->avail_idx_shadow++;

    compiler_barrier();
    vq->avail->idx = vq->avail_idx_shadow;

    spin_unlock(&vq->lock);
    return 0;
}

/* Query remaining free descriptors in @vq. */
int virtqueue_num_free(struct vp_virtqueue *vq)
{
    if (!vq) return 0;
    spin_lock(&vq->lock);
    int n = vq->num_free;
    spin_unlock(&vq->lock);
    return n;
}

/* Lockless peek for pending used entries on @vq. */
bool virtqueue_has_used(struct vp_virtqueue *vq)
{
    if (!vq || !vq->used) return false;
    compiler_barrier();
    return vq->used_idx != vq->used->idx;
}

/* Pop a used buffer from the used ring, releasing its descriptors. */
void *virtqueue_get_buf(struct vp_virtqueue *vq, uint32_t *len)
{
    void    *data;
    uint16_t head;
    uint16_t idx;
    uint64_t ind_phys  = 0;
    size_t   ind_pages = 0;

    spin_lock(&vq->lock);

    idx = vq->used->idx;
    if (vq->used_idx == idx) {
        spin_unlock(&vq->lock);
        return NULL;
    }

    uint32_t used_head = vq->used->ring[vq->used_idx & (vq->num_max - 1)].id;
    if (len) *len = vq->used->ring[vq->used_idx & (vq->num_max - 1)].len;
    vq->used_idx++;

    if (used_head >= (uint32_t)vq->num_max) {
        spin_unlock(&vq->lock);
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("virtpci: Queue %d returned invalid descriptor id %u\n", vq->index, used_head);
        return NULL;
    }
    head = (uint16_t)used_head;
    data = vq->desc_data[head];
    if (vq->indirect_phys && vq->indirect_pages) {
        ind_phys                 = vq->indirect_phys[head];
        ind_pages                = vq->indirect_pages[head];
        vq->indirect_phys[head]  = 0;
        vq->indirect_pages[head] = 0;
    }

    /* Put descriptors back on free list */
    uint16_t current = head;
    for (int released = 0; released < vq->num_max; released++) {
        uint16_t flags          = vq->desc[current].flags;
        uint16_t next           = vq->desc[current].next;
        vq->free_descs[current] = vq->free_head;
        vq->free_head           = current;
        vq->num_free++;
        vq->desc_data[current] = NULL;
        if ((flags & VRING_DESC_F_INDIRECT) || !(flags & VRING_DESC_F_NEXT)) break;
        if (next >= (uint16_t)vq->num_max) {
            static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
            if (ratelimit_allow(&ratelimit)) plogk("virtpci: Queue %d descriptor %u has invalid next id %u\n", vq->index, current, next);
            break;
        }
        current = next;
    }

    spin_unlock(&vq->lock);
    if (ind_phys && ind_pages) free_frames(ind_phys, ind_pages);
    return data;
}

/* Write barrier for virtio MMIO doorbell writes. */
static void virtio_wmb(void)
{ dma_write_barrier(); }

/* Ring the notification doorbell so the device processes the queue. */
void virtqueue_kick(struct vp_virtqueue *vq)
{
    struct vp_device *vp = vq->vp;
    uint32_t          off;

    if (!vp || !vp->notify_base) return;
    off = vq->notify_off * vp->notify_off_multiplier;

    /*
     * VirtIO spec 4.1.4.4: A write barrier is required before the MMIO
     * doorbell write to ensure descriptor/avail writes are visible to the
     * device. A second barrier after ensures the store reaches the fabric
     * before the driver starts polling the used ring.
     */
    virtio_wmb();
    mmio_write16((volatile void *)((uintptr_t)vp->notify_base + off), (uint16_t)vq->index);
    virtio_wmb();
}

/* Re-enable completion callbacks, returning 1 if one is already pending. */
int virtqueue_enable_cb(struct vp_virtqueue *vq)
{
    vq->avail->flags &= ~((volatile uint16_t)VRING_AVAIL_F_NO_INTERRUPT);
    compiler_barrier();
    return (vq->used->idx != vq->used_idx);
}

/* Disable completion callbacks on @vq. */
void virtqueue_disable_cb(struct vp_virtqueue *vq)
{
    if (!vq || !vq->avail) return;
    vq->avail->flags |= (volatile uint16_t)VRING_AVAIL_F_NO_INTERRUPT;
    compiler_barrier();
}

/* Locate a virtio PCI device, map its capabilities and reset it. */
int vp_find_device(uint16_t vendor_id, uint16_t device_id, struct vp_device *dev)
{
    pci_device_cache_t  *cache;
    pci_device_request_t req;
    int                  ret;

    memset(dev, 0, sizeof(*dev));

    req.vendor_id = vendor_id;
    req.device_id = device_id;

    /*
     * PCI discovery is completed by pci_init() before any VirtIO driver is probed.
     * A miss therefore means that this device is not present.
     *
     * Do not rescan here: pci_flush_devices_cache() frees and replaces the cache
     * behind every pointer already retained by PCI sysfs and other drivers, so an
     * ordinary probe miss would turn every /sys/bus/pci uevent into a
     * use-after-free.
     */
    cache = pci_found_device_cache(NULL, req);
    if (!cache) return -ENODEV;

    dev->pci_dev   = cache;
    dev->vendor_id = vendor_id;
    dev->device_id = device_id;

    plogk("virtpci: Found device %04x:%04x at %04x:%02x:%02x.%01x\n", vendor_id, device_id, cache->device->domain, cache->device->bus, cache->device->slot, cache->device->func);

    /* Scan capabilities */
    ret = vp_scan_caps(dev);
    if (ret) return ret;

    /* Reset device */
    vp_reset_device(dev);

    return 0;
}

/* Advertise ACKNOWLEDGE and DRIVER status to the device. */
int vp_setup_device(struct vp_device *dev)
{
    /* Set ACKNOWLEDGE + DRIVER status */
    vp_set_status(dev, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    return 0;
}

/* Reset the device and drop all capability mappings. */
void vp_release_device(struct vp_device *dev)
{
    if (!dev) return;

    vp_reset_device(dev);
    dev->common      = NULL;
    dev->isr         = NULL;
    dev->device_cfg  = NULL;
    dev->notify_base = NULL;
    dev->pci_dev     = NULL;
}

#endif
