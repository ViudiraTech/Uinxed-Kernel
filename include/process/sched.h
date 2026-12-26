/*
 *
 *      sched.h
 *      Kernel EEVDF scheduler
 *
 *      2026/7/21 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_SCHED_H_
#define INCLUDE_SCHED_H_

#include <libs/std/stdint.h>
#include <libs/util/rbtree.h>
#include <process/kthread.h>

#define SCHED_NICE_0_LOAD 1024ULL // Weight of a nice-0 task (EEVDF)

_Static_assert(CONFIG_SCHED_STEAL_HOT_BUDGET <= CONFIG_SCHED_STEAL_SCAN_LIMIT, "steal hot budget exceeds scan limit");
_Static_assert(CONFIG_SCHED_BALANCE_SOURCES > 0, "balance source cap must be positive");

typedef enum {
    SCHED_DOMAIN_SMT = 0,
    SCHED_DOMAIN_PACKAGE,
    SCHED_DOMAIN_SYSTEM,
} sched_domain_level_t;

enum {
    SCHED_DOMAIN_BALANCE_WAKE     = 1U << 0,
    SCHED_DOMAIN_BALANCE_NEWIDLE  = 1U << 1,
    SCHED_DOMAIN_BALANCE_PERIODIC = 1U << 2,
    SCHED_DOMAIN_WAKE_AFFINE      = 1U << 3,
    SCHED_DOMAIN_SHARE_CAPACITY   = 1U << 4,
    SCHED_DOMAIN_SHARE_CACHE      = 1U << 5,
};

typedef struct {
        uint8_t  level;
        uint8_t  reserved;
        uint16_t flags;
        uint16_t span_weight;
        uint16_t group_count;
        uint32_t balance_interval;
} sched_domain_t;

typedef struct {
        uint8_t        nr_domains;
        uint8_t        reserved[7];
        sched_domain_t domains[CONFIG_SCHED_DOMAIN_MAX_LEVELS];
} sched_domain_cpu_t;

typedef struct {
        uint64_t pressure;
        uint32_t cpu;
} sched_source_t;

/* Per-CPU EEVDF runqueue */

typedef struct {
        spinlock_t       lock;            // protects this runqueue's state below
        rb_root_t        timeline;        // RB-tree sorted by deadline
        uint64_t         nr_running;      // runnable task count
        uint64_t         nr_migratable;   // queued tasks a balance pull may take (excludes cpu_pinned)
        uint64_t         min_vruntime;    // minimum vruntime (numerical stability)
        int64_t          avg_vruntime;    // weighted sum of (v - min_vr) * weight
        uint64_t         avg_load;        // sum of weights of runnable tasks
        task_t          *curr;            // currently running task
        task_t          *idle;            // idle task for this CPU
        uint64_t         reschedule_ipis; // IPI reschedule counter
        uint64_t         nr_migrations;   // tasks migrated into/out of this rq
        uint64_t         nr_steals;       // tasks pulled while this CPU was idle
        uint64_t         nr_wakeups;      // wakeups targeted at this rq
        uint64_t         last_domain_balance[CONFIG_SCHED_DOMAIN_MAX_LEVELS];
        uint64_t         user_ticks;
        uint64_t         system_ticks;
        uint64_t         idle_ticks;
        uint64_t         context_switches;
        volatile uint8_t need_resched;    // local wakeup should preempt at a safe return point
        volatile uint8_t resched_pending; // coalesce remote reschedule IPIs
        uint8_t          online;          // CPU is online
} eevdf_rq_t;

/* Global scheduler state */

typedef struct {
        eevdf_rq_t  *rqs;      // per-CPU runqueues
        uint32_t     nr_cpus;  // number of CPUs
        uint64_t     next_pid; // next PID to assign
        uint64_t     ticks;    // global tick counter
        uint64_t     tasks_created;
        uint64_t     processes_created;
        int          started;     // 1 once sched_start() has run
        spinlock_t   lock;        // global scheduler lock
        ilist_node_t sleep_queue; // sleeping tasks (ordered by wake_tick)
        ilist_node_t timer_queue; // timed wait-queue tasks (wake on deadline)
} scheduler_t;

/* External interface */

extern scheduler_t         scheduler;
extern eevdf_rq_t         *cpu_rqs;
extern uint32_t            cpu_scheduler_count;
extern sched_domain_cpu_t *cpu_sched_domains;

/* Enqueue a task onto its assigned CPU's ready queue */
void enqueue_task(task_t *task);

/* Enqueue a newly created task (initial placement with half slice) */
void enqueue_task_initial(task_t *task);

/* Request a reschedule IPI for the target task's CPU */
void request_task_cpu(task_t *task);

/* Move a non-running task to another CPU */
int task_set_cpu(task_t *task, uint32_t cpu_id);

/* Yield the current CPU to another runnable task */
void sched_yield(void);

/* Sleep the current task for at least the specified number of scheduler ticks */
void task_sleep_ticks(uint64_t ticks);

/* Block the current task until another kernel path wakes it */
void task_block(void);

/* Wake a blocked or sleeping task and put it back in the ready queue */
int task_wakeup(task_t *task);

/* Resume a task held in the job-control stopped state. */
int task_continue(task_t *task);

/* Move a task into the job-control stopped state. */
int task_stop(task_t *task);

/* Account one scheduler tick and preempt the current task if needed */
void sched_tick(bool user_mode);

/* Return the scheduler tick count */
uint64_t sched_ticks(void);

/* Finish the current task. This function does not return */
__attribute__((noreturn)) void task_exit(void);

/* Return the task running on the current CPU */
task_t *current_task(void);

/* Return the nice value corresponding to the task's base weight */
int sched_task_nice(task_t *task);

/* Set the task's nice value while holding scheduler.lock */
int sched_set_nice_locked(task_t *task, int nice, bool privileged);

/* Initialize the child's scheduling weights from the parent's base weight */
void sched_inherit_nice(task_t *child, task_t *parent);

/* Initialize the boot CPU scheduler state */
void sched_init(void);

/* Mark an application processor as ready for scheduler participation */
void sched_ap_online(uint32_t cpu_id);

/* Start scheduling on an application processor. This function does not return */
__attribute__((noreturn)) void sched_ap_start(uint32_t cpu_id);

/* Handle a reschedule request delivered by the local APIC */
void sched_ipi_reschedule(void);

/* Return the number of scheduler CPU slots initialized */
uint32_t sched_cpu_count(void);

/* Start the scheduler. This function does not return */
__attribute__((noreturn)) void sched_start(void);

/* Choose the best CPU for a new task (used by task subsystem) */
uint32_t choose_task_cpu_locked(void);

#endif // INCLUDE_SCHED_H_
