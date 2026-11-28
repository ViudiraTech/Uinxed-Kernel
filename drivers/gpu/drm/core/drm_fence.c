/*
 *
 *      drm_fence.c
 *      DRM DMA fence core implementation
 *
 *      2026/11/27 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/drm_fence.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/stddef.h>
#include <libs/std/stdlib.h>
#include <mem/heap.h>
#include <process/process.h>
#include <process/sched.h>

#if CONFIG_DRM

static uint64_t fence_context_counter = 1;

static const char *stub_fence_driver_name(struct dma_fence *fence)
{
    (void)fence;
    return "stub";
}

static const char *stub_fence_timeline_name(struct dma_fence *fence)
{
    (void)fence;
    return "stub";
}

static void stub_fence_release(struct dma_fence *fence)
{
    (void)fence;
}

static const struct dma_fence_ops stub_fence_ops = {
    .get_driver_name   = stub_fence_driver_name,
    .get_timeline_name = stub_fence_timeline_name,
    .release           = stub_fence_release,
};

static struct dma_fence stub_fence_singleton = {
    .refcount = 1,
    .ops      = &stub_fence_ops,
    .flags    = DMA_FENCE_FLAG_SIGNALED,
};
static spinlock_t stub_fence_init_lock;
static bool       stub_fence_ready;

/* Dispatch every callback queued on a detached circular list. */
static void fence_run_callbacks(struct dma_fence *fence, ilist_node_t *local_head)
{
    while (!ilist_is_empty(local_head)) {
        ilist_node_t        *pos = local_head->next;
        struct dma_fence_cb *cb  = container_of(pos, struct dma_fence_cb, node);
        (void)ilist_remove(pos);
        if (cb->func) cb->func(fence, cb);
    }
}

/* Allocate @num contiguous dma_fence timeline context IDs. */
uint64_t dma_fence_context_alloc(unsigned int num)
{
    if (!num) num = 1;
    return __atomic_fetch_add(&fence_context_counter, (uint64_t)num, __ATOMIC_RELAXED);
}

/* Initialize a newly allocated dma_fence with refcount = 1. */
void dma_fence_init(struct dma_fence *fence, const struct dma_fence_ops *ops, uint64_t context, uint64_t seqno)
{
    if (!fence) return;
    __atomic_store_n(&fence->refcount, 1, __ATOMIC_RELAXED);
    fence->ops         = ops;
    fence->lock.lock   = 0;
    fence->lock.rflags = 0;
    ilist_init(&fence->cb_list);
    wait_queue_init(&fence->wait);
    fence->context      = context;
    fence->seqno        = seqno;
    fence->flags        = 0;
    fence->error        = 0;
    fence->timestamp_ns = 0;
}

/* Acquire an additional reference on @fence (NULL-safe). */
struct dma_fence *dma_fence_get(struct dma_fence *fence)
{
    if (!fence || fence == &stub_fence_singleton) return fence;
    __atomic_add_fetch(&fence->refcount, 1, __ATOMIC_RELAXED);
    return fence;
}

/* Drop a reference on @fence and release it when the count reaches zero. */
void dma_fence_put(struct dma_fence *fence)
{
    if (!fence || fence == &stub_fence_singleton) return;
    if (__atomic_sub_fetch(&fence->refcount, 1, __ATOMIC_ACQ_REL) != 0) return;

    if (fence->ops && fence->ops->release)
        fence->ops->release(fence);
    else
        free(fence);
}

