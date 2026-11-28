/*
 *
 *      virtpci.h
 *      VirtIO PCI transport layer header
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_VIRTPCI_H_
#define INCLUDE_VIRTPCI_H_

#include <drivers/bus/pci.h>
#include <libs/std/stdbool.h>
#include <sync/spin_lock.h>

/* VirtIO standard PCI vendor / device IDs */

#define PCI_VENDOR_ID_REDHAT      0x1af4
#define PCI_DEVICE_ID_VIRTIO_BASE 0x1000
#define PCI_DEVICE_ID_VIRTIO_GPU  0x1050

/* Non-transitional (modern-only) and transitional sound device IDs */
#define PCI_DEVICE_ID_VIRTIO_SOUND        0x1059
#define PCI_DEVICE_ID_VIRTIO_SOUND_LEGACY 0x1019

/* Negotiated feature bits (virtio spec section 6) */
#define VIRTIO_RING_F_INDIRECT_DESC 28
#define VIRTIO_F_VERSION_1          32

#define VRING_AVAIL_F_NO_INTERRUPT 1

/* VirtIO PCI capability types (PCI SIG vendor-defined) */

#define VIRTIO_PCI_CAP_COMMON_CFG        1
#define VIRTIO_PCI_CAP_NOTIFY_CFG        2
#define VIRTIO_PCI_CAP_ISR_CFG           3
#define VIRTIO_PCI_CAP_DEVICE_CFG        4
#define VIRTIO_PCI_CAP_PCI_CFG           5
#define VIRTIO_PCI_CAP_SHARED_MEMORY_CFG 8
#define VIRTIO_PCI_CAP_ADMIN_CFG         9

/* Maximum number of shared memory regions tracked per device */

#define VP_MAX_SHM_REGIONS 4

/* One PCI shared memory region (virtio_pci_cap64) */

struct vp_shm_region {
        uint8_t  id;
        uint64_t phys;
        uint64_t len;
        bool     valid;
};

/* Device status flags (written to common->device_status) */

#define VIRTIO_STATUS_RESET       0
#define VIRTIO_STATUS_ACKNOWLEDGE (1 << 0)
#define VIRTIO_STATUS_DRIVER      (1 << 1)
#define VIRTIO_STATUS_DRIVER_OK   (1 << 2)
#define VIRTIO_STATUS_FEATURES_OK (1 << 3)
#define VIRTIO_STATUS_NEEDS_RESET (1 << 6)
#define VIRTIO_STATUS_FAILED      (1 << 7)

/* Virtqueue descriptor flags */

#define VRING_DESC_F_NEXT     1
#define VRING_DESC_F_WRITE    2
#define VRING_DESC_F_INDIRECT 4

/* VirtIO PCI capability header (at BAR + offset, 8 bytes) */
struct vp_cap {
        uint8_t  cap_vndr;
        uint8_t  cap_next;
        uint8_t  cfg_type;
        uint8_t  bar;
        uint32_t offset;
        uint32_t length;
} __attribute__((packed));

/* Common configuration structure (MMIO view, at common->offset) */

struct vp_common_cfg {
        volatile uint32_t device_feature_select;
        volatile uint32_t device_feature;
        volatile uint32_t driver_feature_select;
        volatile uint32_t driver_feature;
        volatile uint16_t msix_config;
        volatile uint16_t num_queues;
        volatile uint8_t  device_status;
        volatile uint8_t  config_generation;
        volatile uint16_t queue_select;
        volatile uint16_t queue_size;
        volatile uint16_t queue_msix_vector;
        volatile uint16_t queue_enable;
        volatile uint16_t queue_notify_off;
        volatile uint64_t queue_desc;
        volatile uint64_t queue_avail;
        volatile uint64_t queue_used;
};

/* Virtqueue ring structures (16-byte descriptor) */

struct vring_desc {
        uint64_t addr;
        uint32_t len;
        uint16_t flags;
        uint16_t next;
};

struct vring_avail {
        volatile uint16_t flags;
        volatile uint16_t idx;
        volatile uint16_t ring[];
};

struct vring_used_elem {
        uint32_t id;
        uint32_t len;
};

struct vring_used {
        volatile uint16_t      flags;
        volatile uint16_t      idx;
        struct vring_used_elem ring[];
};

/* Virtqueue instance */

struct vp_virtqueue {
        int        index;
        int        num_max;
        int        num_free;
        uint16_t   free_head;
        uint16_t   avail_idx_shadow;
        uint16_t   used_idx;
        spinlock_t lock;
        bool       broken;
        bool       use_indirect;

        struct vring_desc  *desc;
        struct vring_avail *avail;
        struct vring_used  *used;
        void               *queue_mem;
        uint64_t            queue_phys;
        size_t              queue_page_count;

