/*
 *
 *      do_mounts.h
 *      Root filesystem mount selection header
 *
 *      2026/12/24 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DO_MOUNTS_H_
#define INCLUDE_DO_MOUNTS_H_

/* Mount the boot root filesystem from initramfs or root=. */
void mount_root_filesystem(void);

#endif // INCLUDE_DO_MOUNTS_H_
