/*
 *
 *      drm_fence.h
 *      DRM DMA fence core header
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DRM_FENCE_H_
#define INCLUDE_DRM_FENCE_H_

#include <libs/list/intrusive_list.h>
#include <libs/std/stdbool.h>
#include <libs/std/stdint.h>
#include <process/task.h>
#include <sync/spin_lock.h>

#define DMA_FENCE_FLAG_SIGNALED_BIT      0
#define DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT 1
#define DMA_FENCE_FLAG_TIMESTAMP_BIT     2

#define DMA_FENCE_FLAG_SIGNALED      (1U << DMA_FENCE_FLAG_SIGNALED_BIT)
#define DMA_FENCE_FLAG_ENABLE_SIGNAL (1U << DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT)
#define DMA_FENCE_FLAG_TIMESTAMP     (1U << DMA_FENCE_FLAG_TIMESTAMP_BIT)

struct dma_fence;
struct dma_fence_cb;

struct dma_fence_ops {
        const char *(*get_driver_name)(struct dma_fence *fence);
        const char *(*get_timeline_name)(struct dma_fence *fence);
        bool (*enable_signaling)(struct dma_fence *fence);
        void (*release)(struct dma_fence *fence);
        void (*set_deadline)(struct dma_fence *fence, uint64_t deadline_ns);
};

struct dma_fence_cb {
        ilist_node_t node;
        void (*func)(struct dma_fence *fence, struct dma_fence_cb *cb);
};

struct dma_fence {
        uint32_t                    refcount;
        const struct dma_fence_ops *ops;
        spinlock_t                  lock;
        ilist_node_t                cb_list;
        wait_queue_t                wait;
        uint64_t                    context;
        uint64_t                    seqno;
        uint32_t                    flags;
        int                         error;
        uint64_t                    timestamp_ns;
};

#if CONFIG_DRM

/* Allocate @num contiguous dma_fence timeline context IDs. */
uint64_t dma_fence_context_alloc(unsigned int num);

/* Initialize a newly allocated dma_fence with refcount = 1. */
void dma_fence_init(struct dma_fence *fence, const struct dma_fence_ops *ops, uint64_t context, uint64_t seqno);

/* Acquire an additional reference on @fence (NULL-safe). */
struct dma_fence *dma_fence_get(struct dma_fence *fence);

/* Drop a reference on @fence and release it when the count reaches zero. */
void dma_fence_put(struct dma_fence *fence);

/* Return a singleton pre-signaled stub fence (with retained reference). */
struct dma_fence *dma_fence_get_stub(void);

/* Enable asynchronous signaling on @fence if ops->enable_signaling is present. */
void dma_fence_enable_signaling(struct dma_fence *fence);

/* Non-blocking check returning true once @fence has signaled. */
bool dma_fence_is_signaled(struct dma_fence *fence);

/* Signal @fence with error 0, invoke registered callbacks, and wake waiters. */
int dma_fence_signal(struct dma_fence *fence);

/* Record @error (if < 0) on @fence and signal it if not yet signaled. */
int dma_fence_signal_error(struct dma_fence *fence, int error);

/* Queue @cb to run when @fence signals, or return -ENOENT if already signaled. */
int dma_fence_add_callback(struct dma_fence *fence, struct dma_fence_cb *cb, void (*func)(struct dma_fence *fence, struct dma_fence_cb *cb));

/* Remove a queued callback before it runs; returns true if removed in time. */
bool dma_fence_remove_callback(struct dma_fence *fence, struct dma_fence_cb *cb);

/* Set an optional wakeup deadline hint (CLOCK_MONOTONIC ns) on @fence. */
void dma_fence_set_deadline(struct dma_fence *fence, uint64_t deadline_ns);

/*
 * Wait until @fence signals.
 * timeout_ns < 0: infinite; timeout_ns == 0: immediate poll; timeout_ns > 0: relative ns.
 * Returns 0 if signaled, -ETIMEDOUT on expiry, -ERESTARTSYS if interrupted.
 */
int dma_fence_wait(struct dma_fence *fence, bool intr, int64_t timeout_ns);

/*
 * Wait until any fence in @fences[0..count-1] signals.
 * Returns 0 on signal (setting *@first_signaled if non-NULL), -ETIMEDOUT, or -ERESTARTSYS.
 */
int dma_fence_wait_any(struct dma_fence **fences, uint32_t count, bool intr, int64_t timeout_ns, uint32_t *first_signaled);

/*
 * Create a composite dma_fence that signals once all @num_fences input fences signal.
 * Takes references on every input fence; caller owns the initial reference on the result.
 */
struct dma_fence *dma_fence_array_create(uint32_t num_fences, struct dma_fence **fences);

/* True if @fence is a composite dma_fence_array created by dma_fence_array_create(). */
bool dma_fence_is_array(const struct dma_fence *fence);

/* Return leaf fence array if @fence is a dma_fence_array, otherwise count 1 with @fence itself. */
uint32_t dma_fence_get_leaf_fences(struct dma_fence *fence, struct dma_fence **out_array, uint32_t max_entries);

#endif // CONFIG_DRM

#endif // INCLUDE_DRM_FENCE_H_
