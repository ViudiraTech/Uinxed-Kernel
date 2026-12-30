/*
 *
 *      agp_sysfs.h
 *      AGP bus sysfs integration header
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_AGP_SYSFS_H_
#define INCLUDE_AGP_SYSFS_H_

/* Register the AGP bus and publish its devices under /sys/bus/agp. */
#if CONFIG_SYSFS
void agp_sysfs_init(void);
#else
static inline void agp_sysfs_init(void) {}
#endif

#endif // INCLUDE_AGP_SYSFS_H_
