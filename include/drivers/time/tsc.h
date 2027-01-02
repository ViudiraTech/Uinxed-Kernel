/*
 *
 *      tsc.h
 *      Time stamp counter header file
 *
 *      2025/10/29 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_TSC_H_
#define INCLUDE_TSC_H_

#include <libs/std/stdint.h>

/* Return the TSC frequency in Hz. */
uint64_t tsc_get_cpu_frequency(void);

/* Return the TSC frequency in Hz, or zero if deadline mode is unavailable. */
uint64_t tsc_deadline_frequency(void);

/* Determine the TSC frequency and register an invariant TSC as a clocksource. */
void tsc_init(void);

#endif // INCLUDE_TSC_H_
