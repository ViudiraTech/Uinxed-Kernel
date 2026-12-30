/*
 *
 *      bgrt.h
 *      Boot graphics resource table header file
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_BGRT_H_
#define INCLUDE_BGRT_H_

#include <drivers/firmware/acpi.h>

/* BGRT status bits and image types */
#define BGRT_STATUS_IMAGE_VALID (1U << 0)
#define BGRT_IMAGE_TYPE_BITMAP  0

typedef struct {
        acpi_sdt_header_t header;
        uint16_t          version;
        uint8_t           status;
        uint8_t           image_type;
        uint64_t          image_address;
        uint32_t          image_offset_x;
        uint32_t          image_offset_y;
} __attribute__((packed)) bgrt_t;

typedef struct {
        void    *image;
        uint32_t width;
        uint32_t height;
} bgrt_image_t;

/* Initialize BGRT */
void bgrt_init(bgrt_t *bgrt);

/* Get the BGRT structure */
bgrt_t *get_acpi_bgrt(void);

/* Whether the firmware boot image is valid */
int bgrt_image_valid(void);

/* Get the firmware boot image virtual address */
void *bgrt_image(void);

/* Minimal early lookup of the firmware boot image */
int bgrt_peek_image(bgrt_image_t *info);

#endif // INCLUDE_BGRT_H_
