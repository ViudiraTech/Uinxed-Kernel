/*
 *
 *      syscall_klog.c
 *      syslog(2) kernel log syscall
 *
 *      2026/12/27 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <kernel/debug/logbuf.h>
#include <kernel/debug/vsprintf.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <process/process.h>
#include <process/uaccess.h>
#include <syscall/syscall.h>
#include <syscall/syscall_impl.h>

#define SYSLOG_ACTION_CLOSE         0
#define SYSLOG_ACTION_OPEN          1
#define SYSLOG_ACTION_READ          2
#define SYSLOG_ACTION_READ_ALL      3
#define SYSLOG_ACTION_READ_CLEAR    4
#define SYSLOG_ACTION_CLEAR         5
#define SYSLOG_ACTION_CONSOLE_OFF   6
#define SYSLOG_ACTION_CONSOLE_ON    7
#define SYSLOG_ACTION_CONSOLE_LEVEL 8
#define SYSLOG_ACTION_SIZE_UNREAD   9
#define SYSLOG_ACTION_SIZE_BUFFER   10
#define SYSLOG_PREFIX_MAX           64

static uint64_t syslog_clear_seq;
static uint64_t syslog_read_seq;

/* Format the Linux syslog prefix "<priority>[seconds.microseconds] ". */
static size_t syslog_format_prefix(char *prefix, size_t size, const klog_record_t *record)
{
    unsigned int       priority     = ((unsigned int)record->facility << 3) | (unsigned int)(record->level & 7U);
    unsigned long long seconds      = record->timestamp_ns / 1000000000ULL;
    unsigned long long microseconds = (record->timestamp_ns / 1000ULL) % 1000000ULL;

    (void)snprintf(prefix, size, "<%u>[%5llu.%06llu] ", priority, seconds, microseconds);
    size_t length = strlen(prefix);
    return length < size ? length : 0;
}

/* Count formatted bytes of one record, adding the prefix to every line. */
static size_t syslog_record_size(const klog_record_t *record, const char *text)
{
    char   prefix[SYSLOG_PREFIX_MAX];
    size_t prefix_len = syslog_format_prefix(prefix, sizeof(prefix), record);
    size_t lines      = 0;
    size_t line_start = 0;

    for (size_t i = 0; i < record->text_len; i++) {
        if (text[i] == '\n') {
            lines++;
            line_start = i + 1;
        }
    }
    if (line_start < record->text_len || lines == 0) lines++;

    size_t total = (lines * prefix_len) + record->text_len;
    if (!record->text_len || text[record->text_len - 1] != '\n') total++;
    return total;
}

static int syslog_copy(uint64_t *address, size_t *remaining, const void *source, size_t length)
{
    if (length > *remaining) return -EINVAL;
    if (length && copy_to_user((void *)*address, source, length)) return -EFAULT;
    *address += length;
    *remaining -= length;
    return 0;
}

/* Copy one formatted record, prefixing every line and terminating with newline. */
static int syslog_emit_record(uint64_t *address, size_t *remaining, const klog_record_t *record, const char *text)
{
    char   prefix[SYSLOG_PREFIX_MAX];
    size_t prefix_len = syslog_format_prefix(prefix, sizeof(prefix), record);
    size_t line_start = 0;
    int    result     = 0;

    for (size_t i = 0; i < record->text_len; i++) {
        if (text[i] != '\n') continue;
        result = syslog_copy(address, remaining, prefix, prefix_len);
        if (!result && i > line_start) result = syslog_copy(address, remaining, text + line_start, i - line_start);
        if (!result) result = syslog_copy(address, remaining, "\n", 1);
        if (result) return result;
        line_start = i + 1;
    }
    if (line_start < record->text_len) {
        result = syslog_copy(address, remaining, prefix, prefix_len);
        if (!result) result = syslog_copy(address, remaining, text + line_start, record->text_len - line_start);
    } else if (!record->text_len) {
        result = syslog_copy(address, remaining, prefix, prefix_len);
        if (result) return result;
    }
    if (result) return result;
    if (!record->text_len || text[record->text_len - 1] != '\n') return syslog_copy(address, remaining, "\n", 1);
    return 0;
}

