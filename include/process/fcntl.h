/*
 *
 *      fcntl.h
 *      fcntl syscall definitions
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_FCNTL_H_
#define INCLUDE_FCNTL_H_

#include <libs/std/stdint.h>

/* fcntl commands */
#define F_DUPFD         0
#define F_GETFD         1
#define F_SETFD         2
#define F_GETFL         3
#define F_SETFL         4
#define F_GETLK         5
#define F_SETLK         6
#define F_SETLKW        7
#define F_OFD_GETLK     36
#define F_OFD_SETLK     37
#define F_OFD_SETLKW    38
#define F_SETOWN        8
#define F_GETOWN        9
#define F_SETSIG        10
#define F_GETSIG        11
#define F_SETOWN_EX     15
#define F_GETOWN_EX     16
#define F_DUPFD_CLOEXEC 1030
#define F_ADD_SEALS     1033
#define F_GET_SEALS     1034

/* File seals for anonymous memory files. */
#define F_SEAL_SEAL         0x0001
#define F_SEAL_SHRINK       0x0002
#define F_SEAL_GROW         0x0004
#define F_SEAL_WRITE        0x0008
#define F_SEAL_FUTURE_WRITE 0x0010
#define F_SEAL_EXEC         0x0020

/* FD flags (for F_GETFD/F_SETFD) */
#define FD_CLOEXEC 1

/* File status flags for F_GETFL/F_SETFL */
#define O_ACCMODE   0x0003
#define O_RDONLY    0x0000
#define O_WRONLY    0x0001
#define O_RDWR      0x0002
#define O_CREAT     0x0040
#define O_EXCL      0x0080
#define O_NOCTTY    0x0100
#define O_TRUNC     0x0200
#define O_APPEND    0x0400
#define O_NONBLOCK  0x0800
#define O_DSYNC     0x1000
#define O_SYNC      0x101000
#define O_RSYNC     0x101000
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000
#define O_PATH      0x200000

/* __O_TMPFILE is O_DIRECTORY | (1 << 22). */
#define O_TMPFILE 0x410000

/* Lock types for F_SETLK/F_SETLKW */
#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2

/* struct flock exchanged with F_GETLK, F_SETLK, F_SETLKW and their F_OFD_* counterparts */
typedef struct linux_flock {
        int16_t l_type;
        int16_t l_whence;
        int64_t l_start;
        int64_t l_len;
        int32_t l_pid;
} linux_flock_t;

_Static_assert(sizeof(linux_flock_t) == 32, "struct flock must match the x86-64 userspace layout");

/* Path resolution flags for *at() syscalls */
#define AT_FDCWD            (-100)
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_EACCESS          0x200
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define AT_NO_AUTOMOUNT     0x800
#define AT_EMPTY_PATH       0x1000
#define AT_STATX_SYNC_TYPE  0x6000
#define AT_STATX_DONT_SYNC  0x4000

/* Owner types for F_SETOWN_EX/F_GETOWN_EX */
#define F_OWNER_TID  0
#define F_OWNER_PID  1
#define F_OWNER_PGRP 2

/* Syscall implementation */
int64_t sys_fcntl(int fd, int cmd, uint64_t arg);

#endif // INCLUDE_FCNTL_H_
