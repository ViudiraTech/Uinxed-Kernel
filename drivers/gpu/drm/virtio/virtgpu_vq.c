/*
 *
 *      virtgpu_vq.c
 *      VirtIO-GPU pipelined asynchronous virtqueue operations
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/eflags.h>
#include <arch/misc/common.h>
#include <arch/tables/idt.h>
#include <drivers/bus/virtpci.h>
#include <drivers/firmware/apic.h>
#include <drivers/gpu/drm/virtio/virtgpu_drv.h>
#include <kernel/interrupt/interrupt.h>
#include <libs/std/stdlib.h>
#include <mem/frame.h>
#include <process/kthread.h>

#if CONFIG_VIRTIO && CONFIG_VIRTIO_GPU && CONFIG_DRM && CONFIG_VIRTIO_PCI

#    define VIRTGPU_FAST_POLL_COUNT     256U
#    define VIRTGPU_QUEUE_TIMEOUT_TICKS (5ULL * CONFIG_TIMER_HZ)
#    define VIRTGPU_POLL_WAIT_LOOPS     10000000U

/* One virtio-gpu device is supported by the DRM probe path today. */
static struct virtio_gpu_device *virtgpu_irq_device;

/* Wake completion worker and cursor waiter cleanly outside IRQ lock paths. */
INTERRUPT_BEGIN static void virtgpu_irq_handler(interrupt_frame_t *frame)
{
    irq_enter_gs(frame);
    struct virtio_gpu_device *vgdev = __atomic_load_n(&virtgpu_irq_device, __ATOMIC_ACQUIRE);
    if (vgdev) {
        if (vgdev->vp_dev && vgdev->vp_dev->isr) (void)*vgdev->vp_dev->isr;
        (void)wait_queue_wake_all(&vgdev->ctrlq_irq_wq);
        (void)wait_queue_wake_all(&vgdev->cursorq_complete_wait);
    }
    send_eoi();
    irq_leave_gs(frame);
}
INTERRUPT_END

/* Program the virtio MSI-X queue/config vector registers after MSI-X is enabled. */
static int virtgpu_msix_prepare(pci_device_cache_t *pci_dev, void *context)
{
    struct virtio_gpu_device *vgdev = context;
    struct vp_device         *vp    = vgdev->vp_dev;

    (void)pci_dev;
    if (!vp || !vp->common) return -ENODEV;

    vp->common->queue_select      = VIRTGPU_CTRLQ;
    vp->common->queue_msix_vector = 0;
    if (vp->common->queue_msix_vector == UINT16_MAX) return -ENODEV;
    vp->common->queue_select      = VIRTGPU_CURSORQ;
    vp->common->queue_msix_vector = 0;
    if (vp->common->queue_msix_vector == UINT16_MAX) return -ENODEV;
    vp->common->msix_config = 0;
    if (vp->common->msix_config == UINT16_MAX) return -ENODEV;
    return 0;
}

/* Install one shared completion vector for both virtqueues. */
static int virtgpu_irq_init(struct virtio_gpu_device *vgdev)
{
    struct vp_device *vp = vgdev->vp_dev;

    if (!vp || !vp->pci_dev || !vp->common) return -ENODEV;
    pci_irq_request_t request = {
        .modes        = PCI_IRQ_MSI | PCI_IRQ_MSIX,
        .idt_handler  = (void *)virtgpu_irq_handler,
        .msix_setup   = virtgpu_msix_prepare,
        .msix_context = vgdev,
    };
    if (pci_request_irq(vp->pci_dev, &request, &vgdev->irq_state) < 0) return -ENODEV;

    vgdev->irq_vector = vgdev->irq_state.vector;
    __atomic_store_n(&virtgpu_irq_device, vgdev, __ATOMIC_RELEASE);
    vgdev->irq_enabled = true;
    return 0;
}

/* Disable virtgpu interrupts and release the configured MSI/MSI-X vector. */
static void virtgpu_irq_fini(struct virtio_gpu_device *vgdev)
{
    if (!vgdev || !vgdev->irq_enabled) return;
    __atomic_store_n(&virtgpu_irq_device, NULL, __ATOMIC_RELEASE);
    pci_free_irq(vgdev->vp_dev ? vgdev->vp_dev->pci_dev : NULL, &vgdev->irq_state);
    vgdev->irq_enabled = false;
    vgdev->irq_vector  = -1;
}

static bool virtgpu_can_yield(void)
{
    return __atomic_load_n(&scheduler.started, __ATOMIC_ACQUIRE) && (get_rflags() & X86_EFLAGS_IF);
}

static uint64_t virtgpu_next_recheck_deadline(uint64_t overall_deadline)
{
    uint64_t now      = sched_ticks();
    uint64_t deadline = (now == UINT64_MAX) ? UINT64_MAX : (now + 1);
    return deadline < overall_deadline ? deadline : overall_deadline;
}

static void virtgpu_mark_queues_broken(struct virtio_gpu_device *vgdev)
{
    if (vgdev->vp_dev) vp_reset_device(vgdev->vp_dev);
    vgdev->ctrlq.broken   = true;
    vgdev->cursorq.broken = true;
}

