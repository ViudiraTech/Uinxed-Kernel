/*
 *
 *      devpts.h
 *      UNIX98 pseudoterminal filesystem.
 *
 *      2026/12/19 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DEVPTS_H_
#define INCLUDE_DEVPTS_H_

#include <drivers/tty/pty/pty.h>
#include <fs/core/vfs.h>

#define PTS_MAJOR 136

/* Mount options for one devpts instance. */
typedef struct devpts_options {
        uint32_t uid, gid, max;
        uint16_t mode, ptmxmode;
} devpts_options_t;

/* Per-mount PTY allocation and the directory state restored on unmount. */
typedef struct devpts_instance {
        devpts_options_t options;
        uint64_t         ids[(CONFIG_UNIX98_PTY_MAX + 63) / 64];
        vfs_node_t       root, ptmx;
        void            *covered_handle;
        dev_t            covered_dev;
        uint16_t         covered_mode;
        uint32_t         covered_owner, covered_group;
        uint64_t         covered_inode;
} devpts_instance_t;

/* Link between a slave inode and its live PTY pair. */
typedef struct devpts_entry {
        void *pair;
} devpts_entry_t;

/* A successful allocation pins this devpts instance until the pair dies. */
int  devpts_alloc_index(vfs_node_t ptmx, vfs_node_t *root);
void devpts_release_index(vfs_node_t root, unsigned int index);
int  devpts_create_slave(vfs_node_t root, unsigned int index, void *pair, vfs_node_t *out);

/* Called under the PTY lifetime lock. */
void *devpts_get_pair(vfs_node_t slave);
void  devpts_clear_pair(vfs_node_t slave);

/* Disabled builds have no PTY driver to register. */
#if CONFIG_UNIX98_PTYS
#    define DEVPTS_PTY_OPS (&pty_ptmx_operations)
#else
#    define DEVPTS_PTY_OPS NULL
#endif

/* Register devpts with the VFS at boot. */
void devpts_regist(void);

#endif // INCLUDE_DEVPTS_H_
