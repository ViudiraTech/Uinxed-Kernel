/*
 *
 *      kmsg.c
 *      /dev/kmsg character device
 *
 *      2026/8/10 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/char/chrdev.h>
#include <fs/core/vfs.h>
#include <ipc/poll.h>
#include <kernel/debug/logbuf.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <process/process.h>
#include <process/sched.h>
#include <process/uaccess.h>
#include <sync/mutex.h>

static wait_queue_t      kmsg_waitq;
static vfs_poll_source_t kmsg_poll_source;

/* Read the sequence number of the next record for this open file. */
static uint64_t kmsg_reader_seq(const kmsg_reader_t *reader)
{
    return __atomic_load_n(&reader->seq, __ATOMIC_RELAXED);
}

/* Save the next record sequence for this open file. */
static void kmsg_reader_set_seq(kmsg_reader_t *reader, uint64_t seq)
{
    __atomic_store_n(&reader->seq, seq, __ATOMIC_RELAXED);
}

/* Withdraw a prepared wait without sleeping; this also clears a wakeup that raced with the withdrawal. */
static void kmsg_wait_withdraw(void)
{
    (void)wait_queue_wait_timed(&kmsg_waitq, sched_ticks());
}

/* Parse a leading "<priority>" prefix; malformed prefixes stay part of the body. */
static size_t kmsg_parse_priority(const char *message, size_t size, uint8_t *level, uint8_t *facility)
{
    uint32_t priority = 0;
    size_t   i        = 1;
    bool     digits   = false;

    *level    = KLOG_DEFAULT_LEVEL;
    *facility = KMSG_USER_FACILITY;
    if (size < 3 || message[0] != '<') return 0;

    while (i < size && message[i] >= '0' && message[i] <= '9') {
        uint32_t digit = (uint32_t)(message[i] - '0');

        if (priority > (KMSG_PRIORITY_MAX - digit) / 10U) return 0;
        priority = (priority * 10U) + digit;
        digits   = true;
        i++;
    }
    if (!digits || i >= size || message[i] != '>') return 0;

    *level    = (uint8_t)(priority & 7U);
    *facility = (uint8_t)((priority >> 3) & 0xffU);
    if (!*facility) *facility = KMSG_USER_FACILITY;
    return i + 1;
}

/* Format the Linux /dev/kmsg record header in front of the verbatim body. */
static size_t kmsg_format_prefix(char *prefix, size_t prefix_size, const klog_record_t *record)
{
    unsigned int priority = ((unsigned int)record->facility << 3) | (unsigned int)(record->level & 7U);
    int          written  = snprintf(prefix, prefix_size, "%u,%llu,%llu,%c;", priority, (unsigned long long)record->seq, (unsigned long long)(record->timestamp_ns / 1000U),
                           (record->flags & KLOG_FLAG_CONTINUATION) ? 'c' : '-');

    if (written <= 0) return 0;
    size_t length = strlen(prefix);
    if (!length || length >= prefix_size) return 0;
    return length;
}