static uint32_t virtgpu_expected_response(uint32_t req_type)
{
    switch (req_type) {
        case VIRTIO_GPU_CMD_GET_DISPLAY_INFO :
            return VIRTIO_GPU_RESP_OK_DISPLAY_INFO;
        case VIRTIO_GPU_CMD_GET_CAPSET_INFO :
            return VIRTIO_GPU_RESP_OK_CAPSET_INFO;
        case VIRTIO_GPU_CMD_GET_CAPSET :
            return VIRTIO_GPU_RESP_OK_CAPSET;
        case VIRTIO_GPU_CMD_GET_EDID :
            return VIRTIO_GPU_RESP_OK_EDID;
        case VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID :
            return VIRTIO_GPU_RESP_OK_RESOURCE_UUID;
        case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB :
            return VIRTIO_GPU_RESP_OK_MAP_INFO;
        default :
            return VIRTIO_GPU_RESP_OK_NODATA;
    }
}

/* Free extra SG backing pages attached to a completed or failed vbuf. */
static void virtgpu_vbuf_release_extras(struct virtio_gpu_vbuf *vbuf)
{
    if (vbuf->extra_out_pages) {
        for (size_t i = 0; i < vbuf->extra_out_count; i++)
            if (vbuf->extra_out_pages[i]) free_frames(vbuf->extra_out_pages[i], 1);
        free(vbuf->extra_out_pages);
        vbuf->extra_out_pages    = NULL;
        vbuf->extra_out_count    = 0;
        vbuf->extra_out_last_len = 0;
    }
    if (vbuf->extra_in_pages) {
        for (size_t i = 0; i < vbuf->extra_in_count; i++)
            if (vbuf->extra_in_pages[i]) free_frames(vbuf->extra_in_pages[i], 1);
        free(vbuf->extra_in_pages);
        vbuf->extra_in_pages    = NULL;
        vbuf->extra_in_count    = 0;
        vbuf->extra_in_last_len = 0;
    }
}

/* Drop retained GEM object references held while the command was in flight. */
static void virtgpu_vbuf_release_objs(struct virtio_gpu_vbuf *vbuf)
{
    if (vbuf->objs) {
        for (uint32_t i = 0; i < vbuf->num_objs; i++)
            if (vbuf->objs[i]) drm_gem_object_put(vbuf->objs[i]);
        free(vbuf->objs);
        vbuf->objs     = NULL;
        vbuf->num_objs = 0;
    }
}

/* Return @vbuf to the pool and wake waiting submitters. */
void virtgpu_vbuf_free(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    if (!vgdev || !vbuf) return;
    virtgpu_vbuf_release_extras(vbuf);
    virtgpu_vbuf_release_objs(vbuf);
    if (vbuf->fence) {
        dma_fence_put(&vbuf->fence->f);
        vbuf->fence = NULL;
    }
    vbuf->user_resp      = NULL;
    vbuf->user_resp_size = 0;
    vbuf->resp_cb        = NULL;
    vbuf->cb_data        = NULL;

    uint64_t rflags = spin_lock_irqsave(&vgdev->vbuf_pool_lock);
    ilist_init(&vbuf->pool_node);
    (void)ilist_insert_before(&vgdev->vbuf_free_list, &vbuf->pool_node);
    vgdev->vbuf_free_count++;
    spin_unlock_irqrestore(&vgdev->vbuf_pool_lock, rflags);

    (void)wait_queue_wake_all(&vgdev->vbuf_pool_wq);
}

