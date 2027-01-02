/*
 *
 *      clockevent.c
 *      Clock event device selection and timer control
 *
 *      2027/1/1 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <kernel/debug/printk.h>
#include <kernel/timer/clockevent.h>

/* Boot-time candidates and the selected scheduler tick device. */
static clockevent_t       *events;
static const clockevent_t *tick_event;

/* Register a scheduler tick device in descending priority order. */
void clockevent_register(clockevent_t *event)
{
    clockevent_t **slot = &events;

    if (tick_event || !event || !event->name || !event->start || !event->stop) return;
    while (*slot && (*slot)->rating >= event->rating) {
        if (*slot == event) return;
        slot = &(*slot)->next;
    }
    event->next = *slot;
    *slot       = event;
}

/* Select the highest-rated device that completes setup. */
bool clockevent_select(void)
{
    if (tick_event) return true;
    for (clockevent_t *event = events; event; event = event->next) {
        if (event->prepare && !event->prepare()) {
            plogk("clockevent: %s unavailable.\n", event->name);
            continue;
        }
        tick_event = event;
        plogk("clockevent: selected %s (%u Hz)\n", event->name, CONFIG_TIMER_HZ);
        return true;
    }
    return false;
}

/* Check whether a single device supplies ticks for all CPUs. */
bool clockevent_is_global(void)
{
    return tick_event && tick_event->global;
}

/* Start the selected timer on the calling CPU. */
void clockevent_start(void)
{
    tick_event->start();
}

/* Rearm a one-shot timer for the next scheduler tick. */
void clockevent_rearm(void)
{
    if (tick_event->rearm) tick_event->rearm();
}

/* Stop the selected timer on the calling CPU. */
void clockevent_stop(void)
{
    if (tick_event) tick_event->stop();
}
