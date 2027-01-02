/*
 *
 *      hpet.h
 *      High-precision event timer header file
 *
 *      2025/2/16 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_HPET_H_
#define INCLUDE_HPET_H_

#include <drivers/firmware/acpi.h>

/* HPET global configuration and timer capabilities. */
#define HPET_LEGACY_ROUTE       (1U << 1)
#define HPET_TIMER_LEVEL        (1U << 1)
#define HPET_TIMER_ENABLE       (1U << 2)
#define HPET_TIMER_PERIODIC     (1U << 3)
#define HPET_TIMER_PERIODIC_CAP (1U << 4)
#define HPET_TIMER_64BIT        (1U << 5)
#define HPET_TIMER_SETVAL       (1U << 6)
#define HPET_TIMER_32BIT        (1U << 8)
#define HPET_TIMER_ROUTE_SHIFT  9
#define HPET_TIMER_ROUTE_MASK   (31U << HPET_TIMER_ROUTE_SHIFT)
#define HPET_TIMER_FSB          (1U << 14)

typedef struct {
        acpi_sdt_header_t header;
        uint32_t          event_block_id;
        generic_address_t base_address;
        uint16_t          clock_tick_unit;
        uint8_t           page_oem_flags;
} __attribute__((packed)) hpet_t;

typedef struct {
        uint64_t configuration_and_capability;
        uint64_t comparator_value;
        uint64_t fsb_interrupt_route;
        uint64_t unused;
} __attribute__((packed)) hpet_timer_t;

typedef struct {
        uint64_t     general_capabilities;
        uint64_t     reserved_0;
        uint64_t     general_configuration;
        uint64_t     reserved_1;
        uint64_t     general_intrrupt_status;
        uint8_t      reserved_3[0xc8];
        uint64_t     main_counter_value;
        uint64_t     reserved_4;
        hpet_timer_t timers[];
} __attribute__((packed)) volatile hpet_info_t;

/* Get the HPET structure */
hpet_info_t *get_acpi_hpet(void);

/* Check whether the HPET is enabled and has a valid period. */
int hpet_available(void);

/* Return the counter resolution rounded up to whole nanoseconds. */
uint64_t hpet_resolution_ns(void);

/* Initialize high-precision event timer */
void hpet_init(hpet_t *hpet);

/* Validate the HPET frequency and register its main counter. */
void hpet_register_clocksource(void);

/* Register a periodic HPET comparator as a global tick candidate. */
void hpet_register_clockevent(void);

#endif // INCLUDE_HPET_H_