/* Return a singleton pre-signaled stub fence (immune to put). */
struct dma_fence *dma_fence_get_stub(void)
{
    if (!__atomic_load_n(&stub_fence_ready, __ATOMIC_ACQUIRE)) {
        uint64_t rflags = spin_lock_irqsave(&stub_fence_init_lock);
        if (!stub_fence_ready) {
            ilist_init(&stub_fence_singleton.cb_list);
            wait_queue_init(&stub_fence_singleton.wait);
            stub_fence_singleton.timestamp_ns = timer_monotonic_ns();
            __atomic_store_n(&stub_fence_ready, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&stub_fence_init_lock, rflags);
    }
    return &stub_fence_singleton;
}

/* Enable asynchronous signaling on @fence if ops->enable_signaling is present. */
void dma_fence_enable_signaling(struct dma_fence *fence)
{
    if (!fence) return;
    uint64_t rflags = spin_lock_irqsave(&fence->lock);
    if ((fence->flags & (DMA_FENCE_FLAG_SIGNALED | DMA_FENCE_FLAG_ENABLE_SIGNAL)) || !fence->ops || !fence->ops->enable_signaling) {
        spin_unlock_irqrestore(&fence->lock, rflags);
        return;
    }
    fence->flags |= DMA_FENCE_FLAG_ENABLE_SIGNAL;
    bool keep_wait = fence->ops->enable_signaling(fence);
    spin_unlock_irqrestore(&fence->lock, rflags);

    if (!keep_wait) (void)dma_fence_signal(fence);
}

/* Non-blocking check returning true once @fence has signaled. */
bool dma_fence_is_signaled(struct dma_fence *fence)
{
    if (!fence) return true;
    return (__atomic_load_n(&fence->flags, __ATOMIC_ACQUIRE) & DMA_FENCE_FLAG_SIGNALED) != 0;
}

/* Record @error (if < 0) on @fence and signal it if not yet signaled. */
int dma_fence_signal_error(struct dma_fence *fence, int error)
{
    if (!fence) return -EINVAL;

    ilist_node_t local_cbs;
    ilist_init(&local_cbs);

    uint64_t rflags = spin_lock_irqsave(&fence->lock);
    if (fence->flags & DMA_FENCE_FLAG_SIGNALED) {
        spin_unlock_irqrestore(&fence->lock, rflags);
        return -EINVAL;
    }

    if (error < 0 && !fence->error) fence->error = error;
    fence->flags |= DMA_FENCE_FLAG_SIGNALED | DMA_FENCE_FLAG_TIMESTAMP;
    fence->timestamp_ns = timer_monotonic_ns();

    /* Detach every callback under lock so they run safely outside the spinlock. */
    while (!ilist_is_empty(&fence->cb_list)) {
        ilist_node_t *pos = fence->cb_list.next;
        (void)ilist_remove(pos);
        (void)ilist_insert_before(&local_cbs, pos);
    }
    spin_unlock_irqrestore(&fence->lock, rflags);

    fence_run_callbacks(fence, &local_cbs);
    (void)wait_queue_wake_all(&fence->wait);
    return 0;
}

/* Signal @fence with error 0, invoke registered callbacks, and wake waiters. */
int dma_fence_signal(struct dma_fence *fence)
{
    return dma_fence_signal_error(fence, 0);
}

/* Queue @cb to run when @fence signals, or return -ENOENT if already signaled. */
int dma_fence_add_callback(struct dma_fence *fence, struct dma_fence_cb *cb, void (*func)(struct dma_fence *fence, struct dma_fence_cb *cb))
{
    if (!fence || !cb || !func) return -EINVAL;

    dma_fence_enable_signaling(fence);

    uint64_t rflags = spin_lock_irqsave(&fence->lock);
    if (fence->flags & DMA_FENCE_FLAG_SIGNALED) {
        spin_unlock_irqrestore(&fence->lock, rflags);
        return -ENOENT;
    }

    cb->func = func;
    ilist_init(&cb->node);
    (void)ilist_insert_before(&fence->cb_list, &cb->node);
    spin_unlock_irqrestore(&fence->lock, rflags);
    return 0;
}

/* Remove a queued callback before it runs; returns true if removed in time. */
bool dma_fence_remove_callback(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    if (!fence || !cb) return false;

    uint64_t rflags = spin_lock_irqsave(&fence->lock);
    bool     linked = ilist_is_linked(&cb->node) != 0;
    if (linked) (void)ilist_remove(&cb->node);
    spin_unlock_irqrestore(&fence->lock, rflags);
    return linked;
}

/* Set an optional wakeup deadline hint (CLOCK_MONOTONIC ns) on @fence. */
void dma_fence_set_deadline(struct dma_fence *fence, uint64_t deadline_ns)
{
    if (fence && fence->ops && fence->ops->set_deadline && !dma_fence_is_signaled(fence)) fence->ops->set_deadline(fence, deadline_ns);
}

/* Sleep until @fence signals, with optional interruptibility and relative timeout. */
int dma_fence_wait(struct dma_fence *fence, bool intr, int64_t timeout_ns)
{
    if (!fence) return 0;
    if (dma_fence_is_signaled(fence)) return 0;
    if (timeout_ns == 0) return -ETIMEDOUT;

    dma_fence_enable_signaling(fence);
    uint64_t deadline = 0;
    if (timeout_ns > 0) deadline = sched_ticks() + timer_ns_to_ticks_ceil((uint64_t)timeout_ns);

    for (;;) {
        if (dma_fence_is_signaled(fence)) return 0;
        if (intr && signal_has_interrupting_pending_current()) return -ERESTARTSYS;

        /* Prepare before checking signaled state so no wakeup can slip between test and sleep. */
        wait_queue_prepare(&fence->wait);
        if (dma_fence_is_signaled(fence)) {
            wait_queue_cancel(&fence->wait);
            return 0;
        }
        if (intr && signal_has_interrupting_pending_current()) {
            wait_queue_cancel(&fence->wait);
            return -ERESTARTSYS;
        }

        if (timeout_ns > 0) {
            int ret = wait_queue_wait_timed(&fence->wait, deadline);
            if (ret == -ETIMEDOUT) return dma_fence_is_signaled(fence) ? 0 : -ETIMEDOUT;
        } else {
            wait_queue_sleep();
        }
    }
}

/* -------------------- Multi-fence wait_any & composite fence_array -------------------- */

struct wait_any_ctx;

struct wait_any_cb {
        struct dma_fence_cb  cb;
        struct wait_any_ctx *ctx;
};

struct wait_any_ctx {
        wait_queue_t        wq;
        uint32_t            refs;
        struct wait_any_cb *cbs;
};

static inline void wait_any_ctx_get(struct wait_any_ctx *ctx)
{
    __atomic_add_fetch(&ctx->refs, 1, __ATOMIC_RELAXED);
}

static inline void wait_any_ctx_put(struct wait_any_ctx *ctx)
{
    if (__atomic_sub_fetch(&ctx->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        free(ctx->cbs);
        free(ctx);
    }
}

static void wait_any_fence_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct wait_any_cb  *wcb = container_of(cb, struct wait_any_cb, cb);
    struct wait_any_ctx *ctx = wcb->ctx;
    if (ctx) {
        (void)wait_queue_wake_all(&ctx->wq);
        wait_any_ctx_put(ctx);
    }
}

/* Find the first signaled index in @fences[0..count-1], or -1 if none. */
static int find_signaled_index(struct dma_fence **fences, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++)
        if (dma_fence_is_signaled(fences[i])) return (int)i;
    return -1;
}

