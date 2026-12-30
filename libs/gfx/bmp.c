/*
 *
 *      bmp.c
 *      Bitmap image
 *
 *      2025/6/22 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/fbdev/video.h>
#include <libs/gfx/bmp.h>
#include <libs/util/overflow.h>

/* Validate a 24-bit bitmap and compute its row stride and pixel data pointer */
static int bmp_prepare(bmp_t *bmp, uint32_t *row_bytes_out, uint8_t **data_out)
{
    if (bmp->magic != 0x4d42 || bmp->bits_per_pixel != 24) return 0;
    if (bmp->frame_width == 0 || bmp->frame_height == 0 || bmp->frame_width > 10000 || bmp->frame_height > 10000) return 0;
    if (bmp->bmp_data_offset >= bmp->file_size) return 0;
    uint32_t w3;

    if (mul_overflow(bmp->frame_width, (uint32_t)3, &w3)) return 0;
    uint32_t row_bytes;

    if (add_overflow(w3, (uint32_t)3, &row_bytes)) return 0;
    row_bytes &= ~3u;

    if (row_bytes == 0) return 0;
    uint64_t total;

    if (mul_overflow((uint64_t)row_bytes, bmp->frame_height, &total)) return 0;
    if (bmp->bmp_data_offset + total > bmp->file_size) return 0;

    *row_bytes_out = row_bytes;
    *data_out      = (uint8_t *)bmp + bmp->bmp_data_offset;
    return 1;
}

/* Whether a bitmap image is a supported 24-bit bitmap */
int bmp_image_valid(bmp_t *bmp)
{
    uint32_t row_bytes;
    uint8_t *data;

    return bmp_prepare(bmp, &row_bytes, &data);
}

/* Parse bitmap images and draw them to the screen */
void bmp_analysis(bmp_t *bmp, uint32_t offset_x, uint32_t offset_y, int enable_transparency, uint32_t target_height)
{
    uint32_t row_bytes;
    uint8_t *data;

    if (!bmp_prepare(bmp, &row_bytes, &data)) return;

    uint32_t dst_height = target_height ? target_height : bmp->frame_height;
    uint32_t dst_width  = target_height ? (uint32_t)(((uint64_t)bmp->frame_width * target_height) / bmp->frame_height) : bmp->frame_width;
    if (dst_width == 0) return;

    for (uint32_t y = 0; y < dst_height; y++) {
        uint32_t src_y = target_height ? (uint32_t)(((uint64_t)(dst_height - 1 - y) * bmp->frame_height) / dst_height) : bmp->frame_height - 1 - y;
        for (uint32_t x = 0; x < dst_width; x++) {
            uint32_t src_x = target_height ? (uint32_t)(((uint64_t)x * bmp->frame_width) / dst_width) : x;
            uint8_t *pixel = data + ((size_t)src_y * row_bytes) + ((size_t)src_x * 3);
            uint8_t  b     = pixel[0];
            uint8_t  g     = pixel[1];
            uint8_t  r     = pixel[2];
            uint32_t color = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;

            if (enable_transparency && color == 0) continue;
            video_draw_pixel(offset_x + x, offset_y + y, color);
        }
    }
}
