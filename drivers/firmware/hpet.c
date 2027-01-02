/*
 *
 *      hpet.c
 *      High-precision event timer
 *
 *      2025/2/16 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <drivers/firmware/apic.h>
#include <drivers/firmware/hpet.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clockevent.h>
#include <kernel/timer/clocksource.h>
#include <mem/hhdm.h>

/* HPET base address, counter period and periodic comparator state. */
static hpet_info_t           *hpet_addr;
static uint64_t               hpet_period_fs;
static uint16_t               hpet_min_tick;
static bool                   hpet_valid;
static volatile hpet_timer_t *tick_timer;
static uint32_t               tick_config;
static uint32_t               tick_period;

/* HPET counter and periodic comparator callbacks. */
static uint64_t hpet_read(void);
static bool     hpet_event_prepare(void);
static void     hpet_event_start(void);
static void     hpet_event_stop(void);

/* HPET clocksource descriptor. */
static clocksource_t hpet_source = {
    .name   = "hpet",
    .read   = hpet_read,
    .rating = CLOCK_RATING_HPET,
};

/* Global HPET clock event descriptor. */
static clockevent_t hpet_event = {
    .name    = "hpet-periodic",
    .rating  = CLOCKEVENT_RATING_HPET,
    .global  = true,
    .prepare = hpet_event_prepare,
    .start   = hpet_event_start,
    .stop    = hpet_event_stop,
};

/* Get the HPET structure. */
hpet_info_t *get_acpi_hpet(void)
{
    return hpet_addr;
}

/* Whether HPET is mapped, enabled and has a valid period. */
int hpet_available(void)
{
    return hpet_addr && hpet_period_fs && (hpet_addr->general_configuration & 1ULL);
}

/* HPET resolution rounded up to a whole nanosecond. */
uint64_t hpet_resolution_ns(void)
{
    return (hpet_period_fs + 999999ULL) / 1000000ULL;
}

/* Read the raw HPET main counter. */
static uint64_t hpet_read(void)
{
    return hpet_addr->main_counter_value;
}

/* Initialize high-precision event timer. */
void hpet_init(hpet_t *hpet)
{
    uint64_t caps, period_fs;

    if (!hpet || hpet->header.length < sizeof(*hpet) || hpet->base_address.address_space != 0 || !hpet->base_address.address) return;
    hpet_addr = phys_to_virt(hpet->base_address.address);
    caps      = hpet_addr->general_capabilities;
    period_fs = caps >> 32;

    if (!period_fs || period_fs > 100000000ULL) {
        plogk("hpet: invalid counter period %llu fs\n", period_fs);
        return;
    }
    plogk("hpet: HPET base mapped to virtual address %p\n", hpet_addr);
    hpet_period_fs = period_fs;
    hpet_min_tick  = hpet->clock_tick_unit;

    /* Stop the main counter before resetting it to zero. */
    hpet_addr->general_configuration &= ~1ULL;
    hpet_addr->main_counter_value = 0;
    hpet_addr->general_configuration |= 1ULL;

    plogk("hpet: HPET counter period = %llu fs (~%llu ns resolution)\n", hpet_period_fs, hpet_resolution_ns());
    plogk("hpet: HPET general configuration register set to 0x%08llx\n", hpet_addr->general_configuration);
}

/* Validate the HPET frequency and register its main counter. */
void hpet_register_clocksource(void)
{
    uint64_t measured, expected, error;
    if (!hpet_available()) return;

    /* COUNT_SIZE_CAP (bit 13) selects a 64-bit or 32-bit main counter. */
    hpet_source.mask = (hpet_addr->general_capabilities & (1U << 13)) ? UINT64_MAX : UINT32_MAX;

    /* Validate the HPET period against a platform reference when available. */
    measured = clocksource_calibrate(hpet_source.name, hpet_source.read);
    expected = 1000000000000000ULL / hpet_period_fs;
    error    = measured > expected ? measured - expected : expected - measured;
    if (measured && error > expected / 50) {
        plogk("hpet: measured %llu Hz disagrees with advertised %llu Hz, ignoring counter.\n", measured, expected);
        return;
    }

    /* Elapsed nanoseconds = counter delta * period_fs / 1,000,000. */
    hpet_valid = clocksource_register(&hpet_source, hpet_period_fs, 1000000ULL);
}

/* Reserve an idle periodic comparator and a supported I/O APIC input. */
static bool hpet_event_prepare(void)
{
    uint64_t period, start;
    unsigned count, first;

    if (!hpet_available()) return false;
    period = (1000000000000000ULL / hpet_period_fs + CONFIG_TIMER_HZ / 2) / CONFIG_TIMER_HZ;
    if (!period || period < hpet_min_tick || period > INT32_MAX) return false;

    /* Verify counter progress after the local timer calibration attempts. */
    start = hpet_read();
    for (unsigned i = 0; hpet_read() == start; i++) {
        if (i == 4096) return false;
        cpu_relax();
    }

    count = ((hpet_addr->general_capabilities >> 8) & 31) + 1;
    first = (hpet_addr->general_configuration & HPET_LEGACY_ROUTE) ? 2 : 0;
    for (unsigned i = first; i < count; i++) {
        volatile hpet_timer_t *timer = &hpet_addr->timers[i];
        uint64_t               caps  = timer->configuration_and_capability;
        int                    route;

        if ((caps & HPET_TIMER_ENABLE) || !(caps & HPET_TIMER_PERIODIC_CAP)) continue;
        route = ioapic_route_hpet(caps >> 32);
        if (route < 0) continue;

        tick_timer  = timer;
        tick_period = (uint32_t)period;
        tick_config = (uint32_t)caps & ~(HPET_TIMER_LEVEL | HPET_TIMER_ROUTE_MASK | HPET_TIMER_FSB);
        tick_config |= HPET_TIMER_PERIODIC | ((uint32_t)route << HPET_TIMER_ROUTE_SHIFT);
        if (caps & HPET_TIMER_64BIT) tick_config |= HPET_TIMER_32BIT;
        return true;
    }
    return false;
}

/* Program the first deadline and reload interval without resetting the main counter. */
static void hpet_event_start(void)
{
    volatile void *comparator = (volatile uint8_t *)tick_timer + offsetof(hpet_timer_t, comparator_value);

    mmio_write32(tick_timer, tick_config | HPET_TIMER_SETVAL);
    mmio_write32(comparator, (uint32_t)hpet_read() + tick_period);
    mmio_write32(comparator, tick_period);
    ioapic_timer_mask(0);
    mmio_write32(tick_timer, tick_config | HPET_TIMER_ENABLE);
}

/* Disable comparator interrupts while keeping the main counter running. */
static void hpet_event_stop(void)
{
    ioapic_timer_mask(1);
    mmio_write32(tick_timer, tick_config);
}

/* Register a periodic HPET comparator as a global tick candidate. */
void hpet_register_clockevent(void)
{
    if (hpet_valid) clockevent_register(&hpet_event);
}