/* Process one completed vbuf popped from the ctrlq used ring (runs outside ctrlq_lock). */
static void virtgpu_vq_process_vbuf(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf, uint32_t used_len)
{
    (void)used_len;
    const struct virtio_gpu_ctrl_hdr *req = (const struct virtio_gpu_ctrl_hdr *)vbuf->dma_page;
    const struct virtio_gpu_ctrl_hdr *resp
        = vbuf->extra_in_count ? (const struct virtio_gpu_ctrl_hdr *)phys_to_virt(vbuf->extra_in_pages[0]) : (const struct virtio_gpu_ctrl_hdr *)(vbuf->dma_page + VIRTGPU_VBUF_CMD_MAX);

    uint32_t expected = virtgpu_expected_response(req->type);
    int      err      = 0;
    if (resp->type != expected) {
        err = -EIO;
        static DEFINE_RATELIMIT_STATE(rl_resp, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&rl_resp)) plogk("virtgpu: cmd 0x%04x returned 0x%04x (expected 0x%04x)\n", req->type, resp->type, expected);
    } else if ((req->flags & VIRTIO_GPU_FLAG_FENCE) && (!(resp->flags & VIRTIO_GPU_FLAG_FENCE) || resp->fence_id != req->fence_id)) {
        err = -EIO;
        static DEFINE_RATELIMIT_STATE(rl_fence, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&rl_fence)) plogk("virtgpu: cmd 0x%04x returned invalid fence response\n", req->type);
    }

    if (vbuf->user_resp && vbuf->user_resp_size) {
        uint32_t copy_len = MIN(vbuf->user_resp_size, vbuf->resp_size);
        if (vbuf->extra_in_count) {
            uint32_t copied = 0;
            for (size_t i = 0; i < vbuf->extra_in_count && copied < copy_len; i++) {
                uint32_t chunk = MIN((uint32_t)PAGE_4K_SIZE, copy_len - copied);
                memcpy((uint8_t *)vbuf->user_resp + copied, phys_to_virt(vbuf->extra_in_pages[i]), chunk);
                copied += chunk;
            }
        } else {
            memcpy(vbuf->user_resp, vbuf->dma_page + VIRTGPU_VBUF_CMD_MAX, copy_len);
        }
    }

    vbuf->error = err;
    if (vbuf->fence) virtgpu_fence_signal_one(vbuf->fence, err);
    if (vbuf->resp_cb) vbuf->resp_cb(vgdev, vbuf);

    virtgpu_vbuf_release_objs(vbuf);
    virtgpu_vbuf_release_extras(vbuf);

    if (vbuf->async) {
        virtgpu_vbuf_free(vgdev, vbuf);
    } else {
        __atomic_store_n(&vbuf->done, true, __ATOMIC_RELEASE);
        (void)wait_queue_wake_all(&vbuf->waitq);
    }
}

/* Reap all currently completed descriptors from ctrlq and dispatch their callbacks. */
void virtgpu_vq_drain_ctrlq(struct virtio_gpu_device *vgdev)
{
    if (!vgdev || vgdev->ctrlq.broken) return;

    for (;;) {
        uint32_t len = 0;
        /* Single spin-lock inside virtqueue_get_buf ensures each entry is popped by at most one reaper. */
        struct virtio_gpu_vbuf *vbuf = virtqueue_get_buf(&vgdev->ctrlq, &len);
        if (!vbuf) break;
        virtgpu_vq_process_vbuf(vgdev, vbuf, len);
    }
}

/* Dedicated kernel worker thread driving async control-queue completions. */
static int virtgpu_vq_worker_main(void *arg)
{
    struct virtio_gpu_device *vgdev = arg;
    __atomic_store_n(&vgdev->vq_worker_running, true, __ATOMIC_RELEASE);

    for (;;) {
        if (__atomic_load_n(&vgdev->shutting_down, __ATOMIC_ACQUIRE)) break;
        virtgpu_vq_drain_ctrlq(vgdev);
        if (__atomic_load_n(&vgdev->shutting_down, __ATOMIC_ACQUIRE)) break;

        wait_queue_prepare(&vgdev->ctrlq_irq_wq);
        if (virtqueue_has_used(&vgdev->ctrlq) || __atomic_load_n(&vgdev->shutting_down, __ATOMIC_ACQUIRE)) {
            wait_queue_cancel(&vgdev->ctrlq_irq_wq);
            continue;
        }
        (void)wait_queue_wait_timed(&vgdev->ctrlq_irq_wq, sched_ticks() + 1);
    }

    virtgpu_vq_drain_ctrlq(vgdev);
    __atomic_store_n(&vgdev->vq_worker_running, false, __ATOMIC_RELEASE);
    return 0;
}

/* Allocate a vbuf from the pool, reserving VIRTGPU_VBUF_RESERVED_SLOTS for emergency/sync paths. */
struct virtio_gpu_vbuf *virtgpu_vbuf_alloc(struct virtio_gpu_device *vgdev, bool emergency)
{
    if (!vgdev || !vgdev->vbuf_pool) return NULL;

    uint32_t min_keep   = emergency ? 0U : VIRTGPU_VBUF_RESERVED_SLOTS;
    bool     can_yield  = virtgpu_can_yield();
    uint64_t deadline   = can_yield ? (sched_ticks() + VIRTGPU_QUEUE_TIMEOUT_TICKS) : 0;
    uint32_t poll_spins = 0;