/* Wait until any fence in @fences[0..count-1] signals. */
int dma_fence_wait_any(struct dma_fence **fences, uint32_t count, bool intr, int64_t timeout_ns, uint32_t *first_signaled)
{
    if (!count || !fences) return -EINVAL;

    int sig_idx = find_signaled_index(fences, count);
    if (sig_idx >= 0) {
        if (first_signaled) *first_signaled = (uint32_t)sig_idx;
        return 0;
    }
    if (timeout_ns == 0) return -ETIMEDOUT;

    struct wait_any_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return -ENOMEM;
    ctx->cbs = calloc(count, sizeof(*ctx->cbs));
    if (!ctx->cbs) {
        free(ctx);
        return -ENOMEM;
    }
    __atomic_store_n(&ctx->refs, 1, __ATOMIC_RELAXED);
    wait_queue_init(&ctx->wq);

    int      ret        = 0;
    uint32_t drops      = 1;
    uint32_t registered = 0;
    for (uint32_t i = 0; i < count; i++) {
        ctx->cbs[i].ctx = ctx;
        wait_any_ctx_get(ctx);
        if (dma_fence_add_callback(fences[i], &ctx->cbs[i].cb, wait_any_fence_cb) != 0) {
            /* Already signaled: release caller ref + this failed callback ref and any removed callbacks. */
            if (first_signaled) *first_signaled = i;
            drops++;
            goto out_release;
        }
        registered++;
    }

    uint64_t deadline = 0;
    if (timeout_ns > 0) deadline = sched_ticks() + timer_ns_to_ticks_ceil((uint64_t)timeout_ns);

    for (;;) {
        sig_idx = find_signaled_index(fences, count);
        if (sig_idx >= 0) {
            if (first_signaled) *first_signaled = (uint32_t)sig_idx;
            ret = 0;
            break;
        }
        if (intr && signal_has_interrupting_pending_current()) {
            ret = -ERESTARTSYS;
            break;
        }

        wait_queue_prepare(&ctx->wq);
        sig_idx = find_signaled_index(fences, count);
        if (sig_idx >= 0) {
            wait_queue_cancel(&ctx->wq);
            if (first_signaled) *first_signaled = (uint32_t)sig_idx;
            ret = 0;
            break;
        }
        if (intr && signal_has_interrupting_pending_current()) {
            wait_queue_cancel(&ctx->wq);
            ret = -ERESTARTSYS;
            break;
        }

        if (timeout_ns > 0) {
            if (wait_queue_wait_timed(&ctx->wq, deadline) == -ETIMEDOUT) {
                sig_idx = find_signaled_index(fences, count);
                if (sig_idx >= 0) {
                    if (first_signaled) *first_signaled = (uint32_t)sig_idx;
                    ret = 0;
                } else {
                    ret = -ETIMEDOUT;
                }
                break;
            }
        } else {
            wait_queue_sleep();
        }
    }

out_release:
    for (uint32_t i = 0; i < registered; i++)
        if (dma_fence_remove_callback(fences[i], &ctx->cbs[i].cb)) drops++;
    if (__atomic_sub_fetch(&ctx->refs, drops, __ATOMIC_ACQ_REL) == 0) {
        free(ctx->cbs);
        free(ctx);
    }
    return ret;
}

