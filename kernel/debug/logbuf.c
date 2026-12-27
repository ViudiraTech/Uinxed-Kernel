/*
 *
 *      logbuf.c
 *      Kernel log ring buffer
 *
 *      2026/12/26 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <kernel/cmdline/cmdline.h>
#include <kernel/debug/logbuf.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <sync/spin_lock.h>

static uint8_t    klog_boot_buffer[KLOG_BOOT_BUF_LEN];
static uint8_t   *klog_buffer   = klog_boot_buffer;
static size_t     klog_capacity = KLOG_BOOT_BUF_LEN;
static size_t     klog_head;  // offset of the oldest retained record
static size_t     klog_used;  // bytes occupied by retained records
static size_t     klog_count; // number of retained records
static uint64_t   klog_next_seq;
static spinlock_t klog_lock;

/* 0 = not configured yet, 1 = configuration in progress, 2 = configured. */
static uint32_t        klog_init_state;
static uint64_t        klog_notify_generation;
static uint64_t        klog_notify_handled;
static logbuf_notify_t klog_notify_callback;

static void logbuf_init(void);

/* Rounded size of one record, including its header and body. */
static size_t klog_entry_size(size_t text_len)
{
    return (sizeof(klog_entry_t) + text_len + KLOG_ALIGNMENT - 1) & ~(size_t)(KLOG_ALIGNMENT - 1);
}

/* Copy bytes out of a ring, splitting at the end of the backing store. */
static void klog_copy_from_ring(const uint8_t *buffer, size_t capacity, size_t offset, void *destination, size_t length)
{
    size_t first;

    if (!length) return;
    first = capacity - offset;
    if (first > length) first = length;
    memcpy(destination, buffer + offset, first);
    if (length > first) memcpy((uint8_t *)destination + first, buffer, length - first);
}

/* Copy bytes into a ring, splitting at the end of the backing store. */
static void klog_copy_to_ring(uint8_t *buffer, size_t capacity, size_t offset, const void *source, size_t length)
{
    size_t first;

    if (!length) return;
    first = capacity - offset;
    if (first > length) first = length;
    memcpy(buffer + offset, source, first);
    if (length > first) memcpy(buffer, (const uint8_t *)source + first, length - first);
}

/* Read one record header from a ring. */
static void klog_read_entry(const uint8_t *buffer, size_t capacity, size_t offset, klog_entry_t *entry)
{
    klog_copy_from_ring(buffer, capacity, offset, entry, sizeof(*entry));
}

/* The sequence number of the oldest retained record; caller holds klog_lock. */
static uint64_t klog_first_seq_locked(void)
{
    return klog_next_seq - (uint64_t)klog_count;
}

/* Move retained records into a new ring, dropping the oldest and truncating to fit. */
static void klog_rebuild_ring(uint8_t *buffer, size_t capacity)
{
    uint8_t *old_buffer   = klog_buffer;
    size_t   old_capacity = klog_capacity;
    size_t   old_count    = klog_count;
    size_t   old_offset   = klog_head;
    size_t   new_head     = 0;
    size_t   new_used     = 0;
    size_t   new_count    = 0;
    uint64_t next_seq     = klog_next_seq;
    uint8_t  body[KLOG_TEXT_MAX];

    for (size_t i = 0; i < old_count; i++) {
        klog_entry_t entry;
        size_t       old_size;
        size_t       text_len;
        size_t       size;

        klog_read_entry(old_buffer, old_capacity, old_offset, &entry);
        old_size = klog_entry_size(entry.text_len);
        if (!old_size || old_size > klog_used) break;

        text_len = entry.text_len;
        if (text_len > KLOG_TEXT_MAX) text_len = KLOG_TEXT_MAX;
        if (text_len > capacity - sizeof(klog_entry_t)) text_len = capacity - sizeof(klog_entry_t);
        size = klog_entry_size(text_len);

        while (new_used + size > capacity && new_used > 0) {
            klog_entry_t oldest;

            klog_read_entry(buffer, capacity, new_head, &oldest);
            size_t oldest_size = klog_entry_size(oldest.text_len);
            if (!oldest_size || oldest_size > new_used) {
                new_head  = 0;
                new_used  = 0;
                new_count = 0;
                break;
            }
            new_head = (new_head + oldest_size) % capacity;
            new_used -= oldest_size;
            new_count--;
        }
        if (!new_used) new_head = 0;

        size_t tail    = (new_head + new_used) % capacity;
        entry.text_len = (uint32_t)text_len;
        entry.reserved = 0;
        klog_copy_to_ring(buffer, capacity, tail, &entry, sizeof(entry));
        if (text_len) {
            klog_copy_from_ring(old_buffer, old_capacity, (old_offset + sizeof(klog_entry_t)) % old_capacity, body, text_len);
            klog_copy_to_ring(buffer, capacity, (tail + sizeof(klog_entry_t)) % capacity, body, text_len);
        }

        new_used += size;
        new_count++;
        old_offset = (old_offset + old_size) % old_capacity;
    }

    klog_buffer   = buffer;
    klog_capacity = capacity;
    klog_head     = new_head;
    klog_used     = new_used;
    klog_count    = new_count;
    klog_next_seq = next_seq;
}

