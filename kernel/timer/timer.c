/*
 *
 *      timer.c
 *      Timer
 *
 *      2025/2/17 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/smp.h>
#include <arch/misc/common.h>
#include <drivers/gpu/drm/drm_device.h>
#include <drivers/tty/tty.h>
#include <kernel/debug/logbuf.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clocksource.h>
#include <kernel/timer/timer.h>
#include <kernel/timer/timerfd.h>
#include <net/core/netdev.h>
#include <process/kthread.h>
#include <process/process.h>
#include <process/sched.h>
#include <sync/signal.h>

/* Monotonic time and realtime offset. */
static uint64_t floor_ns;
static int64_t  timer_realtime_base_ns;

/* Deferred timer work. */
static uint64_t     net_timer_last_tick;
static wait_queue_t timer_deferred_wait;
static spinlock_t   timer_deferred_lock;
static bool         timer_deferred_pending;
static bool         timer_deferred_registered;
static uint64_t     timer_deferred_last_tick;

/* Check whether the given clock ID and flags support sleeping */
bool timer_clock_sleep_supported(uint64_t clockid, uint64_t flags)
{
    return (clockid == TIMER_CLOCK_REALTIME || clockid == TIMER_CLOCK_MONOTONIC || clockid == TIMER_CLOCK_BOOTTIME) && (flags == 0 || flags == TIMER_ABSTIME);
}

/* Convert a timespec to nanoseconds, validating the input range */
bool timer_timespec_to_ns(const linux_timespec_t *ts, uint64_t *ns)
{
    if (!ts || !ns || ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= (int64_t)TIMER_NSEC_PER_SEC) return false;
    if ((uint64_t)ts->tv_sec > (UINT64_MAX - (uint64_t)ts->tv_nsec) / TIMER_NSEC_PER_SEC) return false;

    *ns = ((uint64_t)ts->tv_sec * TIMER_NSEC_PER_SEC) + (uint64_t)ts->tv_nsec;
    return true;
}

/* Convert nanoseconds to timer ticks, rounding up */
uint64_t timer_ns_to_ticks_ceil(uint64_t ns)
{
    return (ns / TIMER_TICK_NS) + (ns % TIMER_TICK_NS != 0);
}

/* Convert timer ticks to nanoseconds */
uint64_t timer_ticks_to_ns(uint64_t ticks)
{
    return ticks > UINT64_MAX / TIMER_TICK_NS ? UINT64_MAX : ticks * TIMER_TICK_NS;
}

/* Convert timer ticks to user-space ticks */
uint64_t timer_ticks_to_user_ticks(uint64_t ticks)
{
    uint64_t seconds = ticks / CONFIG_TIMER_HZ;
    uint64_t rest    = ticks % CONFIG_TIMER_HZ;
    if (seconds > UINT64_MAX / TIMER_USER_HZ) return UINT64_MAX;
    return (seconds * TIMER_USER_HZ) + (rest * TIMER_USER_HZ / CONFIG_TIMER_HZ);
}

/* Convert nanoseconds to a timespec */
linux_timespec_t timer_ns_to_timespec(uint64_t ns)
{
    linux_timespec_t ts = {
        .tv_sec  = (int64_t)(ns / TIMER_NSEC_PER_SEC),
        .tv_nsec = (int64_t)(ns % TIMER_NSEC_PER_SEC),
    };
    return ts;
}

/* Compute the sleep duration and tick count for a sleep request */
bool timer_sleep_duration(const linux_timespec_t *request, uint64_t now_ns, bool absolute, uint64_t *duration_ns, uint64_t *ticks)
{
    uint64_t request_ns;
    if (!duration_ns || !ticks || !timer_timespec_to_ns(request, &request_ns)) return false;

    if (absolute) {
        *duration_ns = (request_ns > now_ns) ? request_ns - now_ns : 0;
    } else {
        *duration_ns = request_ns;
    }
    *ticks = timer_ns_to_ticks_ceil(*duration_ns);
    return true;
}

/* Run the deferred timer bottom-half: TTY/timerfd flush, interval timers, vblank and network ticks. */
static void timer_deferred_service(void)
{
    logbuf_notify();
    tty_deferred_flush();
    timerfd_tick();

    uint64_t now = sched_ticks();
    signal_itimer_real_tick(now);
    drm_vblank_tick();

    uint64_t interval = CONFIG_TIMER_HZ / 100U;
    if (!interval) interval = 1;
    if (now - net_timer_last_tick >= interval) {
        net_timer_last_tick = now;
        net_timer(now);
    }
}

/* Kernel worker that services one queued deferred-timer pass per wakeup */
static int timer_deferred_worker(void *arg)
{
    (void)arg;

    while (!kthread_should_stop()) {
        spin_lock(&timer_deferred_lock);
        if (!timer_deferred_pending) {
            wait_queue_prepare(&timer_deferred_wait);
            spin_unlock(&timer_deferred_lock);
            wait_queue_sleep();
            continue;
        }
        timer_deferred_pending = false;
        spin_unlock(&timer_deferred_lock);
        timer_deferred_service();
    }
    return 0;
}

/* Ask the deferred-timer worker to run once */
static void timer_queue_deferred_work(void)
{
    bool wake = false;

    spin_lock(&timer_deferred_lock);
    if (!timer_deferred_pending) {
        timer_deferred_pending = true;
        wake                   = true;
    }
    spin_unlock(&timer_deferred_lock);

    if (wake) (void)wait_queue_wake_one_sync(&timer_deferred_wait);
}