    for (;;) {
        if (vgdev->ctrlq.broken) return NULL;

        uint64_t                rflags = spin_lock_irqsave(&vgdev->vbuf_pool_lock);
        struct virtio_gpu_vbuf *vbuf   = NULL;
        if (!ilist_is_empty(&vgdev->vbuf_free_list) && vgdev->vbuf_free_count > min_keep) {
            ilist_node_t *pos = vgdev->vbuf_free_list.next;
            (void)ilist_remove(pos);
            vgdev->vbuf_free_count--;
            vbuf = container_of(pos, struct virtio_gpu_vbuf, pool_node);
        }
        spin_unlock_irqrestore(&vgdev->vbuf_pool_lock, rflags);

        if (vbuf) {
            vbuf->cmd_size           = 0;
            vbuf->resp_size          = 0;
            vbuf->extra_out_pages    = NULL;
            vbuf->extra_out_count    = 0;
            vbuf->extra_out_last_len = 0;
            vbuf->extra_in_pages     = NULL;
            vbuf->extra_in_count     = 0;
            vbuf->extra_in_last_len  = 0;
            vbuf->user_resp          = NULL;
            vbuf->user_resp_size     = 0;
            vbuf->fence              = NULL;
            vbuf->objs               = NULL;
            vbuf->num_objs           = 0;
            vbuf->resp_cb            = NULL;
            vbuf->cb_data            = NULL;
            vbuf->error              = 0;
            vbuf->done               = false;
            vbuf->async              = false;
            memset(vbuf->dma_page + VIRTGPU_VBUF_CMD_MAX, 0, sizeof(struct virtio_gpu_ctrl_hdr));
            return vbuf;
        }

        /* Reclaim any completed requests before sleeping or spinning. */
        virtgpu_vq_drain_ctrlq(vgdev);

        if (can_yield && !emergency && vgdev->irq_enabled && __atomic_load_n(&vgdev->vq_worker_running, __ATOMIC_ACQUIRE)) {
            if (sched_ticks() >= deadline) return NULL;
            wait_queue_prepare(&vgdev->vbuf_pool_wq);
            if (!ilist_is_empty(&vgdev->vbuf_free_list)) {
                wait_queue_cancel(&vgdev->vbuf_pool_wq);
                continue;
            }
            (void)wait_queue_wait_timed(&vgdev->vbuf_pool_wq, virtgpu_next_recheck_deadline(deadline));
        } else {
            if (++poll_spins > VIRTGPU_POLL_WAIT_LOOPS) return NULL;
            cpu_relax();
        }
    }
}

/* Retain a set of GEM objects on @vbuf until host execution finishes. */
void virtgpu_vbuf_set_objs(struct virtio_gpu_vbuf *vbuf, struct drm_gem_object **objs, uint32_t num_objs)
{
    if (!vbuf || !objs || !num_objs) return;
    struct drm_gem_object **arr = calloc(num_objs, sizeof(*arr));
    if (!arr) return;
    for (uint32_t i = 0; i < num_objs; i++) {
        if (objs[i]) drm_gem_object_get(objs[i]);
        arr[i] = objs[i];
    }
    vbuf->objs     = arr;
    vbuf->num_objs = num_objs;
}

/* Enqueue @vbuf onto ctrlq (using SG/indirect when extra pages are attached) and kick doorbell. */
static int virtgpu_vbuf_enqueue(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    if (!vgdev || !vbuf || !vbuf->cmd_size || vbuf->cmd_size > VIRTGPU_VBUF_CMD_MAX) return -EINVAL;
    if (!vbuf->extra_in_count && (!vbuf->resp_size || vbuf->resp_size > VIRTGPU_VBUF_RESP_MAX)) return -EINVAL;

    uint32_t out_cnt = 1U + (uint32_t)vbuf->extra_out_count;
    uint32_t in_cnt  = vbuf->extra_in_count ? (uint32_t)vbuf->extra_in_count : 1U;

    struct vp_sg_entry  stack_out[8];
    struct vp_sg_entry  stack_in[4];
    struct vp_sg_entry *out_sgs = (out_cnt <= 8) ? stack_out : calloc(out_cnt, sizeof(*out_sgs));
    struct vp_sg_entry *in_sgs  = (in_cnt <= 4) ? stack_in : calloc(in_cnt, sizeof(*in_sgs));
    if (!out_sgs || !in_sgs) {
        if (out_sgs != stack_out) free(out_sgs);
        if (in_sgs != stack_in) free(in_sgs);
        return -ENOMEM;
    }

    out_sgs[0] = (struct vp_sg_entry) {.phys = vbuf->dma_page_phys, .len = vbuf->cmd_size};
    for (size_t i = 0; i < vbuf->extra_out_count; i++) {
        uint32_t len   = (i + 1 == vbuf->extra_out_count) ? vbuf->extra_out_last_len : (uint32_t)PAGE_4K_SIZE;
        out_sgs[1 + i] = (struct vp_sg_entry) {.phys = vbuf->extra_out_pages[i], .len = len};
    }

    if (vbuf->extra_in_count) {
        for (size_t i = 0; i < vbuf->extra_in_count; i++) {
            uint32_t len = (i + 1 == vbuf->extra_in_count) ? vbuf->extra_in_last_len : (uint32_t)PAGE_4K_SIZE;
            in_sgs[i]    = (struct vp_sg_entry) {.phys = vbuf->extra_in_pages[i], .len = len};
        }
    } else {
        in_sgs[0] = (struct vp_sg_entry) {.phys = vbuf->dma_page_phys + VIRTGPU_VBUF_CMD_MAX, .len = vbuf->resp_size};
    }

    int      ret        = 0;
    bool     can_yield  = virtgpu_can_yield();
    uint64_t deadline   = can_yield ? (sched_ticks() + VIRTGPU_QUEUE_TIMEOUT_TICKS) : 0;
    uint32_t poll_spins = 0;

    for (;;) {
        spin_lock(&vgdev->ctrlq_lock);
        ret = virtqueue_add_sgs(&vgdev->ctrlq, out_sgs, out_cnt, in_sgs, in_cnt, vbuf);
        if (ret == 0) virtqueue_kick(&vgdev->ctrlq);
        spin_unlock(&vgdev->ctrlq_lock);

        if (ret != -ENOSPC) break;

        virtgpu_vq_drain_ctrlq(vgdev);
        if (can_yield && vgdev->irq_enabled && __atomic_load_n(&vgdev->vq_worker_running, __ATOMIC_ACQUIRE)) {
            if (sched_ticks() >= deadline) {
                ret = -ETIMEDOUT;
                break;
            }
            wait_queue_prepare(&vgdev->vbuf_pool_wq);
            (void)wait_queue_wait_timed(&vgdev->vbuf_pool_wq, virtgpu_next_recheck_deadline(deadline));
        } else {
            if (++poll_spins > VIRTGPU_POLL_WAIT_LOOPS) {
                ret = -ETIMEDOUT;
                break;
            }
            cpu_relax();
        }
    }

    if (out_sgs != stack_out) free(out_sgs);
    if (in_sgs != stack_in) free(in_sgs);
    return ret;
}