struct dma_fence_array_cb {
        struct dma_fence_cb     cb;
        struct dma_fence_array *array;
};

struct dma_fence_array {
        struct dma_fence           base;
        uint32_t                   num_fences;
        uint32_t                   pending;
        struct dma_fence         **fences;
        struct dma_fence_array_cb *callbacks;
};

static const char *array_fence_driver_name(struct dma_fence *fence)
{
    (void)fence;
    return "dma_fence_array";
}

static const char *array_fence_timeline_name(struct dma_fence *fence)
{
    (void)fence;
    return "merged";
}

static void array_fence_release(struct dma_fence *fence)
{
    struct dma_fence_array *array = container_of(fence, struct dma_fence_array, base);
    for (uint32_t i = 0; i < array->num_fences; i++) {
        (void)dma_fence_remove_callback(array->fences[i], &array->callbacks[i].cb);
        dma_fence_put(array->fences[i]);
    }
    free(array->callbacks);
    free(array->fences);
    free(array);
}

static const struct dma_fence_ops dma_fence_array_ops = {
    .get_driver_name   = array_fence_driver_name,
    .get_timeline_name = array_fence_timeline_name,
    .release           = array_fence_release,
};

static void array_fence_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
    (void)fence;
    struct dma_fence_array_cb *acb   = container_of(cb, struct dma_fence_array_cb, cb);
    struct dma_fence_array    *array = acb->array;

    if (fence->error < 0) {
        int expected = 0;
        (void)__atomic_compare_exchange_n(&array->base.error, &expected, fence->error, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
    }
    if (__atomic_sub_fetch(&array->pending, 1, __ATOMIC_ACQ_REL) == 0) (void)dma_fence_signal(&array->base);
    dma_fence_put(&array->base);
}

/* Create a composite dma_fence that signals once all @num_fences input fences signal. */
struct dma_fence *dma_fence_array_create(uint32_t num_fences, struct dma_fence **fences)
{
    if (!num_fences || !fences) return dma_fence_get_stub();
    if (num_fences == 1) return dma_fence_get(fences[0]);

    struct dma_fence_array *array = calloc(1, sizeof(*array));
    if (!array) return NULL;
    array->fences    = calloc(num_fences, sizeof(*array->fences));
    array->callbacks = calloc(num_fences, sizeof(*array->callbacks));
    if (!array->fences || !array->callbacks) {
        free(array->callbacks);
        free(array->fences);
        free(array);
        return NULL;
    }

    dma_fence_init(&array->base, &dma_fence_array_ops, dma_fence_context_alloc(1), 1);
    array->num_fences = num_fences;
    __atomic_store_n(&array->pending, num_fences, __ATOMIC_RELAXED);

    for (uint32_t i = 0; i < num_fences; i++) {
        array->fences[i]          = dma_fence_get(fences[i]);
        array->callbacks[i].array = array;
    }

    /* Pre-hold one ref per callback so async signals cannot drop refcount to zero mid-loop. */
    uint32_t missed = 0;
    (void)__atomic_add_fetch(&array->base.refcount, num_fences, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < num_fences; i++) {
        if (dma_fence_add_callback(array->fences[i], &array->callbacks[i].cb, array_fence_cb) != 0) {
            missed++;
            if (array->fences[i]->error < 0) {
                int expected = 0;
                (void)__atomic_compare_exchange_n(&array->base.error, &expected, array->fences[i]->error, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            }
        }
    }
    if (missed) {
        /* Caller still holds at least refcount == 1, so subtracting missed never frees array here. */
        (void)__atomic_sub_fetch(&array->base.refcount, missed, __ATOMIC_RELEASE);
        if (__atomic_sub_fetch(&array->pending, missed, __ATOMIC_ACQ_REL) == 0) (void)dma_fence_signal(&array->base);
    }

    return &array->base;
}

/* True if @fence is a composite dma_fence_array created by dma_fence_array_create(). */
bool dma_fence_is_array(const struct dma_fence *fence)
{
    return fence && fence->ops == &dma_fence_array_ops;
}

/* Return leaf fence array if @fence is a dma_fence_array, otherwise count 1 with @fence itself. */
uint32_t dma_fence_get_leaf_fences(struct dma_fence *fence, struct dma_fence **out_array, uint32_t max_entries)
{
    if (!fence) return 0;
    if (!dma_fence_is_array(fence)) {
        if (out_array && max_entries >= 1) out_array[0] = fence;
        return 1;
    }

    struct dma_fence_array *array = container_of(fence, struct dma_fence_array, base);
    if (out_array) {
        uint32_t copy = MIN(array->num_fences, max_entries);
        for (uint32_t i = 0; i < copy; i++) out_array[i] = array->fences[i];
    }
    return array->num_fences;
}

#endif // CONFIG_DRM