/* Register the deferred-timer kernel worker before kernel workers start. */
void timer_deferred_init(void)
{
    if (timer_deferred_registered) return;

    wait_queue_init(&timer_deferred_wait);
    timer_deferred_lock      = (spinlock_t) {0};
    timer_deferred_pending   = false;
    timer_deferred_last_tick = 0;
    if (kernel_worker_register("timer-deferred", timer_deferred_worker, NULL, NULL) != EOK) {
        plogk("timer: Unable to register deferred worker.\n");
        return;
    }
    timer_deferred_registered = true;
}

/* Return monotonic time since boot in nanoseconds. */
uint64_t timer_monotonic_ns(void)
{
    uint64_t now = clocksource_read_ns();
    uint64_t floor;

    /* Cross-CPU counter skew and concurrent source changes cannot rewind time. */
    floor = __atomic_load_n(&floor_ns, __ATOMIC_RELAXED);
    while (now > floor) {
        if (__atomic_compare_exchange_n(&floor_ns, &floor, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return now;
    }
    return floor;
}

/* Return the monotonic clock resolution in nanoseconds. */
uint64_t timer_monotonic_resolution_ns(void)
{
    uint64_t resolution = clocksource_resolution_ns();
    return resolution ? resolution : TIMER_TICK_NS;
}

/* Check whether the monotonic clock runs independently of timer interrupts. */
int timer_monotonic_highres(void)
{
    return clocksource_resolution_ns() != 0;
}

/* Return the realtime clock in nanoseconds, saturating at INT64_MAX */
int64_t timer_realtime_ns(void)
{
    uint64_t monotonic = timer_monotonic_ns();
    int64_t  base      = __atomic_load_n(&timer_realtime_base_ns, __ATOMIC_ACQUIRE);
    if (base >= 0 && monotonic > (uint64_t)INT64_MAX - (uint64_t)base) return INT64_MAX;
    return (int64_t)monotonic + base;
}

/* Set the realtime clock to an absolute nanosecond value */
void timer_realtime_set_ns(int64_t nanoseconds)
{
    uint64_t monotonic = timer_monotonic_ns();
    int64_t  base      = monotonic > (uint64_t)INT64_MAX ? INT64_MIN : nanoseconds - (int64_t)monotonic;
    __atomic_store_n(&timer_realtime_base_ns, base, __ATOMIC_RELEASE);
}

/* Return the realtime clock as a clamped 32-bit seconds value */
uint32_t timer_realtime_seconds32(void)
{
    int64_t  nanoseconds = timer_realtime_ns();
    uint64_t seconds     = nanoseconds > 0 ? (uint64_t)nanoseconds / TIMER_NSEC_PER_SEC : 1;
    return seconds > UINT32_MAX ? UINT32_MAX : (uint32_t)seconds;
}

/* Return the realtime clock as a 64-bit seconds value */
int64_t timer_realtime_seconds(void)
{
    return timer_realtime_ns() / (int64_t)TIMER_NSEC_PER_SEC;
}

/* Account for one timer tick and queue due timer work. */
void timer_tick(bool from_user)
{
    task_t  *interrupted  = current_task();
    uint64_t monotonic_ns = timer_monotonic_ns();

    /* CPU 0 advances the software clock once per interrupt if all counters fail. */
    if (!percpu_gs_cpu_id()) {
        if (timer_monotonic_highres()) {
            clocksource_watchdog(monotonic_ns);
        } else {
            uint64_t next = monotonic_ns > UINT64_MAX - TIMER_TICK_NS ? UINT64_MAX : monotonic_ns + TIMER_TICK_NS;
            if (__atomic_compare_exchange_n(&floor_ns, &monotonic_ns, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) monotonic_ns = next;
        }
    }
    if (interrupted && interrupted->process) signal_itimer_cpu_tick(interrupted->process, from_user);
    if (timer_deferred_registered) {
        /*
         * Any CPU may claim this bottom-half pass; the compare-exchange keeps
         * it single-flight without pinning the work to one CPU, so a stalled
         * CPU can no longer stall TTY/timerfd/vblank/itimer servicing.
         */
        uint64_t now_ticks     = sched_ticks();
        uint64_t base_interval = CONFIG_TIMER_HZ / 100U;
        if (!base_interval) base_interval = 1;

        uint64_t last = __atomic_load_n(&timer_deferred_last_tick, __ATOMIC_RELAXED);
        bool     due
            = now_ticks - last >= base_interval || tty_deferred_pending() || signal_itimer_real_next_tick() <= now_ticks || drm_vblank_deferred_due(monotonic_ns) || timerfd_deferred_due(monotonic_ns);
        if (due && __atomic_compare_exchange_n(&timer_deferred_last_tick, &last, now_ticks, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) timer_queue_deferred_work();
    }

    /* Keep CPU-local/global maintenance ahead of the possible context switch. */
    sched_tick(from_user);
}

/* Nanosecond-based delay function */
void nsleep(uint64_t ns)
{
    uint64_t start_time = timer_monotonic_ns();
    while (timer_monotonic_ns() - start_time < ns) cpu_relax();
}

/* Microsecond-based delay function */
void usleep(uint64_t us)
{
    nsleep(us * 1000);
}

/* Millisecond-based delay function */
void msleep(uint64_t ms)
{
    nsleep(ms * 1000000);
}
