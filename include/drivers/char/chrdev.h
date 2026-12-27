/*
 *
 *      chrdev.h
 *      Character device registry
 *
 *      2026/8/10 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_CHRDEV_H_
#define INCLUDE_CHRDEV_H_

#include <fs/core/vfs_device.h>
#include <kernel/debug/logbuf.h>
#include <sync/mutex.h>

/* drivers/char/kmsg.c - /dev/kmsg */
#define KMSG_MAJOR 1
#define KMSG_MINOR 11

/* The read prefix is "priority,seq,timestamp_us,flag;". */
#define KMSG_PREFIX_MAX 64
#define KMSG_OUTPUT_MAX ((KMSG_PREFIX_MAX + (KLOG_TEXT_MAX * 4U)) + 1U)

/* A write priority contains an 8-bit syslog facility and a 3-bit level. */
#define KMSG_PRIORITY_MAX  0x7ffU
#define KMSG_USER_FACILITY 1U

/* Per-open read state for /dev/kmsg. */
typedef struct {
        uint64_t seq;
        mutex_t  lock;
        char     outbuf[KMSG_OUTPUT_MAX];
} kmsg_reader_t;

/* A static character device. Drivers announce devices they own through cdev_add(); devtmpfs walks the registry to publish the /dev nodes at boot. */
typedef struct cdev {
        char             dir[64];  // /dev-relative parent dir ("" for the root)
        char             name[64]; // leaf node name, e.g. "null", "ttyS0", "parport0"
        uint32_t         major;
        uint32_t         minor_base;
        uint32_t         count;
        uint16_t         node_type; // file_stream, file_keyboard, ...
        uint16_t         mode;      // node mode; 0 selects the driver default
        vfs_device_ops_t ops;
        struct cdev     *next;
} cdev_t;

/* Register a static character device. */
int cdev_add(const char *dir, const char *name, uint32_t major, uint32_t minor, uint32_t count, uint16_t node_type, uint16_t mode, const vfs_device_ops_t *ops);

/* Remove a static character device by its full /dev path. */
int cdev_del(const char *path);

/* Copy the character device covering a device number; false when none matches. */
bool chrdev_lookup(uint32_t major, uint32_t minor, cdev_t *out);

/* Create every registered /dev node. Returns the number created. */
int chrdev_populate(void);

/* Register the default in-kernel character devices (mem, kmsg, ...). */
void chrdev_init(void);

/* drivers/char/mem.c - /dev/null, zero, full, random, urandom */
void memdev_init(void);

/* drivers/char/kmsg.c - /dev/kmsg */
void kmsgdev_init(void);

#endif // INCLUDE_CHRDEV_H_