static int64_t syslog_read_all(uint64_t user_buf, int len, bool clear)
{
    if (!user_buf || len < 0) return -EINVAL;
    if (!len) return 0;

    uint64_t first = 0;
    uint64_t next  = 0;
    logbuf_sequence_range(&first, &next);

    uint64_t cleared = __atomic_load_n(&syslog_clear_seq, __ATOMIC_ACQUIRE);
    uint64_t floor   = cleared > first ? cleared : first;
    uint64_t start   = next;
    size_t   total   = 0;
    char     text[KLOG_TEXT_MAX];

    /* Select the newest suffix of records that fits the caller's buffer. */
    for (uint64_t seq = next; seq > floor;) {
        seq--;
        klog_record_t record;
        if (logbuf_read_record(seq, &record, text, sizeof(text)) < 0) break;
        size_t size = syslog_record_size(&record, text);
        if (size > (size_t)len - total) break;
        total += size;
        start = seq;
    }
    if (!total) {
        if (clear) __atomic_store_n(&syslog_clear_seq, next, __ATOMIC_RELEASE);
        return 0;
    }

    uint64_t address   = user_buf;
    size_t   remaining = (size_t)len;
    size_t   emitted   = 0;

    for (uint64_t seq = start; seq < next; seq++) {
        klog_record_t record;
        if (logbuf_read_record(seq, &record, text, sizeof(text)) < 0) break;
        size_t before = remaining;
        int    result = syslog_emit_record(&address, &remaining, &record, text);
        if (result) return result;
        emitted += before - remaining;
    }
    if (clear) __atomic_store_n(&syslog_clear_seq, next, __ATOMIC_RELEASE);
    return (int64_t)emitted;
}

static int64_t syslog_read_unread(uint64_t user_buf, int len)
{
    if (!user_buf || len < 0) return -EINVAL;
    if (!len) return 0;

    uint64_t first = 0;
    uint64_t next  = 0;
    logbuf_sequence_range(&first, &next);
    uint64_t seq = __atomic_load_n(&syslog_read_seq, __ATOMIC_ACQUIRE);

    if (seq < first) seq = first;
    if (seq >= next) {
        __atomic_store_n(&syslog_read_seq, next, __ATOMIC_RELEASE);
        return 0;
    }

    uint64_t address   = user_buf;
    size_t   remaining = (size_t)len;
    size_t   emitted   = 0;
    char     text[KLOG_TEXT_MAX];

    while (seq < next && remaining) {
        klog_record_t record;
        if (logbuf_read_record(seq, &record, text, sizeof(text)) < 0) {
            seq++;
            continue;
        }
        if (syslog_record_size(&record, text) > remaining) break;
        size_t before = remaining;
        int    result = syslog_emit_record(&address, &remaining, &record, text);
        if (result) return -EFAULT;
        emitted += before - remaining;
        seq++;
        __atomic_store_n(&syslog_read_seq, seq, __ATOMIC_RELEASE);
    }
    return (int64_t)emitted;
}

static int64_t syslog_unread_size(void)
{
    uint64_t first = 0;
    uint64_t next  = 0;
    logbuf_sequence_range(&first, &next);
    uint64_t seq = __atomic_load_n(&syslog_read_seq, __ATOMIC_ACQUIRE);
    if (seq < first) seq = first;

    size_t total = 0;
    char   text[KLOG_TEXT_MAX];
    for (; seq < next; seq++) {
        klog_record_t record;
        if (logbuf_read_record(seq, &record, text, sizeof(text)) < 0) continue;
        total += syslog_record_size(&record, text);
    }
    return (int64_t)total;
}

int64_t sys_syslog(uint64_t type_raw, uint64_t buf, uint64_t len_raw, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    int type = (int)type_raw;
    int len  = (int)len_raw;

    switch (type) {
        case SYSLOG_ACTION_CLOSE :
        case SYSLOG_ACTION_OPEN :
        case SYSLOG_ACTION_CONSOLE_OFF :
        case SYSLOG_ACTION_CONSOLE_ON :
            return 0;
        case SYSLOG_ACTION_READ :
            return syslog_read_unread(buf, len);
        case SYSLOG_ACTION_READ_ALL :
            return syslog_read_all(buf, len, false);
        case SYSLOG_ACTION_READ_CLEAR :
            return syslog_read_all(buf, len, true);
        case SYSLOG_ACTION_CLEAR : {
            uint64_t first = 0;
            uint64_t next  = 0;
            logbuf_sequence_range(&first, &next);
            __atomic_store_n(&syslog_clear_seq, next, __ATOMIC_RELEASE);
            return 0;
        }
        case SYSLOG_ACTION_CONSOLE_LEVEL :
            return (len < 1 || len > 8) ? -EINVAL : 0;
        case SYSLOG_ACTION_SIZE_UNREAD :
            return syslog_unread_size();
        case SYSLOG_ACTION_SIZE_BUFFER :
            return (int64_t)logbuf_size();
        default :
            return -EINVAL;
    }
}
