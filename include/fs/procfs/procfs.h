/*
 *
 *      procfs.h
 *      Process file system header file
 *
 *      2026/7/20 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_PROCFS_H_
#define INCLUDE_PROCFS_H_

#define PROCFS_NET_PATH "/proc/net"

/* Register procfs with the VFS layer */
#if CONFIG_PROCFS
void procfs_regist(void);
#else
static inline void procfs_regist(void) {}
#endif

#endif // INCLUDE_PROCFS_H_
