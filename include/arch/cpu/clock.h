/*
 *
 *      clock.h
 *      Platform clock initialization header file
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_CLOCK_H_
#define INCLUDE_CLOCK_H_

#include <libs/std/stdbool.h>

/* Register PIT channel 0 as a fallback reference counter. */
void pit_register_clocksource(void);

/* Check whether the free-running clock occupies the speaker channel. */
bool pit_channel2_reserved(void);

/* Initialize the monotonic clock, scheduler timer and wall clock. */
void clock_init(void);

#endif // INCLUDE_CLOCK_H_
