/*
 *
 *      clocksource.c
 *      Clock source selection, calibration and counter conversion
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clocksource.h>
#include <kernel/timer/timer.h>

/* Clocksource calibration window and watchdog stall threshold. */
#define CALIBRATION_NS       5000000ULL
#define WATCHDOG_STALL_TICKS 8U

/* The active counter heads the list of clocksources in descending rating order. */
static clocksource_t *sources;

/* Last monotonic timestamp and consecutive stalled ticks on CPU 0. */
static uint64_t watchdog_last_ns;
static unsigned watchdog_stalled_ticks;

/* Acquire the current counter and its initialized epoch. */
static clocksource_t *current_source(void)
{
    return __atomic_load_n(&sources, __ATOMIC_ACQUIRE);
}

/* Read the counter and extend wrapped values to 64 bits. */
static uint64_t read_cycles(clocksource_t *source)
{
    uint64_t last;

    if (source->mask == UINT64_MAX) return source->read();
    last = __atomic_load_n(&source->extended, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t delta = (source->read() - last) & source->mask;
        uint64_t next  = last + delta;
        if (!delta || delta > source->mask / 2) return last;
        if (__atomic_compare_exchange_n(&source->extended, &last, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return next;
    }
}

/* Convert counter cycles to nanoseconds, saturating at UINT64_MAX. */
static uint64_t cycles_to_ns(clocksource_t *source, uint64_t cycles)
{
    __uint128_t ns = ((__uint128_t)cycles * source->ns_per_cycle_q32) >> 32;
    return ns > UINT64_MAX ? UINT64_MAX : (uint64_t)ns;
}

/* Read boot-relative nanoseconds from the active counter. */
uint64_t clocksource_read_ns(void)
{
    clocksource_t *source = current_source();
    uint64_t       cycles, elapsed;

    if (!source) return 0;
    cycles  = read_cycles(source);
    elapsed = cycles > source->epoch_cycles ? cycles_to_ns(source, cycles - source->epoch_cycles) : 0;
    return elapsed > UINT64_MAX - source->epoch_ns ? UINT64_MAX : source->epoch_ns + elapsed;
}

/* Return the active counter resolution in nanoseconds, or zero if unavailable. */
uint64_t clocksource_resolution_ns(void)
{
    clocksource_t *source = current_source();
    return source ? source->resolution_ns : 0;
}

/* Align the new counter epoch with the previous counter and publish it. */
static void select_source(clocksource_t *source)
{
    if (source) {
        uint64_t before = clocksource_read_ns();
        uint64_t after;

        source->epoch_cycles = source->read() & source->mask;
        source->extended     = source->epoch_cycles;
        after                = clocksource_read_ns();
        source->epoch_ns     = after > before ? before + ((after - before) / 2) : before;
        if (source->epoch_ns < watchdog_last_ns) source->epoch_ns = watchdog_last_ns;
    }
    __atomic_store_n(&sources, source, __ATOMIC_RELEASE);
    if (source)
        plogk("clocksource: selected %s (%llu ns resolution)\n", source->name, source->resolution_ns);
    else
        plogk("clocksource: no working counter remains.\n");
}

/* Check whether the counter advances between reads. */
static bool advancing(clocksource_t *source)
{
    uint64_t start = source->read();
    for (unsigned i = 0; i < 4096; i++) {
        uint64_t delta = (source->read() - start) & source->mask;
        if (delta) return delta <= source->mask / 2;
        cpu_relax();
    }
    return false;
}

/* Register a clocksource and select the highest-rated counter. */
bool clocksource_register(clocksource_t *source, uint64_t numerator, uint64_t denominator)
{
    clocksource_t *head = current_source(), *prev = NULL;

    if (!source || !source->name || !source->read || !source->mask || (source->mask & (source->mask + 1))) return false;
    if (!numerator || numerator > UINT32_MAX || !denominator || denominator > (numerator << 32)) return false;
    for (clocksource_t *s = head; s; s = s->next)
        if (s == source || s->read == source->read) return false;

    if (!advancing(source)) {
        plogk("clocksource: %s counter not advancing.\n", source->name);
        return false;
    }

    /* The counter period is numerator / denominator nanoseconds in Q32 format. */
    source->ns_per_cycle_q32 = (numerator << 32) / denominator;
    source->resolution_ns    = (numerator / denominator) + (numerator % denominator != 0);

    /* Keep lower-ranked counters for calibration retries and failover. */
    for (clocksource_t *s = head; s && s->rating >= source->rating; s = s->next) prev = s;
    source->next = prev ? prev->next : head;
    if (prev)
        prev->next = source;
    else
        select_source(source);
    return true;
}

/* Release a standby counter for reuse by a boot-time clock event device. */
bool clocksource_release(clocksource_t *source)
{
    clocksource_t *head = current_source();

    if (!source || head == source) return false;
    for (clocksource_t *prev = head; prev; prev = prev->next) {
        if (prev->next != source) continue;
        prev->next   = source->next;
        source->next = NULL;
        break;
    }
    return true;
}

/* Switch to the next clocksource if the active counter stalls. */
void clocksource_watchdog(uint64_t now)
{
    clocksource_t *source = current_source();

    if (!source) return;
    if (now != watchdog_last_ns) {
        watchdog_last_ns       = now;
        watchdog_stalled_ticks = 0;
    } else if (++watchdog_stalled_ticks >= WATCHDOG_STALL_TICKS) {
        watchdog_stalled_ticks = 0;
        select_source(source->next);
    }
}

/* Measure one frequency sample in Hz against the reference counter. */
static uint64_t sample_frequency(clocksource_t *ref, clock_read_t read)
{
    uint64_t start      = ref->read();
    uint64_t first      = read();
    uint64_t last       = ref->read();
    uint64_t first_span = (last - start) & ref->mask;
    unsigned stalled    = 0;

    if (cycles_to_ns(ref, first_span) > CALIBRATION_NS / 100) return 0;
    for (unsigned i = 0; i < 1000000; i++) {
        uint64_t now = ref->read();
        if (now == last) {
            if (++stalled >= 4096) return 0;
        } else {
            last    = now;
            stalled = 0;
        }
        if (cycles_to_ns(ref, (now - start) & ref->mask) >= CALIBRATION_NS) {
            uint64_t cycles, elapsed;
            uint64_t end       = read();
            uint64_t last_span = (ref->read() - now) & ref->mask;
            if (cycles_to_ns(ref, last_span) > CALIBRATION_NS / 100 || end <= first) return 0;

            /* Use the midpoint of each bracket to cancel counter access latency. */
            cycles  = ((now - start) & ref->mask) - (first_span / 2) + (last_span / 2);
            elapsed = cycles_to_ns(ref, cycles);

            /* Accepts longer intervals when the counter remains unambiguous. */
            if (cycles > ref->mask / 2 || elapsed < CALIBRATION_NS / 2 || elapsed > CALIBRATION_NS * 4) return 0;
            if (end - first > UINT64_MAX / TIMER_NSEC_PER_SEC) return 0;
            return (end - first) * TIMER_NSEC_PER_SEC / elapsed;
        }
        cpu_relax();
    }
    return 0;
}

/* Return the calibrated counter frequency in Hz, or zero on failure. */
uint64_t clocksource_calibrate(const char *name, clock_read_t read)
{
    if (!read) return 0;
    for (clocksource_t *ref = current_source(); ref; ref = ref->next) {
        uint64_t samples[5];
        unsigned count = 0;
        if (ref->read == read) continue;
        for (unsigned i = 0; i < 10 && count < 5; i++) {
            uint64_t median;
            unsigned j, matches = 0;
            uint64_t hz = sample_frequency(ref, read);

            /* Extend narrow counters between samples even when calibration fails. */
            if (ref->mask < UINT32_MAX && ref == current_source()) (void)read_cycles(ref);
            if (!hz) continue;
            j = count++;
            while (j && samples[j - 1] > hz) {
                samples[j] = samples[j - 1];
                j--;
            }
            samples[j] = hz;

            /* Selects the median from consistent samples. */
            if (count != 3 && count != 5) continue;
            median = samples[count / 2];
            for (unsigned k = 0; k < count; k++) {
                uint64_t diff = samples[k] > median ? samples[k] - median : median - samples[k];
                if (diff <= median / 100) matches++;
            }
            if (matches > count / 2) {
                plogk("clocksource: %s calibrated against %s at %llu Hz\n", name, ref->name, median);
                return median;
            }
        }
        plogk("clocksource: %s calibration against %s failed.\n", name, ref->name);
        if (ref == current_source() && !advancing(ref)) select_source(ref->next);
    }
    return 0;
}
