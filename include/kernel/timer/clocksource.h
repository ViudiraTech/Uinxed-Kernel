/*
 *
 *      clocksource.h
 *      Clock source header file
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_CLOCKSOURCE_H_
#define INCLUDE_CLOCKSOURCE_H_

#include <libs/std/stdbool.h>
#include <libs/std/stdint.h>

/* Clocksource counter read callback. */
typedef uint64_t (*clock_read_t)(void);

/* Clocksource priority ratings. */
enum {
    CLOCK_RATING_PIT     = 100,
    CLOCK_RATING_ACPI_PM = 200,
    CLOCK_RATING_HPET    = 300,
    CLOCK_RATING_TSC     = 400,
};

/* Hardware clocksource descriptor and timekeeping state. */
typedef struct clocksource {
        const char  *name;
        clock_read_t read;
        uint64_t     mask;
        unsigned     rating;

        /* Conversion, counter extension and selection state. */
        uint64_t            ns_per_cycle_q32;
        uint64_t            resolution_ns;
        uint64_t            epoch_cycles;
        uint64_t            epoch_ns;
        uint64_t            extended;
        struct clocksource *next;
} clocksource_t;

/* Read boot-relative nanoseconds from the active counter. */
uint64_t clocksource_read_ns(void);

/* Return the active counter resolution in nanoseconds, or zero if unavailable. */
uint64_t clocksource_resolution_ns(void);

/* Register a clocksource with a period of numerator / denominator nanoseconds. */
bool clocksource_register(clocksource_t *source, uint64_t numerator, uint64_t denominator);

/* Release a standby counter for reuse by a boot-time clock event device. */
bool clocksource_release(clocksource_t *source);

/* Return the calibrated counter frequency in Hz, or zero on failure. */
uint64_t clocksource_calibrate(const char *name, clock_read_t read);

/* Switch to the next clocksource if the active counter stalls. */
void clocksource_watchdog(uint64_t now);

#endif // INCLUDE_CLOCKSOURCE_H_
