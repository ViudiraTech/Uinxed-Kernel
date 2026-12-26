/*
 *
 *      pty.h
 *      Pseudoterminal driver definitions
 *
 *      2026/7/25 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_PTY_H_
#define INCLUDE_PTY_H_

#include <fs/core/vfs_device.h>

#define PTMX_MAJOR 5
#define PTMX_MINOR 2

/* ptmx device operations table.  devtmpfs registers /dev/ptmx with this table during boot (see devtmpfs_create_ptmx_node()). */
#if CONFIG_UNIX98_PTYS
extern const vfs_device_ops_t pty_ptmx_operations;
#endif

#endif // INCLUDE_PTY_H_
