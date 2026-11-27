/*
 *
 *      drm_sync_file.h
 *      DRM sync_file anonymous VFS file descriptor header
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DRM_SYNC_FILE_H_
#define INCLUDE_DRM_SYNC_FILE_H_

#include <drivers/gpu/drm/drm_fence.h>
#include <libs/std/stdint.h>

/* Linux UAPI sync_file ioctl structures (<linux/sync_file.h>) */
struct sync_merge_data {
        char     name[32];
        int32_t  fd2;
        int32_t  fence;
        uint32_t flags;
        uint32_t pad;
};

struct sync_fence_info {
        char     obj_name[32];
        char     driver_name[32];
        int32_t  status;
        uint32_t flags;
        uint64_t timestamp_ns;
};

struct sync_file_info {
        char     name[32];
        int32_t  status;
        uint32_t flags;
        uint32_t num_fences;
        uint32_t pad;
        uint64_t sync_fence_info;
};

struct sync_set_deadline {
        uint64_t deadline_ns;
        uint64_t pad;
};

#include <syscall/ioctl.h>

#define SYNC_IOC_MAGIC        '>'
#define SYNC_IOC_MERGE        _IOWR(SYNC_IOC_MAGIC, 3, struct sync_merge_data)
#define SYNC_IOC_FILE_INFO    _IOWR(SYNC_IOC_MAGIC, 4, struct sync_file_info)
#define SYNC_IOC_SET_DEADLINE _IOW(SYNC_IOC_MAGIC, 5, struct sync_set_deadline)

#if CONFIG_DRM

/* Register the anonymous sync_file VFS filesystem. */
void sync_file_init(void);

/*
 * Wrap @fence in an anonymous sync_file VFS node and install it into the
 * current process's fd table using @fd_flags (e.g. O_RDWR | O_CLOEXEC).
 * Always takes its own fence reference; returns fd >= 0 or negative errno.
 */
int sync_file_install_fd(struct dma_fence *fence, uint64_t fd_flags);

/* Retrieve a retained dma_fence reference from a sync_file file descriptor, or NULL. */
struct dma_fence *sync_file_get_fence(int fd);

#else

static inline void sync_file_init(void) {}

#endif // CONFIG_DRM

#endif // INCLUDE_DRM_SYNC_FILE_H_