/* Submit an async vbuf (takes ownership of vbuf on success and frees on completion). */
int virtgpu_vbuf_submit_async(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    if (!vgdev || !vbuf) return -EINVAL;
    vbuf->async = true;
    int ret     = virtgpu_vbuf_enqueue(vgdev, vbuf);
    if (ret < 0) {
        if (vbuf->fence) virtgpu_fence_signal_one(vbuf->fence, ret);
        virtgpu_vbuf_free(vgdev, vbuf);
    }
    return ret;
}

/* Submit a synchronous vbuf, wait for completion (IRQ or poll fallback), and free vbuf. */
int virtgpu_vbuf_submit_sync(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf)
{
    if (!vgdev || !vbuf) return -EINVAL;
    vbuf->async = false;

    int ret = virtgpu_vbuf_enqueue(vgdev, vbuf);
    if (ret < 0) {
        if (vbuf->fence) virtgpu_fence_signal_one(vbuf->fence, ret);
        virtgpu_vbuf_free(vgdev, vbuf);
        return ret;
    }

    bool     can_yield  = virtgpu_can_yield();
    bool     use_worker = vgdev->irq_enabled && can_yield && __atomic_load_n(&vgdev->vq_worker_running, __ATOMIC_ACQUIRE);
    uint64_t deadline   = can_yield ? (sched_ticks() + VIRTGPU_QUEUE_TIMEOUT_TICKS) : 0;
    uint32_t fast_polls = 0;
    uint32_t timeout    = 0;

    while (!__atomic_load_n(&vbuf->done, __ATOMIC_ACQUIRE)) {
        /* Opportunistically drain in caller context for fast-path microsecond completion. */
        virtgpu_vq_drain_ctrlq(vgdev);
        if (__atomic_load_n(&vbuf->done, __ATOMIC_ACQUIRE)) break;

        if (use_worker) {
            if (fast_polls++ < VIRTGPU_FAST_POLL_COUNT) {
                cpu_relax();
                continue;
            }
            if (sched_ticks() >= deadline) {
                virtgpu_vq_drain_ctrlq(vgdev);
                if (__atomic_load_n(&vbuf->done, __ATOMIC_ACQUIRE)) break;
                virtgpu_mark_queues_broken(vgdev);
                virtgpu_vbuf_free(vgdev, vbuf);
                return -EIO;
            }
            wait_queue_prepare(&vbuf->waitq);
            if (__atomic_load_n(&vbuf->done, __ATOMIC_ACQUIRE)) {
                wait_queue_cancel(&vbuf->waitq);
                break;
            }
            (void)wait_queue_wait_timed(&vbuf->waitq, virtgpu_next_recheck_deadline(deadline));
        } else {
            if (++timeout > VIRTGPU_POLL_WAIT_LOOPS) {
                virtgpu_vq_drain_ctrlq(vgdev);
                if (__atomic_load_n(&vbuf->done, __ATOMIC_ACQUIRE)) break;
                virtgpu_mark_queues_broken(vgdev);
                virtgpu_vbuf_free(vgdev, vbuf);
                return -EIO;
            }
            if ((timeout & 0x3fffU) == 0 && can_yield)
                sched_yield();
            else
                cpu_relax();
        }
    }

    ret = vbuf->error;
    virtgpu_vbuf_free(vgdev, vbuf);
    return ret;
}