        uint16_t *free_descs;
        void    **desc_data;
        uint64_t *indirect_phys;
        size_t   *indirect_pages;

        struct vp_device *vp;
        uint16_t          notify_off;
};

/* VirtIO PCI device instance */

struct vp_device {
        pci_device_cache_t *pci_dev;
        uint32_t            vendor_id;
        uint32_t            device_id;

        /* MMIO pointers (identity-mapped virtual addresses) */
        struct vp_common_cfg volatile *common;
        volatile uint8_t              *isr;
        volatile uint8_t              *device_cfg;
        volatile uint32_t             *notify_base;
        uint32_t                       notify_off_multiplier;

        /* Negotiated features */
        uint64_t features;

        /* Virtqueues */
        struct vp_virtqueue *vqs;
        int                  num_vqs;

        /* Shared memory BAR regions (host-visible blobs) */
        struct vp_shm_region shm_regions[VP_MAX_SHM_REGIONS];
        uint32_t             num_shm_regions;

        /* Private data for subclass drivers */
        void *private_data;
};

/* One physical scatter-gather DMA segment. */
struct vp_sg_entry {
        uint64_t phys;
        uint32_t len;
};

/* One segment of a chained request; outgoing segments precede incoming segments */
struct vp_virtq_seg {
        void    *data;
        uint32_t len;
        int      write; // 0: driver -> device, 1: device -> driver
};

/* Find a VirtIO PCI device by vendor/device ID and fill in dev */
int vp_find_device(uint16_t vendor_id, uint16_t device_id, struct vp_device *dev);

/* Release all resources held by a device */
void vp_release_device(struct vp_device *dev);

/* Reset the device (clear status and re-initialize) */
void vp_reset_device(struct vp_device *dev);

/* Map the transport capabilities and set up the device for use */
int vp_setup_device(struct vp_device *dev);

/* Negotiate guest and device feature sets, returning the agreed mask */
int vp_negotiate_features(struct vp_device *dev, uint64_t guest_features, uint64_t *negotiated);

/* Write the device status register */
void vp_set_status(struct vp_device *dev, uint8_t status);

/* Read the device status register */
uint8_t vp_get_status(struct vp_device *dev);

/* Look up a shared memory region by VirtIO SHM id (e.g. VIRTIO_GPU_SHM_ID_HOST_VISIBLE) */
bool vp_get_shm_region(struct vp_device *dev, uint8_t id, uint64_t *phys_out, uint64_t *len_out);

/* Set up a virtqueue of `num` descriptors at the given index */
int vp_setup_vq(struct vp_device *dev, int index, int num, struct vp_virtqueue *vq);

/* Tear down a virtqueue previously set up with vp_setup_vq */
void vp_del_vq(struct vp_virtqueue *vq);

/* Read `len` bytes of device configuration space */
void vp_read_device_config(struct vp_device *dev, void *buf, int offset, int len);

/* Write `len` bytes of device configuration space */
void vp_write_device_config(struct vp_device *dev, const void *buf, int offset, int len);

/* Add a single buffer to a virtqueue */
int virtqueue_add(struct vp_virtqueue *vq, void *data, int len, int write);

/* Add an out-only buffer followed by an in-only buffer to a virtqueue */
int virtqueue_add_out_in(struct vp_virtqueue *vq, void *out_data, int out_len, void *in_data, int in_len);

/* Add a chain of segments to a virtqueue; cookie is returned by virtqueue_get_buf(), or segs[0].data when NULL. */
int virtqueue_add_chain(struct vp_virtqueue *vq, void *cookie, const struct vp_virtq_seg *segs, int count);

/* Add physical scatter-gather segments (using indirect descriptors when beneficial/needed). */
int virtqueue_add_sgs(struct vp_virtqueue *vq, const struct vp_sg_entry *out_sgs, uint32_t out_num, const struct vp_sg_entry *in_sgs, uint32_t in_num, void *cookie);

/* Query free descriptor count / pending used ring state cleanly. */
int  virtqueue_num_free(struct vp_virtqueue *vq);
bool virtqueue_has_used(struct vp_virtqueue *vq);

/* Pop a used buffer from a virtqueue, returning its data and length */
void *virtqueue_get_buf(struct vp_virtqueue *vq, uint32_t *len);

/* Kick the device to process queued buffers */
void virtqueue_kick(struct vp_virtqueue *vq);

/* Enable / disable the interrupt callback for a virtqueue */
int  virtqueue_enable_cb(struct vp_virtqueue *vq);
void virtqueue_disable_cb(struct vp_virtqueue *vq);

#endif // INCLUDE_VIRTPCI_H_
