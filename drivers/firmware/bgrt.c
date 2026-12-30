/*
 *
 *      bgrt.c
 *      Boot graphics resource table
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/firmware/bgrt.h>
#include <kernel/debug/printk.h>
#include <libs/gfx/bmp.h>
#include <mem/hhdm.h>

static bgrt_t *bgrt_table;
static void   *bgrt_image_ptr;

/* Initialize BGRT */
void bgrt_init(bgrt_t *bgrt)
{
    if (bgrt->header.length < sizeof(bgrt_t)) {
        plogk("bgrt: Truncated BGRT table (length %u)\n", bgrt->header.length);
        return;
    }

    bgrt_table = bgrt;
    if (bgrt->status & BGRT_STATUS_IMAGE_VALID) {
        if (bgrt->image_type != BGRT_IMAGE_TYPE_BITMAP) {
            plogk("bgrt: Unsupported image type %u\n", bgrt->image_type);
        } else if (bgrt->image_address) {
            bgrt_image_ptr = phys_to_virt(bgrt->image_address);
        }
    }

    plogk("bgrt: Version %u, status 0x%02x, image %p\n", bgrt->version, bgrt->status, bgrt_image_ptr);
    if (bgrt_image_ptr) {
        bmp_t *bmp = (bmp_t *)bgrt_image_ptr;
        plogk("bgrt: Image %ux%u %ubpp\n", bmp->frame_width, bmp->frame_height, bmp->bits_per_pixel);
    }
}

/* Get the BGRT structure */
bgrt_t *get_acpi_bgrt(void)
{
    return bgrt_table;
}

/* Whether the firmware boot image is valid */
int bgrt_image_valid(void)
{
    return bgrt_table && bgrt_image_ptr != 0;
}

/* Get the firmware boot image virtual address */
void *bgrt_image(void)
{
    return bgrt_image_ptr;
}

/* Minimal early lookup of the firmware boot image */
int bgrt_peek_image(bgrt_image_t *info)
{
    bgrt_t *bgrt = (bgrt_t *)find_table("BGRT");
    if (!bgrt || bgrt->header.length < sizeof(bgrt_t)) return 0;
    if (!(bgrt->status & BGRT_STATUS_IMAGE_VALID) || bgrt->image_type != BGRT_IMAGE_TYPE_BITMAP || !bgrt->image_address) return 0;

    bmp_t *bmp = (bmp_t *)phys_to_virt(bgrt->image_address);
    if (!bmp_image_valid(bmp)) return 0;

    info->image  = bmp;
    info->width  = bmp->frame_width;
    info->height = bmp->frame_height;
    return 1;
}