/* Virtqueue initialisation / teardown */
int virtgpu_vq_init(struct virtio_gpu_device *vgdev)
{
    struct vp_device *vp = vgdev->vp_dev;
    int               ret;

    vgdev->ctrlq_lock.lock     = 0;
    vgdev->ctrlq_lock.rflags   = 0;
    vgdev->vbuf_pool_lock.lock = 0;
    vgdev->vbuf_free_count     = 0;
    vgdev->shutting_down       = false;
    vgdev->vq_worker_running   = false;
    ilist_init(&vgdev->vbuf_free_list);
    wait_queue_init(&vgdev->vbuf_pool_wq);
    wait_queue_init(&vgdev->ctrlq_irq_wq);

    ret = vp_setup_vq(vp, VIRTGPU_CTRLQ, VIRTGPU_VQ_NUM, &vgdev->ctrlq);
    if (ret) {
        plogk("virtgpu: Failed to set up control virtqueue: %d\n", ret);
        return ret;
    }

    ret = vp_setup_vq(vp, VIRTGPU_CURSORQ, VIRTGPU_VQ_NUM, &vgdev->cursorq);
    if (ret) {
        plogk("virtgpu: Failed to set up cursor virtqueue: %d\n", ret);
        vp_del_vq(&vgdev->ctrlq);
        return ret;
    }

    vgdev->vbuf_pool = calloc(VIRTGPU_VBUF_POOL_SIZE, sizeof(struct virtio_gpu_vbuf));
    if (!vgdev->vbuf_pool) {
        vp_del_vq(&vgdev->cursorq);
        vp_del_vq(&vgdev->ctrlq);
        return -ENOMEM;
    }

    for (uint32_t i = 0; i < VIRTGPU_VBUF_POOL_SIZE; i++) {
        uint64_t phys = alloc_frames(1);
        if (!phys) {
            for (uint32_t j = 0; j < i; j++) free_frames(vgdev->vbuf_pool[j].dma_page_phys, 1);
            free(vgdev->vbuf_pool);
            vgdev->vbuf_pool = NULL;
            vp_del_vq(&vgdev->cursorq);
            vp_del_vq(&vgdev->ctrlq);
            return -ENOMEM;
        }
        struct virtio_gpu_vbuf *vbuf = &vgdev->vbuf_pool[i];
        vbuf->dma_page_phys          = phys;
        vbuf->dma_page               = phys_to_virt(phys);
        memset(vbuf->dma_page, 0, PAGE_4K_SIZE);
        wait_queue_init(&vbuf->waitq);
        ilist_init(&vbuf->pool_node);
        (void)ilist_insert_before(&vgdev->vbuf_free_list, &vbuf->pool_node);
        vgdev->vbuf_free_count++;
    }

    /* Cursor moves are input-hot; keep one pre-allocated 4K DMA page. */
    vgdev->cursorq_dma_cmd_phys = alloc_frames(1);
    vgdev->cursorq_dma_cmd      = vgdev->cursorq_dma_cmd_phys ? phys_to_virt(vgdev->cursorq_dma_cmd_phys) : NULL;
    if (!vgdev->cursorq_dma_cmd) {
        if (vgdev->cursorq_dma_cmd_phys) free_frames(vgdev->cursorq_dma_cmd_phys, 1);
        vgdev->cursorq_dma_cmd_phys = 0;
    }

    if (virtgpu_irq_init(vgdev)) plogk("virtgpu: MSI/MSI-X unavailable; falling back to queue polling.\n");
    (void)kernel_worker_register("virtgpu-vq", virtgpu_vq_worker_main, vgdev, &vgdev->vq_worker_task);
    plogk("virtgpu: Virtqueues initialised (ctrlq=%d, cursorq=%d, irq=%d, indirect=%d)\n", vgdev->ctrlq.num_max, vgdev->cursorq.num_max, vgdev->irq_enabled ? vgdev->irq_vector : -1,
          vgdev->ctrlq.use_indirect ? 1 : 0);
    return 0;
}

/* Tear down the control and cursor virtqueues cleanly. */
void virtgpu_vq_fini(struct virtio_gpu_device *vgdev)
{
    if (!vgdev) return;

    __atomic_store_n(&vgdev->shutting_down, true, __ATOMIC_RELEASE);
    (void)wait_queue_wake_all(&vgdev->ctrlq_irq_wq);
    (void)wait_queue_wake_all(&vgdev->vbuf_pool_wq);

    if (vgdev->vp_dev) vp_reset_device(vgdev->vp_dev);
    virtgpu_irq_fini(vgdev);
    virtgpu_fence_drv_fini(&vgdev->fence_drv);

    vp_del_vq(&vgdev->cursorq);
    vp_del_vq(&vgdev->ctrlq);

    if (vgdev->vbuf_pool) {
        for (uint32_t i = 0; i < VIRTGPU_VBUF_POOL_SIZE; i++) {
            virtgpu_vbuf_release_extras(&vgdev->vbuf_pool[i]);
            virtgpu_vbuf_release_objs(&vgdev->vbuf_pool[i]);
            if (vgdev->vbuf_pool[i].dma_page_phys) free_frames(vgdev->vbuf_pool[i].dma_page_phys, 1);
        }
        free(vgdev->vbuf_pool);
        vgdev->vbuf_pool = NULL;
    }
    if (vgdev->cursorq_dma_cmd_phys) {
        free_frames(vgdev->cursorq_dma_cmd_phys, 1);
        vgdev->cursorq_dma_cmd_phys = 0;
    }
    vgdev->cursorq_dma_cmd = NULL;
}

