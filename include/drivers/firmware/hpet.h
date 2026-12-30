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

/* Returns the nanosecond value of the current time */
uint64_t nano_time(void);

/* HPET clocksource availability and resolution */
int      hpet_available(void);
uint64_t hpet_resolution_ns(void);

/* Get the HPET structure */
hpet_info_t *get_acpi_hpet(void);

/* Initialize high-precision event timer */
void hpet_init(hpet_t *hpet);

#endif // INCLUDE_HPET_H_