/* Parse a decimal byte count with an optional K/M/G suffix and optional B/iB. */
static bool klog_parse_size(const char *value, size_t *result)
{
    uint64_t amount     = 0;
    uint64_t multiplier = 1;
    size_t   i          = 0;

    if (!value || value[0] < '0' || value[0] > '9') return false;
    while (value[i] >= '0' && value[i] <= '9') {
        unsigned int digit = (unsigned int)(value[i] - '0');

        if (amount > (UINT64_MAX - digit) / 10) return false;
        amount = (amount * 10) + digit;
        i++;
    }
    if (value[i] == 'k' || value[i] == 'K') {
        multiplier = 1024ULL;
        i++;
        if (value[i] == 'i' || value[i] == 'I') {
            if (value[i + 1] != 'b' && value[i + 1] != 'B') return false;
            i += 2;
        } else if (value[i] == 'b' || value[i] == 'B') {
            i++;
        }
    } else if (value[i] == 'm' || value[i] == 'M') {
        multiplier = 1024ULL * 1024ULL;
        i++;
        if (value[i] == 'i' || value[i] == 'I') {
            if (value[i + 1] != 'b' && value[i + 1] != 'B') return false;
            i += 2;
        } else if (value[i] == 'b' || value[i] == 'B') {
            i++;
        }
    } else if (value[i] == 'g' || value[i] == 'G') {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
        i++;
        if (value[i] == 'i' || value[i] == 'I') {
            if (value[i + 1] != 'b' && value[i + 1] != 'B') return false;
            i += 2;
        } else if (value[i] == 'b' || value[i] == 'B') {
            i++;
        }
    } else if (value[i] == 'b' || value[i] == 'B') {
        i++;
    }
    if (value[i] != '\0') return false;
    if (!amount || amount > UINT64_MAX / multiplier) return false;

    *result = (size_t)(amount * multiplier);
    return true;
}

/* True once the configured ring is active (or the boot ring was adopted as the final ring). */
static bool logbuf_is_initialized(void)
{
    return __atomic_load_n(&klog_init_state, __ATOMIC_ACQUIRE) == 2U;
}

/* Configure the ring on first use; every public logbuf operation calls this. */
static void logbuf_ensure_initialized(void)
{
    if (!logbuf_is_initialized()) logbuf_init();
}