/* Read one complete record; a short buffer returns -EINVAL after consuming it. */
static int64_t kmsg_read_common(kmsg_reader_t *reader, uint64_t flags, void *buffer, size_t size, process_t *proc, bool user)
{
    int64_t result;
    if (!reader) return -EBADF;
    if (!buffer && size) return -EINVAL;
    if (!size) return 0;

    mutex_lock(&reader->lock);
    for (;;) {
        uint64_t seq;
        uint64_t first;
        uint64_t next;

        logbuf_sequence_range(&first, &next);
        seq = kmsg_reader_seq(reader);
        if (seq < first) {
            kmsg_reader_set_seq(reader, first);
            result = -EPIPE;
            break;
        }
        if (seq < next) {
            klog_record_t record;
            char          raw[KLOG_TEXT_MAX];
            char          prefix[KMSG_PREFIX_MAX];
            size_t        prefix_len;
            size_t        total;
            int           status = logbuf_read_record(seq, &record, raw, sizeof(raw));
            if (status == -ENOENT) continue; // overwritten after the range check; re-evaluate
            if (status == -ENOSPC) {
                kmsg_reader_set_seq(reader, record.seq + 1);
                result = -EIO;
                break;
            }
            if (status < 0) {
                result = -EIO;
                break;
            }

            prefix_len = kmsg_format_prefix(prefix, sizeof(prefix), &record);
            if (!prefix_len) {
                kmsg_reader_set_seq(reader, record.seq + 1);
                result = -EIO;
                break;
            }

            memcpy(reader->outbuf, prefix, prefix_len);
            total           = prefix_len;
            size_t text_len = record.text_len;
            if (text_len && raw[text_len - 1] == '\n') text_len--;
            static const char hex[] = "0123456789abcdef";
            for (size_t i = 0; i < text_len; i++) {
                unsigned char ch = (unsigned char)raw[i];
                if (ch < ' ' || ch >= 127 || ch == '\\') {
                    reader->outbuf[total++] = '\\';
                    reader->outbuf[total++] = 'x';
                    reader->outbuf[total++] = hex[ch >> 4];
                    reader->outbuf[total++] = hex[ch & 0x0f];
                } else {
                    reader->outbuf[total++] = (char)ch;
                }
            }
            reader->outbuf[total++] = '\n';
            kmsg_reader_set_seq(reader, record.seq + 1);
            if (total > size) {
                result = -EINVAL;
                break;
            }
            if (user) {
                if (copy_to_user_process_nofault_current(proc, buffer, reader->outbuf, total)) {
                    /* Fault in untouched user pages, then retry the snapshot copy. */
                    if (!user_access_ok_process(proc, buffer, total, 1) || copy_to_user_process_nofault_current(proc, buffer, reader->outbuf, total)) {
                        result = -EFAULT;
                        break;
                    }
                }
            } else {
                memcpy(buffer, reader->outbuf, total);
            }
            result = (int64_t)total;
            break;
        }
        if (flags & O_NONBLOCK) {
            result = -EAGAIN;
            break;
        }
        if (signal_has_interrupting_pending_current()) {
            result = -ERESTARTSYS;
            break;
        }

        /* Prepare the wait without the log lock, then re-check the sequence range. */
        wait_queue_prepare(&kmsg_waitq);
        if (signal_has_interrupting_pending_current()) {
            kmsg_wait_withdraw();
            result = -ERESTARTSYS;
            break;
        }

        logbuf_sequence_range(&first, &next);
        if (kmsg_reader_seq(reader) < first || kmsg_reader_seq(reader) < next) {
            kmsg_wait_withdraw();
            continue;
        }
        wait_queue_sleep();
    }
    mutex_unlock(&reader->lock);
    return result;
}

/* Read the next queued record into a kernel buffer. */
static int64_t kmsg_read(void *ctx, void *private_data, uint64_t flags, void *buffer, size_t offset, size_t size)
{
    (void)ctx;
    (void)offset;
    return kmsg_read_common(private_data, flags, buffer, size, NULL, false);
}

/* Read the next queued record directly into a user buffer. */
static int64_t kmsg_read_user(void *ctx, void *private_data, uint64_t flags, void *buffer, size_t offset, size_t size, struct process *proc)
{
    (void)ctx;
    (void)offset;
    return kmsg_read_common(private_data, flags, buffer, size, proc, true);
}

/* Report record readiness for this open file; writes are always accepted. */
static int kmsg_poll(void *ctx, void *private_data, uint64_t flags, size_t events)
{
    kmsg_reader_t *reader = private_data;
    uint64_t       first;
    uint64_t       next;
    uint64_t       seq;
    int            revents = 0;

    (void)ctx;
    (void)flags;
    if (!reader) return -EBADF;

    logbuf_sequence_range(&first, &next);
    seq = kmsg_reader_seq(reader);
    if (seq < first) {
        revents |= POLLERR;
    } else if (seq < next) {
        revents |= POLLIN | POLLRDNORM;
    }

    revents |= POLLOUT;
    return revents & (int)events;
}

/* Give every poll/select waiter a dedicated readiness source for this device. */
static vfs_poll_source_t *kmsg_poll_source_get(void *ctx, void *private_data)
{
    (void)ctx;
    (void)private_data;
    return &kmsg_poll_source;
}

