/*
 *
 *      initramfs.h
 *      Initramfs archive unpacking
 *
 *      2026/12/27 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_INITRAMFS_H_
#define INCLUDE_INITRAMFS_H_

/* Length of the newc archive magic ("070701" or "070702"), not the 110-byte record header. */
#define INITRAMFS_NEWC_MAGIC_SIZE 6

/* Unpack the bootloader-provided initramfs module onto a tmpfs root. */
int initramfs_unpack(void);

#endif // INCLUDE_INITRAMFS_H_
