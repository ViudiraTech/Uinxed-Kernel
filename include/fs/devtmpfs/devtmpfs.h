/*
 *
 *      devtmpfs.h
 *      Device tmpfs population helpers
 *
 *      2026/5/20 By Rainy101112
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DEVTMPFS_H_
#define INCLUDE_DEVTMPFS_H_

#include <drivers/block/core/blockdev.h>
#include <drivers/block/core/partition.h>
#include <fs/core/vfs_device.h>
#include <kernel/kdev_t.h>

#define DEVTMPFS_MAX_BLOCK_NODES (CONFIG_PARTITION_MAX_COUNT + 1)

typedef struct devtmpfs_block_registration {
        char   paths[DEVTMPFS_MAX_BLOCK_NODES][96];
        size_t count;
} devtmpfs_block_registration_t;

typedef struct devtmpfs_block_info {
        char              path[256];
        dev_t             rdev;
        bool              partition;
        blockdev_device_t device;
} devtmpfs_block_info_t;

typedef struct devfs_inode devfs_inode_t;

/* Internal registry operations on the persistent tree. */
int  devtmpfs_publish(const char *path, dev_t dev, dev_t rdev, uint16_t type, const vfs_device_ops_t *ops, devfs_inode_t **out);
void devtmpfs_withdraw(const char *path, devfs_inode_t *inode);
int  devtmpfs_setattr(vfs_node_t node);

/* Register the filesystem without creating a mount point. */
void devtmpfs_regist(void);

/* Access a registered device even before userspace mounts devtmpfs. */
vfs_node_t devtmpfs_open_registered(const char *path);
void       devtmpfs_set_mode(const char *path, uint16_t mode);

/* Publish built-in devices in the persistent device tree. */
void devtmpfs_init(void);

/* Create a /dev device node for a device number.  Returns 0 on success, negative errno on failure. */
int devtmpfs_register_char_device(const char *path, dev_t dev, dev_t rdev, uint16_t node_type, const vfs_device_ops_t *ops);

/*
 * Unregister and remove a character device node previously registered via
 * devtmpfs_register_char_device().
 *
 * @path: absolute path under /dev
 *
 * Returns 0 on success, negative errno on failure.
 */
int devtmpfs_unregister_char_device(const char *path);

/*
 * Resolve a published /dev block node to the backend descriptor bound to it.
 * The returned descriptor holds a backend reference which the caller must
 * release with blockdev_release().
 */
int devtmpfs_open_block_device(const char *path, blockdev_device_t *device);

/* Find a published block node by path; the caller releases out->device. */
int devtmpfs_find_block_by_path(const char *path, devtmpfs_block_info_t *out);

/* Find a published block node by device number; the caller releases out->device. */
int devtmpfs_find_block_by_dev(dev_t rdev, devtmpfs_block_info_t *out);

/* Snapshot the block node at index in registration order; the caller releases out->device. */
int devtmpfs_block_snapshot(size_t index, devtmpfs_block_info_t *out);

/* Publish a whole disk and, optionally, its MBR/GPT partition views. */
int devtmpfs_register_block_device(const char *path, const blockdev_device_t *device, dev_t dev, dev_t rdev, bool scan_partitions, bool use_p_separator, devtmpfs_block_registration_t **registration);

/* Remove all nodes in a dynamic block-device registration. */
void devtmpfs_unregister_block_device(devtmpfs_block_registration_t *registration);

/* Create a device node at an arbitrary path; an unregistered number opens with -ENXIO. */
int devtmpfs_mknod(const char *path, uint16_t mode, dev_t dev);

/* /proc/devices : one line per character/block device major. */
int devtmpfs_format_proc_devices(char *buf, size_t cap);

/* /proc/partitions : whole disks and their partition views. */
int devtmpfs_format_proc_partitions(char *buf, size_t cap);

/* /proc/diskstats : per-disk and per-partition I/O counters. */
int devtmpfs_format_proc_diskstats(char *buf, size_t cap);

#endif // INCLUDE_DEVTMPFS_H_