/* Allocate an independent read cursor for this open file. */
static int kmsg_open(vfs_node_t node, uint64_t flags, void **private_data)
{
    kmsg_reader_t *reader;
    uint64_t       first = 0;
    uint64_t       next  = 0;

    (void)node;
    (void)flags;
    if (!private_data) return -EINVAL;

    reader = malloc(sizeof(*reader));
    if (!reader) return -ENOMEM;

    mutex_init(&reader->lock);
    logbuf_sequence_range(&first, &next);
    kmsg_reader_set_seq(reader, first);
    *private_data = reader;

    return 0;
}

/* Release the per-open read cursor. */
static void kmsg_release(vfs_node_t node, void *private_data)
{
    (void)node;
    free(private_data);
}

/* Wake blocked readers and pollers after the ring gained a record. */
static void kmsg_wakeup_readers(void)
{
    wait_queue_wake_all(&kmsg_waitq);
    vfs_poll_source_notify(&kmsg_poll_source, POLLIN | POLLRDNORM);
}

/* Parse, store and console-print one complete write buffer. */
static int64_t kmsg_write_message(char *message, size_t size)
{
    uint8_t     level;
    uint8_t     facility;
    size_t      prefix_len = kmsg_parse_priority(message, size, &level, &facility);
    const char *text       = message + prefix_len;
    size_t      text_len   = size - prefix_len;
    uint64_t    now        = timer_monotonic_ns();
    char        time_prefix[48];

    (void)snprintf(time_prefix, sizeof(time_prefix), "[%5llu.%06llu] ", (now / 1000000000), ((now / 1000) % 1000000));
    logbuf_store(level, facility, 0, now, text, text_len);
    printk("%s%s%s", time_prefix, text, (!text_len || text[text_len - 1] != '\n') ? "\n" : "");
    logbuf_notify();

    return (int64_t)size;
}

/* Write a kernel buffer to the log ring, honouring a "<priority>" prefix. */
static int64_t kmsg_write(void *ctx, void *private_data, uint64_t flags, const void *buffer, size_t offset, size_t size)
{
    char   *message;
    int64_t result;

    (void)ctx;
    (void)private_data;
    (void)flags;
    (void)offset;

    if (!buffer && size) return -EINVAL;
    if (!size) return 0;
    if (size > KLOG_TEXT_MAX) return -EINVAL;

    message = malloc(size + 1);
    if (!message) {
        plogk("kmsg: out of memory.\n");
        return -ENOMEM;
    }
    memcpy(message, buffer, size);
    message[size] = '\0';

    result = kmsg_write_message(message, size);
    free(message);
    return result;
}

/* Copy a whole user message first so a prefix is parsed across the entire write. */
static int64_t kmsg_write_user(void *ctx, void *private_data, uint64_t flags, const void *buffer, size_t offset, size_t size, struct process *proc)
{
    char   *message;
    int64_t result;

    (void)ctx;
    (void)private_data;
    (void)flags;
    (void)offset;

    if (!buffer && size) return -EINVAL;
    if (!size) return 0;
    if (size > KLOG_TEXT_MAX) return -EINVAL;

    message = malloc(size + 1);
    if (!message) {
        plogk("kmsg: out of memory.\n");
        return -ENOMEM;
    }
    if (copy_from_user_process_nofault_current(proc, message, buffer, size)) {
        if (!user_access_ok_process(proc, buffer, size, 0) || copy_from_user_process_nofault_current(proc, message, buffer, size)) {
            free(message);
            return -EFAULT;
        }
    }
    message[size] = '\0';

    result = kmsg_write_message(message, size);
    free(message);
    return result;
}

/* Register the /dev/kmsg character device. */
void kmsgdev_init(void)
{
    static const vfs_device_ops_t ops = {
        .open             = kmsg_open,
        .release          = kmsg_release,
        .file_read        = kmsg_read,
        .file_write       = kmsg_write,
        .file_read_user   = kmsg_read_user,
        .file_write_user  = kmsg_write_user,
        .file_poll        = kmsg_poll,
        .file_poll_source = kmsg_poll_source_get,
        .ctx              = NULL,
    };

    wait_queue_init(&kmsg_waitq);
    vfs_poll_source_init(&kmsg_poll_source);
    logbuf_set_notify_callback(kmsg_wakeup_readers);
    if (cdev_add("", "kmsg", KMSG_MAJOR, KMSG_MINOR, 1, file_stream, 0600, &ops) != EOK) plogk("chrdev: Cannot register /dev/kmsg\n");
}