/* Helper populating a vbuf from arbitrary kernel buffers using inline dma_page + SG extra pages. */
static int virtgpu_vbuf_prepare_copy(struct virtio_gpu_vbuf *vbuf, const void *cmd, uint32_t cmd_size, void *resp, uint32_t resp_size)
{
    if (!cmd || !resp || !cmd_size || !resp_size) return -EINVAL;

    if (cmd_size <= VIRTGPU_VBUF_CMD_MAX) {
        memcpy(vbuf->dma_page, cmd, cmd_size);
        vbuf->cmd_size = cmd_size;
    } else {
        uint32_t hdr_len = (uint32_t)sizeof(struct virtio_gpu_ctrl_hdr);
        if (cmd_size < hdr_len) return -EINVAL;
        memcpy(vbuf->dma_page, cmd, hdr_len);
        vbuf->cmd_size = hdr_len;

        uint32_t rem          = cmd_size - hdr_len;
        size_t   npages       = ALIGN_UP((size_t)rem, PAGE_4K_SIZE) / PAGE_4K_SIZE;
        vbuf->extra_out_pages = calloc(npages, sizeof(uint64_t));
        if (!vbuf->extra_out_pages) return -ENOMEM;
        vbuf->extra_out_count = npages;

        const uint8_t *src = (const uint8_t *)cmd + hdr_len;
        for (size_t i = 0; i < npages; i++) {
            uint64_t phys = alloc_frames(1);
            if (!phys) return -ENOMEM;
            vbuf->extra_out_pages[i] = phys;
            uint32_t chunk           = MIN((uint32_t)PAGE_4K_SIZE, rem);
            memcpy(phys_to_virt(phys), src, chunk);
            src += chunk;
            rem -= chunk;
            if (i + 1 == npages) vbuf->extra_out_last_len = chunk;
        }
    }

    if (resp_size <= VIRTGPU_VBUF_RESP_MAX) {
        memset(vbuf->dma_page + VIRTGPU_VBUF_CMD_MAX, 0, resp_size);
        vbuf->resp_size = resp_size;
    } else {
        size_t npages        = ALIGN_UP((size_t)resp_size, PAGE_4K_SIZE) / PAGE_4K_SIZE;
        vbuf->extra_in_pages = calloc(npages, sizeof(uint64_t));
        if (!vbuf->extra_in_pages) return -ENOMEM;
        vbuf->extra_in_count = npages;

        uint32_t rem = resp_size;
        for (size_t i = 0; i < npages; i++) {
            uint64_t phys = alloc_frames(1);
            if (!phys) return -ENOMEM;
            vbuf->extra_in_pages[i] = phys;
            uint32_t chunk          = MIN((uint32_t)PAGE_4K_SIZE, rem);
            memset(phys_to_virt(phys), 0, PAGE_4K_SIZE);
            rem -= chunk;
            if (i + 1 == npages) vbuf->extra_in_last_len = chunk;
        }
        vbuf->resp_size = resp_size;
    }

    vbuf->user_resp      = resp;
    vbuf->user_resp_size = resp_size;
    return 0;
}

/*
 * Publish a group of ordered commands into ctrlq (under a single kick when possible)
 * and wait for all responses cleanly.
 */
int virtgpu_ctrl_cmd_batch(struct virtio_gpu_device *vgdev, struct virtgpu_vq_command *commands, uint32_t count)
{
    if (!vgdev || !commands || !count) return -EINVAL;
    for (uint32_t i = 0; i < count; i++)
        if (!commands[i].cmd || !commands[i].resp || commands[i].cmd_size <= 0 || commands[i].resp_size <= 0) return -EINVAL;

    int first_err = 0;
    for (uint32_t i = 0; i < count; i++) {
        bool                    last = (i + 1 == count);
        struct virtio_gpu_vbuf *vbuf = virtgpu_vbuf_alloc(vgdev, true);
        if (!vbuf) return first_err ? first_err : -ENOMEM;

        int ret = virtgpu_vbuf_prepare_copy(vbuf, commands[i].cmd, (uint32_t)commands[i].cmd_size, commands[i].resp, (uint32_t)commands[i].resp_size);
        if (ret < 0) {
            virtgpu_vbuf_free(vgdev, vbuf);
            return first_err ? first_err : ret;
        }

        if (last) {
            struct virtio_gpu_ctrl_hdr *hdr = (struct virtio_gpu_ctrl_hdr *)vbuf->dma_page;
            if (!(hdr->flags & VIRTIO_GPU_FLAG_FENCE)) {
                struct virtio_gpu_fence *f = virtgpu_fence_alloc(&vgdev->fence_drv, 0, false);
                if (f) {
                    virtgpu_fence_emit(f, hdr);
                    vbuf->fence = f;
                }
            }
            ret = virtgpu_vbuf_submit_sync(vgdev, vbuf);
            if (ret < 0 && !first_err) first_err = ret;
        } else {
            /* Do not retain pointers to caller stack response structs across async submit. */
            vbuf->user_resp      = NULL;
            vbuf->user_resp_size = 0;
            ret                  = virtgpu_vbuf_submit_async(vgdev, vbuf);
            if (ret < 0 && !first_err) first_err = ret;
        }
    }

    return first_err;
}

