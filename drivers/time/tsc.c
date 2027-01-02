/*
 *
 *      tsc.c
 *      Time stamp counter
 *
 *      2025/10/29 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/cpuid.h>
#include <arch/misc/common.h>
#include <drivers/time/tsc.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clocksource.h>
#include <kernel/timer/timer.h>

/* TSC frequency and stability state. */
static uint64_t tsc_frequency;
static bool     tsc_stable;

/* TSC clocksource descriptor. */
static clocksource_t tsc_source = {
    .name   = "tsc",
    .read   = rdtsc_serialized,
    .mask   = UINT64_MAX,
    .rating = CLOCK_RATING_TSC,
};

/* Check whether the CPU supports an invariant TSC. */
static bool tsc_check_invariant(void)
{
    uint32_t eax, ebx, ecx, edx;

    cpuid(0x80000000, &eax, &ebx, &ecx, &edx);
    if (eax < 0x80000007U) return false;

    cpuid(0x80000007, &eax, &ebx, &ecx, &edx);
    return (edx & (1U << 8)) != 0;
}

/* Read the TSC frequency in Hz from CPUID leaf 0x15. */
static uint64_t tsc_cpuid_frequency(void)
{
    uint32_t eax, ebx, ecx, edx;
    uint64_t hz;

    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax < 0x15) return 0;
    cpuid_count(0x15, 0, &eax, &ebx, &ecx, &edx);
    if (!eax || !ebx || !ecx) return 0;
    hz = (uint64_t)ecx * ebx / eax;
    return hz >= 1000000ULL && hz <= 100000000000ULL ? hz : 0;
}

/* Return the TSC frequency in Hz. */
uint64_t tsc_get_cpu_frequency(void)
{
    return tsc_frequency;
}

/* Return the TSC frequency in Hz, or zero if deadline mode is unavailable. */
uint64_t tsc_deadline_frequency(void)
{
    return tsc_stable ? tsc_frequency : 0;
}

/* Determine the TSC frequency and register an invariant TSC as a clocksource. */
void tsc_init(void)
{
    if (!cpu_support_rdtsc()) return;

    tsc_frequency = tsc_cpuid_frequency();
    if (tsc_frequency)
        plogk("tsc: CPUID.15H reports %llu Hz\n", tsc_frequency);
    else
        tsc_frequency = clocksource_calibrate(tsc_source.name, tsc_source.read);

    if (!tsc_frequency || !tsc_check_invariant()) return;
    tsc_stable = clocksource_register(&tsc_source, TIMER_NSEC_PER_SEC, tsc_frequency);
}
