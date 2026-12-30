/*
 *
 *      agp_internal.h
 *      AGP bus private data and interfaces
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_AGP_INTERNAL_H_
#define INCLUDE_AGP_INTERNAL_H_

#include <drivers/bus/agp/agp.h>

/* AGP capability offsets and register fields. */
#define AGP_BRIDGE_CAP_ID  0x0e
#define AGP_CAP_ID         0x02
#define AGP_STATUS_OFFSET  4
#define AGP_COMMAND_OFFSET 8
#define AGP_MODE3          (1u << 3)
#define AGP_FAST_WRITE     (1u << 4)
#define AGP_ENABLE         (1u << 8)
#define AGP_SBA            (1u << 9)
#define AGP_CAL            (7u << 10)
#define AGP_ARQSZ          (7u << 13)
#define AGP_QUEUE          (255u << 24)

#define AGP_NI_STATUS   0x0c
#define AGP_NI_COMMAND  0x20
#define AGP_ISO_SUPPORT (1u << 17)

#define AGP_PAGE_MASK (AGP_PAGE_SIZE - 1u)

/* AGP registration structure. */
typedef struct agp_registration {
        const agp_driver_t      *driver;
        struct agp_registration *next;
} agp_registration_t;

/* AGP mapping structure. */
typedef struct agp_mapping {
        struct agp_mapping *next;
        uint64_t            offset;
        size_t              count;
        uint64_t            pages[];
} agp_mapping_t;

/* AGP endpoint private data. */
typedef struct agp_endpoint {
        agp_device_t         info;
        struct agp_endpoint *peer;
        struct agp_endpoint *sibling;
        uint32_t             saved;
        uint32_t             active;
        uint16_t             ni_saved;
        uint16_t             ni_active;
        int                  iso;
        int                  ready;
        int                  paused;
        int                  command_dirty;
        int                  ni_dirty;
        const agp_driver_t  *driver;
        void                *data;
        int                  suspended;
        int                  replay;
        agp_aperture_t       aperture;
        agp_mapping_t       *maps;
        unsigned char        busy;
} agp_endpoint_t;

/* Return the private endpoint for a registered AGP device. */
agp_endpoint_t *agp_endpoint(const agp_device_t *dev);

/* Pause active links while retaining their negotiated settings. */
int agp_pause_links(void);

/* Restore the links paused during suspend. */
int agp_restore_links(void);

/* Rebuild the target page table after resume. */
int agp_replay_maps(agp_endpoint_t *ep);

/* Check whether the AGP bus is frozen. */
int agp_is_frozen(void);

#endif // INCLUDE_AGP_INTERNAL_H_
