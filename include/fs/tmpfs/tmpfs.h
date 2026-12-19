/*
 *
 *      tmpfs.h
 *      Temporary file system header file
 *
 *      2025/11/3 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_TMPFS_H_
#define INCLUDE_TMPFS_H_

#include <fs/core/vfs_device.h>

enum tmpfs_type {
    TMPFS_DIR,
    TMPFS_REGULAR,
    TMPFS_SYMLINK,
};

typedef struct {
        enum tmpfs_type  type;
        const char      *external_data;
        size_t           external_size;
        uint64_t        *pages;
        size_t           page_count;
        size_t           page_capacity;
        size_t           size;
        spinlock_t       data_lock;
        spinlock_t       link_lock;
        uint32_t         link_count;      // live namespace hard links
        uint32_t         reference_count; // VFS nodes sharing this inode handle
        uint16_t         node_type;
        bool             device_removed; // Reject new opens through stale aliases after unplug
        vfs_device_ops_t device;
} tmpfs_file_t;

/* Share tmpfs storage and device I/O without replacing namespace callbacks. */
void tmpfs_init_file_ops(vfs_callback_t ops);

/* Resize file data or drop one reference to a tmpfs inode. */
int tmpfs_resize(void *file, uint64_t size);
int tmpfs_free(void *handle);

/* Bind a device or set the type of a special file. */
int tmpfs_bind_device(vfs_node_t node, uint16_t node_type, const vfs_device_ops_t *device);
int tmpfs_set_node_type(vfs_node_t node, uint16_t node_type);

/* Mount the tmpfs file system to a specified VFS node */
int tmpfs_mount(const char *handle, vfs_node_t node);

/* Unmount the tmpfs file system and free related resources */
void tmpfs_umount(void *root);

/* Common function to create a tmpfs file or directory (internal use) */
int tmpfs_mk(void *parent, const char *name, vfs_node_t node, int is_dir);

/* Create a directory in tmpfs */
int tmpfs_mkdir(void *parent, const char *name, vfs_node_t node);

/* Create a regular file in tmpfs */
int tmpfs_mkfile(void *parent, const char *name, vfs_node_t node);

/* Create another directory entry referring to an existing tmpfs inode. */
int tmpfs_link(void *parent, const char *target_name, vfs_node_t node);

/*
 * Install immutable, externally owned storage for a regular file.  tmpfs
 * switches to private heap storage on the first write or size change.
 * The caller must keep the supplied storage alive for the lifetime of the
 * file (Limine modules satisfy this requirement).
 */
int tmpfs_adopt_file_data(vfs_node_t node, const void *data, size_t size);

/* Get file status (type, size) of a tmpfs file/directory */
int tmpfs_stat(void *file, vfs_node_t node);

/* Delete a tmpfs file/directory and free its resources */
int tmpfs_delete(void *parent, vfs_node_t node);

/* Duplicate a VFS node bound to tmpfs */
vfs_node_t tmpfs_dup(vfs_node_t node);

/* Create a symbolic link in tmpfs */
int tmpfs_symlink(void *parent, const char *target, vfs_node_t node);

/* Register tmpfs with the VFS layer (initialize tmpfs) */
void tmpfs_regist(void);

#endif // INCLUDE_TMPFS_H_
