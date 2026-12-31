/*
 *
 *      agp.h
 *      Accelerated Graphics Port bus driver header file
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_AGP_H_
#define INCLUDE_AGP_H_

#include <drivers/bus/pci/pci.h>

/* Normalized rate bits double as speed multipliers in a negotiated mode. */
#define AGP_RATE_1X  1u
#define AGP_RATE_2X  2u
#define AGP_RATE_4X  4u
#define AGP_RATE_8X  8u
#define AGP_RATE_ALL 15u

#define AGP_PAGE_SIZE   4096u
#define AGP_OFFSET_AUTO (~(uint64_t)0)

/* AGP device roles. */
typedef enum {
    AGP_OTHER,
    AGP_TARGET, // Host or PCI bridge providing the shared request queue
    AGP_MASTER, // Device issuing requests through a target
} agp_role_t;

/* Immutable after boot. The PCI cache owns pci. */
typedef struct agp_device {
        pci_device_cache_t      *pci;
        const struct agp_device *next;
        agp_role_t               role;
        uint32_t                 status;     // STATUS snapshot at discovery
        uint8_t                  capability; // Byte offset in PCI configuration space
        uint8_t                  major;
        uint8_t                  minor;
        uint8_t                  mode3; // Clear in legacy mode, including on AGP 3.x devices
        uint8_t                  rates; // Supported AGP_RATE_* bits in the selected mode
} agp_device_t;

/* Caller-supplied limits for link negotiation. */
typedef struct {
        uint8_t  rates;       // Bitwise union of allowed AGP_RATE_* values
        uint8_t  sideband;    // Request sideband addressing (mandatory in AGP 3 mode)
        uint8_t  fast_write;  // Request fast writes when supported above 1x
        uint16_t queue_limit; // 0 uses the common maximum
} agp_policy_t;

/* Negotiation result. The queue depth is a count and the rate is a single AGP_RATE_* bit. */
typedef struct {
        uint32_t command;
        uint16_t queue_depth;
        uint8_t  rate;
        uint8_t  mode3;
        uint8_t  sideband;
        uint8_t  fast_write;
} agp_mode_t;

/* Masters share the target request queue. */
typedef struct {
        const agp_device_t *master;
        uint8_t             bandwidth; // Zero for async, otherwise in AGP 3.5 NISTAT.MaxBW units.
        agp_mode_t          mode;
        uint8_t             transactions;
        uint8_t             payload;
} agp_request_t;

/* Keep the driver and its name valid until unregister succeeds. */
typedef struct {
        const char *name;

        /* Callbacks run without a spinlock. */
        int (*match)(const agp_device_t *device);
        int (*probe)(const agp_device_t *device, void **data);
        int (*remove)(const agp_device_t *device, void *data); // May refuse detachment.
        int (*suspend)(const agp_device_t *device, void *data);
        int (*resume)(const agp_device_t *device, void *data);
} agp_driver_t;

/* Updates must sync caches and TLBs on success and preserve mappings on failure. */
typedef struct {
        uint64_t base;
        uint64_t size;
        uint64_t dma_mask;
        void    *context;
        int (*update)(void *context, uint64_t first, const uint64_t *pages, size_t count); // NULL pages unmap the range.
} agp_aperture_t;

/* Enumerate AGP capabilities after PCI discovery. */
void agp_init(void);

/* Return the list of AGP devices discovered at boot. */
const agp_device_t *agp_devices(void);

/* Return a static role name ("master", "target" or "other"). */
const char *agp_role_name(agp_role_t role);

/* Look up an AGP device by its PCI cache entry. */
const agp_device_t *agp_find(const pci_device_cache_t *pci);

/* Find the upstream AGP bridge for a bus master. */
const agp_device_t *agp_find_target(const agp_device_t *master);

/* Select a common transfer rate and queue depth without programming the link. */
int agp_negotiate(const agp_device_t *target, const agp_device_t *master, const agp_policy_t *policy, agp_mode_t *mode);

/* Quiesce DMA before changing the link. */
int agp_enable(const agp_device_t *target, const agp_device_t *master, const agp_policy_t *policy, agp_mode_t *mode);

/* Disable a single AGP master. */
int agp_disable(const agp_device_t *target, const agp_device_t *master);

/* Read the current AGP command register. */
int agp_read_command(const agp_device_t *device, uint32_t *command);

/* Negotiate and enable all masters sharing a target. */
int agp_enable_group(const agp_device_t *target, agp_request_t *requests, size_t count, const agp_policy_t *policy);

/* Disable all masters sharing a target. */
int agp_disable_group(const agp_device_t *target);

/* Register a driver and probe matching devices. */
int agp_register_driver(const agp_driver_t *driver);

/* Detach bound devices before removing the driver. */
int agp_unregister_driver(const agp_driver_t *driver);

/* Copy the name of the driver bound to a device. */
int agp_driver_name(const agp_device_t *device, char *buf, size_t size);

/* Retry driver matching for unbound devices. */
int agp_reprobe(void);

/* Suspend the bus and its bound devices. */
int agp_suspend(void);

/* Resume the bus and its bound devices. */
int agp_resume(void);

/* Read the aperture bounds from the AGP target. */
int agp_read_aperture(const agp_device_t *target, uint64_t *base, uint64_t *size);

/* Register the target's aperture and page table operations. */
int agp_aperture_register(const agp_device_t *target, const agp_aperture_t *aperture);

/* Remove an aperture after all mappings have been released. */
int agp_aperture_unregister(const agp_device_t *target);

/* Return the aperture bounds and available space in bytes. */
int agp_aperture_info(const agp_device_t *target, uint64_t *base, uint64_t *size, uint64_t *free_bytes);

/* Map physical pages into a contiguous range of bus addresses. */
int agp_bind_pages(const agp_device_t *target, uint64_t offset, const uint64_t *pages, size_t count, uint64_t *bus_address);

/* Remove a complete mapping by bus address and page count. */
int agp_unbind_pages(const agp_device_t *target, uint64_t bus_address, size_t count);

#endif // INCLUDE_AGP_H_
