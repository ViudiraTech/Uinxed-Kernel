/*
 *
 *      drm_dma_buf.h
 *      DRM PRIME dma-buf anonymous VFS file descriptor header
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DRM_DMA_BUF_H_
#define INCLUDE_DRM_DMA_BUF_H_

#include <drivers/gpu/drm/drm_device.h>
#include <libs/std/stdint.h>

#define DMA_BUF_SYNC_READ             (1U << 0)
#define DMA_BUF_SYNC_WRITE            (2U << 0)
#define DMA_BUF_SYNC_RW               (DMA_BUF_SYNC_READ | DMA_BUF_SYNC_WRITE)
#define DMA_BUF_SYNC_START            (0U << 2)
#define DMA_BUF_SYNC_END              (1U << 2)
#define DMA_BUF_SYNC_VALID_FLAGS_MASK (DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END)

struct dma_buf_sync {
        uint64_t flags;
};

#if CONFIG_DRM

/* Register the anonymous dmabuf VFS filesystem. */
void drm_dma_buf_init(void);

/*
 * Export @obj as an anonymous dmabuf VFS file descriptor installed into
 * the current process using @flags (DRM_CLOEXEC, DRM_RDWR).
 */
int drm_dma_buf_export_fd(struct drm_gem_object *obj, uint32_t flags, int *fd_out);

/* Resolve a dmabuf fd back to its retained struct drm_gem_object, or NULL. */
struct drm_gem_object *drm_dma_buf_get_obj(int fd);

#else

static inline void drm_dma_buf_init(void) {}

#endif // CONFIG_DRM

#endif // INCLUDE_DRM_DMA_BUF_H_
