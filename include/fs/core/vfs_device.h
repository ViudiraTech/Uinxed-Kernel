/*
 *
 *      vfs_device.h
 *      VFS device operations shared by filesystems and drivers.
 *
 *      2026/12/20 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_VFS_DEVICE_H_
#define INCLUDE_VFS_DEVICE_H_

#include <fs/core/vfs.h>

/* Forward declaration for callback signatures. */
struct vm_area;
struct process;

/* Optional device callbacks attached to a filesystem node. */
typedef size_t (*vfs_dev_read_t)(void *ctx, void *addr, size_t offset, size_t size);
typedef size_t (*vfs_dev_write_t)(void *ctx, const void *addr, size_t offset, size_t size);
typedef int (*vfs_dev_poll_t)(void *ctx, size_t events);
typedef int (*vfs_dev_ioctl_t)(void *ctx, size_t req, void *arg);
typedef int (*vfs_dev_open_t)(vfs_node_t node, uint64_t flags, void **private_data);
typedef void (*vfs_dev_release_t)(vfs_node_t node, void *private_data);
typedef void (*vfs_dev_descriptor_close_t)(void *ctx, void *private_data);
typedef void *(*vfs_dev_mmap_t)(void *ctx, void *private_data, size_t offset, size_t size, int flags, struct vm_area *vma);
typedef int64_t (*vfs_dev_file_read_t)(void *ctx, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size);
typedef int64_t (*vfs_dev_file_write_t)(void *ctx, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size);
typedef int64_t (*vfs_dev_file_read_user_t)(void *ctx, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);
typedef int64_t (*vfs_dev_file_write_user_t)(void *ctx, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);
typedef int (*vfs_dev_file_poll_t)(void *ctx, void *private_data, uint64_t flags, size_t events);
typedef vfs_poll_source_t *(*vfs_dev_file_poll_source_t)(void *ctx, void *private_data);
typedef int (*vfs_dev_file_ioctl_t)(void *ctx, void *private_data, uint64_t flags, size_t req, void *arg);
typedef void (*vfs_dev_destroy_t)(void *ctx);

/* Device operations that turn a filesystem node into a device-backed file. */
typedef struct {
        vfs_dev_read_t             read;
        vfs_dev_write_t            write;
        vfs_dev_poll_t             poll;
        vfs_dev_ioctl_t            ioctl;
        vfs_dev_open_t             open;             // per-open-instance allocation
        vfs_dev_release_t          release;          // per-open-instance teardown
        vfs_dev_descriptor_close_t descriptor_close; // last fd/dup closed
        vfs_dev_mmap_t             mmap;             // per-open-instance mmap (GEM, etc.)
        vfs_dev_file_read_t        file_read;
        vfs_dev_file_write_t       file_write;
        vfs_dev_file_read_user_t   file_read_user;
        vfs_dev_file_write_user_t  file_write_user;
        vfs_dev_file_poll_t        file_poll;
        vfs_dev_file_poll_source_t file_poll_source;
        vfs_dev_file_ioctl_t       file_ioctl;
        vfs_dev_destroy_t          destroy; // final node teardown
        void                      *ctx;
} vfs_device_ops_t;

/* Return the driver context bound to a device-capable filesystem node. */
void *vfs_device_context(vfs_node_t node);

#endif // INCLUDE_VFS_DEVICE_H_
