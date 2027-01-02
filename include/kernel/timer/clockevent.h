/*
 *
 *      clockevent.h
 *      Clock event device header file
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_CLOCKEVENT_H_
#define INCLUDE_CLOCKEVENT_H_

#include <libs/std/stdbool.h>

/* Clock event priority ratings. */
enum {
    CLOCKEVENT_RATING_PIT      = 100,
    CLOCKEVENT_RATING_HPET     = 200,
    CLOCKEVENT_RATING_PERIODIC = 300,
    CLOCKEVENT_RATING_DEADLINE = 400,
};

/* Scheduler tick device and its boot-time selection state. */
typedef struct clockevent {
        const char *name;
        unsigned    rating;
        bool        global;
        bool (*prepare)(void); // Probe and configure the device on the boot CPU.
        void (*start)(void);
        void (*rearm)(void); // NULL for a hardware periodic timer.
        void (*stop)(void);
        struct clockevent *next;
} clockevent_t;

/* Register a scheduler tick device in descending priority order. */
void clockevent_register(clockevent_t *event);

/* Select the highest-rated device that completes setup. */
bool clockevent_select(void);

/* Check whether a single device supplies ticks for all CPUs. */
bool clockevent_is_global(void);

/* Start the selected timer on the calling CPU. */
void clockevent_start(void);

/* Rearm a one-shot timer for the next scheduler tick. */
void clockevent_rearm(void);

/* Stop the selected timer on the calling CPU. */
void clockevent_stop(void);

#endif // INCLUDE_CLOCKEVENT_H_
