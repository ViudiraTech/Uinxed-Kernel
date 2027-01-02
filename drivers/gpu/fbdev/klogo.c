/*
 *
 *      klogo.c
 *      Kernel logo
 *
 *      2026/7/22 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/smp.h>
#include <drivers/firmware/bgrt.h>
#include <drivers/gpu/fbdev/fbcon.h>
#include <drivers/gpu/fbdev/klogo.h>
#include <drivers/gpu/fbdev/video.h>
#include <drivers/tty/tty.h>
#include <kernel/uinxed.h>
#include <libs/gfx/bmp.h>

/* Saved CPU count so the logo can be redrawn after a framebuffer switch */
#if CONFIG_BOOT_LOGO
static uint32_t saved_logo_count = 0;
#endif

/* Draw the kernel logo */
void video_draw_logo(uint32_t count)
{
    (void)count;
#if CONFIG_BOOT_LOGO
    if (count <= 0) return;

    saved_logo_count = count;

    /*
     * The console scrolls below the logo while it is on screen.  The logo
     * area is only reclaimed later, via fbcon_release_logo() at the end of
     * kernel init, and is then covered by normal console scrolling.
     */
    fbcon_set_logo_active(true);

    bmp_t   *logo = (bmp_t *)klogo_data;
    uint32_t x    = KLOGO_LEFT_MARGIN;
    uint32_t y    = (KLOGO_AREA_HEIGHT - KLOGO_HEIGHT) / 2;

    bgrt_image_t bgrt_image;
    if (bgrt_peek_image(&bgrt_image)) {
        bmp_analysis((bmp_t *)bgrt_image.image, x, y, 0, KLOGO_HEIGHT);
        x += (uint32_t)(((uint64_t)bgrt_image.width * KLOGO_HEIGHT) / bgrt_image.height) + KLOGO_GAP;
    }

    /*
     * Keep drawing the whole sequence: a logo that only partly fits is still
     * drawn, so the row runs off the right edge instead of stopping short as
     * soon as the next logo no longer fits.  Whatever falls outside the
     * screen is discarded by video_draw_pixel().
     */
    for (uint32_t i = 0; i < count; i++) {
        if (x >= width) break;
        bmp_analysis(logo, x, y, 1, 0);
        x += KLOGO_WIDTH + KLOGO_GAP;
    }
#endif
}

/* Redraw the logo on the current framebuffer (e.g. after a DRM switch) */
void video_redraw_logo(void)
{
#if CONFIG_BOOT_LOGO
    if (saved_logo_count > 0) video_draw_logo(saved_logo_count);
#endif
}

/* Clean the kernel logo */
void video_clear_logo(void)
{
    video_draw_rect((position_t) {0, 0}, (position_t) {width - 1, KLOGO_AREA_HEIGHT - 1}, 0x00000000);
}

/* Show the boot logo on the boot console, honoring the CPU count limit. */
void video_show_boot_logo(void)
{
#if CONFIG_BOOT_LOGO
    tty_device_t *boot_tty = get_boot_tty();
    if (boot_tty->type == TTY_DEVICE_VGA || boot_tty->type == TTY_DEVICE_DRM) {
        struct limine_smp_response *smp       = smp_request.response;
        uint32_t                    cpu_count = smp && smp->cpu_count ? smp->cpu_count : 1;
        if (CONFIG_CPU_MAX_COUNT && cpu_count > CONFIG_CPU_MAX_COUNT) cpu_count = CONFIG_CPU_MAX_COUNT;
        video_draw_logo(cpu_count);
    }
#endif
}