/* Submit one control command synchronously and optionally extract fence_id. */
int virtgpu_ctrl_cmd(struct virtio_gpu_device *vgdev, void *cmd, int cmd_size, void *resp, int resp_size, uint64_t *fence_id)
{
    if (!vgdev || !cmd || !resp || cmd_size <= 0 || resp_size <= 0) return -EINVAL;

    struct virtio_gpu_vbuf *vbuf = virtgpu_vbuf_alloc(vgdev, true);
    if (!vbuf) return -ENOMEM;

    int ret = virtgpu_vbuf_prepare_copy(vbuf, cmd, (uint32_t)cmd_size, resp, (uint32_t)resp_size);
    if (ret < 0) {
        virtgpu_vbuf_free(vgdev, vbuf);
        return ret;
    }

    ret = virtgpu_vbuf_submit_sync(vgdev, vbuf);
    if (ret == 0 && fence_id) *fence_id = ((const struct virtio_gpu_ctrl_hdr *)resp)->fence_id;
    return ret;
}

/* Submit one output-only cursor command. */
int virtgpu_cursor_cmd(struct virtio_gpu_device *vgdev, void *cmd, int cmd_size)
{
    uint32_t command_type;
    uint32_t timeout    = 0;
    uint32_t fast_polls = 0;
    int      ret        = 0;
    size_t   dma_pages;
    uint64_t dma_phys;
    void    *dma_cmd;
    bool     pooled;
    bool     can_yield;
    bool     defer_waits;

    if (!vgdev || !cmd || cmd_size < (int)sizeof(struct virtio_gpu_ctrl_hdr)) return -EINVAL;

    command_type = ((struct virtio_gpu_ctrl_hdr *)cmd)->type;
    pooled       = (size_t)cmd_size <= PAGE_4K_SIZE && vgdev->cursorq_dma_cmd;

    if (pooled) {
        dma_pages = 0;
        dma_phys  = vgdev->cursorq_dma_cmd_phys;
        dma_cmd   = vgdev->cursorq_dma_cmd;
    } else {
        dma_pages = ALIGN_UP((size_t)cmd_size, PAGE_4K_SIZE) / PAGE_4K_SIZE;
        dma_phys  = alloc_frames(dma_pages);
        if (!dma_phys) return -ENOMEM;
        dma_cmd = phys_to_virt(dma_phys);
    }

    mutex_lock(&vgdev->cursorq_cmd_lock);
    memcpy(dma_cmd, cmd, (size_t)cmd_size);
    ret = virtqueue_add(&vgdev->cursorq, dma_cmd, cmd_size, 0);
    if (!ret) {
        uint32_t len;
        virtqueue_kick(&vgdev->cursorq);
        uint64_t overall_deadline = __atomic_load_n(&scheduler.started, __ATOMIC_ACQUIRE) ? sched_ticks() + VIRTGPU_QUEUE_TIMEOUT_TICKS : 0;

        can_yield   = virtgpu_can_yield();
        defer_waits = vgdev->irq_enabled && can_yield;

        for (;;) {
            void *completed = virtqueue_get_buf(&vgdev->cursorq, &len);
            if (completed == dma_cmd) break;
            if (defer_waits) {
                if (fast_polls++ < VIRTGPU_FAST_POLL_COUNT) {
                    cpu_relax();
                    continue;
                }
                if (sched_ticks() >= overall_deadline) {
                    if (virtqueue_get_buf(&vgdev->cursorq, &len) == dma_cmd) break;
                    virtgpu_mark_queues_broken(vgdev);
                    ret = -EIO;
                    break;
                }
                wait_queue_prepare(&vgdev->cursorq_complete_wait);
                completed = virtqueue_get_buf(&vgdev->cursorq, &len);
                if (completed == dma_cmd) {
                    wait_queue_cancel(&vgdev->cursorq_complete_wait);
                    break;
                }
                (void)wait_queue_wait_timed(&vgdev->cursorq_complete_wait, virtgpu_next_recheck_deadline(overall_deadline));
                continue;
            }
            if (++timeout > VIRTGPU_POLL_WAIT_LOOPS) {
                if (virtqueue_get_buf(&vgdev->cursorq, &len) == dma_cmd) break;
                virtgpu_mark_queues_broken(vgdev);
                ret = -EIO;
                break;
            }
            if ((timeout & 0x3fffU) == 0 && can_yield)
                sched_yield();
            else
                cpu_relax();
        }
    }
    mutex_unlock(&vgdev->cursorq_cmd_lock);
    if (!pooled) free_frames(dma_phys, dma_pages);
    if (ret == -EIO) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("virtgpu: Timed out waiting for cursor command 0x%04x\n", command_type);
    }
    return ret;
}

#endif