/* Configure the ring on first use; early callers keep using the boot ring. */
static void logbuf_init(void)
{
    char        option[64];
    const char *value;
    size_t      requested = CONFIG_LOG_BUF_LEN;
    size_t      command_size;
    uint8_t    *fresh;
    uint8_t    *old_buffer;
    uint64_t    rflags;
    uint32_t    expected = 0;

    if (!__atomic_compare_exchange_n(&klog_init_state, &expected, 1U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    value = cmdline_get_option("log_buf_len", option, sizeof(option));
    if (value && klog_parse_size(value, &command_size)) requested = command_size;

    /* Record sizes are aligned, so leave the tail padding out of the usable capacity. */
    requested &= ~(size_t)(KLOG_ALIGNMENT - 1);
    if (requested < sizeof(klog_entry_t) + KLOG_ALIGNMENT) requested = sizeof(klog_entry_t) + KLOG_ALIGNMENT;
    if (requested == klog_capacity) {
        __atomic_store_n(&klog_init_state, 2U, __ATOMIC_RELEASE);
        return;
    }

    fresh = malloc(requested);
    if (!fresh) {
        /* malloc() returns NULL before heap_init(); retry on the next log. */
        if (heap_validate() == -EINVAL) {
            __atomic_store_n(&klog_init_state, 0U, __ATOMIC_RELEASE);
            return;
        }
        plogk("logbuf: Cannot allocate %zu bytes for the kernel log buffer; keeping %zu bytes.\n", requested, klog_capacity);
        __atomic_store_n(&klog_init_state, 2U, __ATOMIC_RELEASE);
        return;
    }

    rflags     = spin_lock_irqsave(&klog_lock);
    old_buffer = klog_buffer;
    klog_rebuild_ring(fresh, requested);
    spin_unlock_irqrestore(&klog_lock, rflags);

    if (old_buffer != klog_boot_buffer) free(old_buffer);
    __atomic_store_n(&klog_init_state, 2U, __ATOMIC_RELEASE);
}

/* Store the verbatim message body and its metadata. */
void logbuf_store(uint8_t level, uint8_t facility, uint8_t flags, uint64_t timestamp_ns, const char *text, size_t text_len)
{
    klog_entry_t entry;
    size_t       max_text;
    size_t       entry_size;
    size_t       tail;
    uint64_t     rflags;

    logbuf_ensure_initialized();
    if (!text && text_len) return;
    if (!text) text_len = 0;
    if (text_len > KLOG_TEXT_MAX) text_len = KLOG_TEXT_MAX;

    rflags = spin_lock_irqsave(&klog_lock);
    if (klog_capacity < sizeof(klog_entry_t) + KLOG_ALIGNMENT) {
        spin_unlock_irqrestore(&klog_lock, rflags);
        return;
    }

    max_text = klog_capacity - sizeof(klog_entry_t);
    if (text_len > max_text) text_len = max_text;
    entry_size = klog_entry_size(text_len);

    /* Make room by retiring complete oldest records. */
    while (klog_used + entry_size > klog_capacity && klog_used > 0) {
        klog_entry_t oldest;
        size_t       oldest_size;

        klog_read_entry(klog_buffer, klog_capacity, klog_head, &oldest);
        oldest_size = klog_entry_size(oldest.text_len);
        if (!oldest_size || oldest_size > klog_used) {
            klog_head  = 0;
            klog_used  = 0;
            klog_count = 0;
            break;
        }
        klog_head = (klog_head + oldest_size) % klog_capacity;
        klog_used -= oldest_size;
        klog_count--;
    }
    if (!klog_used) klog_head = 0;

    tail               = (klog_head + klog_used) % klog_capacity;
    entry.seq          = klog_next_seq;
    entry.timestamp_ns = timestamp_ns;
    entry.text_len     = (uint32_t)text_len;
    entry.level        = level & 7U;
    entry.facility     = facility;
    entry.flags        = flags;
    entry.reserved     = 0;

    klog_copy_to_ring(klog_buffer, klog_capacity, tail, &entry, sizeof(entry));
    if (text_len) klog_copy_to_ring(klog_buffer, klog_capacity, (tail + sizeof(klog_entry_t)) % klog_capacity, text, text_len);

    klog_used += entry_size;
    klog_count++;
    klog_next_seq++;

    __atomic_add_fetch(&klog_notify_generation, 1, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&klog_lock, rflags);
}

/* Return the retained sequence range [first, next). */
void logbuf_sequence_range(uint64_t *first, uint64_t *next)
{
    logbuf_ensure_initialized();
    uint64_t rflags = spin_lock_irqsave(&klog_lock);

    if (first) *first = klog_first_seq_locked();
    if (next) *next = klog_next_seq;
    spin_unlock_irqrestore(&klog_lock, rflags);
}

/* Copy one retained record and its metadata. */
int logbuf_read_record(uint64_t seq, klog_record_t *record, char *text, size_t capacity)
{
    logbuf_ensure_initialized();
    uint64_t rflags;
    size_t   offset;
    int      result = -ENOENT;

    if (!record) return -EINVAL;
    if (!text && capacity) return -EINVAL;

    rflags = spin_lock_irqsave(&klog_lock);
    if (klog_count && seq >= klog_first_seq_locked() && seq < klog_next_seq) {
        offset = klog_head;
        for (size_t i = 0; i < klog_count; i++) {
            klog_entry_t entry;
            size_t       entry_size;

            klog_read_entry(klog_buffer, klog_capacity, offset, &entry);
            entry_size = klog_entry_size(entry.text_len);
            if (!entry_size || entry_size > klog_used) break;
            if (entry.seq == seq) {
                record->seq          = entry.seq;
                record->timestamp_ns = entry.timestamp_ns;
                record->text_len     = entry.text_len;
                record->level        = entry.level;
                record->facility     = entry.facility;
                record->flags        = entry.flags;
                if (capacity < entry.text_len) {
                    result = -ENOSPC;
                } else {
                    if (entry.text_len) klog_copy_from_ring(klog_buffer, klog_capacity, (offset + sizeof(klog_entry_t)) % klog_capacity, text, entry.text_len);
                    result = 0;
                }
                break;
            }
            if (entry.seq > seq) break;
            offset = (offset + entry_size) % klog_capacity;
        }
    }
    spin_unlock_irqrestore(&klog_lock, rflags);
    return result;
}

/* Register the wakeup callback invoked for newly stored records. */
void logbuf_set_notify_callback(logbuf_notify_t callback)
{
    logbuf_ensure_initialized();
    __atomic_store_n(&klog_notify_callback, callback, __ATOMIC_RELEASE);
}

/* Deliver one pending notification from process context. */
void logbuf_notify(void)
{
    logbuf_ensure_initialized();
    uint64_t        generation;
    uint64_t        handled;
    logbuf_notify_t callback;

    generation = __atomic_load_n(&klog_notify_generation, __ATOMIC_ACQUIRE);
    handled    = __atomic_load_n(&klog_notify_handled, __ATOMIC_RELAXED);
    if (generation == handled) return;
    if (!__atomic_compare_exchange_n(&klog_notify_handled, &handled, generation, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    callback = __atomic_load_n(&klog_notify_callback, __ATOMIC_ACQUIRE);
    if (callback) callback();
}

/* Return the usable ring capacity in bytes. */
size_t logbuf_size(void)
{
    logbuf_ensure_initialized();
    uint64_t rflags   = spin_lock_irqsave(&klog_lock);
    size_t   capacity = klog_capacity;
    spin_unlock_irqrestore(&klog_lock, rflags);
    return capacity;
}
