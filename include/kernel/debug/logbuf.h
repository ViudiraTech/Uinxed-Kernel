/*
 *
 *      logbuf.h
 *      Kernel log ring buffer header file
 *
 *      2026/12/26 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_LOGBUF_H_
#define INCLUDE_LOGBUF_H_

#include <libs/std/stdbool.h>
#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

/* Linux syslog levels.  Ordering matches the values stored in each record. */
#define KLOG_LEVEL_EMERG  0
#define KLOG_LEVEL_ALERT  1
#define KLOG_LEVEL_CRIT   2
#define KLOG_LEVEL_ERR    3
#define KLOG_LEVEL_WARN   4
#define KLOG_LEVEL_NOTICE 5
#define KLOG_LEVEL_INFO   6
#define KLOG_LEVEL_DEBUG  7

/* The console does not filter by level; kernel messages use Linux's normal informational level. */
#define KLOG_DEFAULT_LEVEL    KLOG_LEVEL_INFO
#define KLOG_DEFAULT_FACILITY 0

/* Record flags: the text continues a previous line (the /dev/kmsg 'c' flag). */
#define KLOG_FLAG_CONTINUATION 0x01

/* Longest message body kept in one record, in bytes (no terminator is stored). */
#define KLOG_TEXT_MAX 8192

/* Static ring used before the heap is initialized. */
#define KLOG_BOOT_BUF_LEN 4096
#define KLOG_ALIGNMENT    8

/* On-ring record header. */
typedef struct {
        uint64_t seq;
        uint64_t timestamp_ns;
        uint32_t text_len;
        uint8_t  level;
        uint8_t  facility;
        uint8_t  flags;
        uint8_t  reserved;
} klog_entry_t;

_Static_assert(sizeof(klog_entry_t) % KLOG_ALIGNMENT == 0, "kernel log entries must stay naturally aligned");

/* Metadata attached to one stored log message. */
typedef struct {
        uint64_t seq;
        uint64_t timestamp_ns;
        uint32_t text_len;
        uint8_t  level;
        uint8_t  facility;
        uint8_t  flags;
} klog_record_t;

typedef void (*logbuf_notify_t)(void);

/* Store the verbatim message body and its metadata; callable from interrupt context.  All public operations lazily configure the ring. */
void logbuf_store(uint8_t level, uint8_t facility, uint8_t flags, uint64_t timestamp_ns, const char *text, size_t text_len);

/* Return the retained sequence range [first, next). */
void logbuf_sequence_range(uint64_t *first, uint64_t *next);

/* Copy one retained record; returns 0, -ENOENT, or -ENOSPC. */
int logbuf_read_record(uint64_t seq, klog_record_t *record, char *text, size_t capacity);

/* Register the process-context callback that wakes /dev/kmsg readers for new records. */
void logbuf_set_notify_callback(logbuf_notify_t callback);

/* Run the registered callback once for records added since the previous call. */
void logbuf_notify(void);

/* Return the usable ring capacity in bytes. */
size_t logbuf_size(void);

#endif // INCLUDE_LOGBUF_H_
