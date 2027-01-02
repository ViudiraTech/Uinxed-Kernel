/*
 *
 *      tpm_crb.c
 *      TPM CRB (Command Response Buffer) interface implementation
 *
 *      2026/7/23 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <drivers/char/tpm/tpm.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/util/byteorder.h>
#include <mem/hhdm.h>

#if CONFIG_TPM

typedef struct crb_reg32_ctx {
        tpm_device_t *dev;
        uint32_t      offset;
        uint32_t      mask;
        uint32_t      expected;
} crb_reg32_ctx_t;

/* Return the MMIO address of a CRB register. */
static void *crb_reg_addr(tpm_device_t *dev, uint32_t offset)
{
    return (void *)((uintptr_t)dev->mmio_base + offset);
}

/* Read a 32-bit CRB register. */
static uint32_t crb_read32(tpm_device_t *dev, uint32_t offset)
{
    return mmio_read32(crb_reg_addr(dev, offset));
}

/* Write a 32-bit CRB register. */
static void crb_write32(tpm_device_t *dev, uint32_t offset, uint32_t value)
{
    mmio_write32(crb_reg_addr(dev, offset), value);
}

/* Poll context: returns 1 when the register matches the expected mask. */
static int check_reg32(void *ctx)
{
    crb_reg32_ctx_t *c   = (crb_reg32_ctx_t *)ctx;
    uint32_t         val = crb_read32(c->dev, c->offset);
    return ((val & c->mask) == c->expected) ? 1 : 0;
}

/* Wait until a CRB register matches the mask or the timeout expires. */
static int crb_wait_reg32(tpm_device_t *dev, uint32_t offset, uint32_t mask, uint32_t expected, uint32_t timeout_ms)
{
    crb_reg32_ctx_t ctx;
    ctx.dev      = dev;
    ctx.offset   = offset;
    ctx.mask     = mask;
    ctx.expected = expected;

    if (check_reg32(&ctx)) return 0;
    return tpm_poll_timeout(check_reg32, &ctx, timeout_ms) ? 0 : -ETIMEDOUT;
}

/* Return the CRB start status. */
static uint8_t crb_status(tpm_device_t *dev)
{
    uint32_t start = crb_read32(dev, CRB_CTRL_START_OFFSET);
    if (!(start & CRB_START_INVOKE)) return CRB_DRV_STS_COMPLETE;
    return 0;
}

/* Request the CRB command-ready state. */
static int crb_cmd_ready(tpm_device_t *dev)
{
    crb_write32(dev, CRB_CTRL_REQ_OFFSET, CRB_CTRL_REQ_CMD_READY);
    return crb_wait_reg32(dev, CRB_CTRL_REQ_OFFSET, CRB_CTRL_REQ_CMD_READY, 0, dev->timeout_c);
}

/* Put the CRB into the idle state. */
static int crb_go_idle(tpm_device_t *dev)
{
    crb_write32(dev, CRB_CTRL_REQ_OFFSET, CRB_CTRL_REQ_GO_IDLE);
    return crb_wait_reg32(dev, CRB_CTRL_REQ_OFFSET, CRB_CTRL_REQ_GO_IDLE, 0, dev->timeout_c);
}

/* Request CRB locality 0. */
static int crb_request_locality(tpm_device_t *dev, int l)
{
    (void)l;
    uint32_t value = CRB_LOC_STATE_LOC_ASSIGNED | CRB_LOC_STATE_TPM_REG_VALID;

    crb_write32(dev, CRB_LOC_CTRL_OFFSET, CRB_LOC_CTRL_REQUEST_ACCESS);

    int rc = crb_wait_reg32(dev, CRB_LOC_STATE_OFFSET, value, value, dev->timeout_c);
    if (rc < 0) return -ETIMEDOUT;
    dev->locality = 0;
    return 0;
}

/* Relinquish CRB locality 0. */
static void crb_relinquish_locality(tpm_device_t *dev, int l)
{
    (void)l;
    uint32_t mask  = CRB_LOC_STATE_LOC_ASSIGNED | CRB_LOC_STATE_TPM_REG_VALID;
    uint32_t value = CRB_LOC_STATE_TPM_REG_VALID;

    crb_write32(dev, CRB_LOC_CTRL_OFFSET, CRB_LOC_CTRL_RELINQUISH);
    crb_wait_reg32(dev, CRB_LOC_STATE_OFFSET, mask, value, dev->timeout_c);
    dev->locality = -1;
}

/* No-op locality request for start method 2 (handled by firmware). */
static int crb_nop_req_locality(tpm_device_t *dev, int l)
{
    (void)dev;
    (void)l;
    dev->locality = 0;
    return 0;
}

/* No-op locality release for start method 2 (handled by firmware). */
static void crb_nop_rel_locality(tpm_device_t *dev, int l)
{
    (void)dev;
    (void)l;
    dev->locality = -1;
}

/* Cancel a pending CRB command. */
static void crb_cancel(tpm_device_t *dev)
{
    crb_write32(dev, CRB_CTRL_CANCEL_OFFSET, CRB_CANCEL_INVOKE);
}

/* Send a command through the CRB. */
static int crb_send(tpm_device_t *dev, uint8_t *buf, size_t len)
{
    int rc;

    if (len > dev->crb_cmd_size) return -EINVAL;
    crb_write32(dev, CRB_CTRL_CANCEL_OFFSET, 0);

    /* Standard CRB (7,8): issue cmdReady */
    if (dev->crb_sm != ACPI_TPM2_START_METHOD) {
        rc = crb_cmd_ready(dev);
        if (rc < 0) return rc;
    }

    volatile uint8_t *cmd = (volatile uint8_t *)dev->crb_cmd_buf;
    for (size_t i = 0; i < len; i++) cmd[i] = buf[i];

    crb_write32(dev, CRB_CTRL_START_OFFSET, CRB_START_INVOKE);
    return 0;
}

/* Receive a CRB response. */
static int crb_recv(tpm_device_t *dev, uint8_t *buf, size_t maxlen)
{
    uint8_t  sts;
    int      expected;
    uint64_t deadline;
    int      has_idle = (dev->crb_sm != ACPI_TPM2_START_METHOD);

    if (maxlen < TPM_HEADER_SIZE) return -EINVAL;

    deadline = timer_monotonic_ns() + ((uint64_t)dev->timeout_c * 1000000ULL);
    for (;;) {
        sts = crb_status(dev);
        if (sts & CRB_DRV_STS_COMPLETE) break;
        if (timer_monotonic_ns() >= deadline) {
            if (has_idle) crb_go_idle(dev);
            return -ETIMEDOUT;
        }
        usleep(200);
    }

    uint32_t ctrl_sts = crb_read32(dev, CRB_CTRL_STS_OFFSET);
    if (ctrl_sts & CRB_CTRL_STS_ERROR) {
        if (has_idle) crb_go_idle(dev);
        return -EIO;
    }

    volatile uint8_t *rsp = (volatile uint8_t *)dev->crb_rsp_buf;
    for (int i = 0; i < TPM_HEADER_SIZE; i++) buf[i] = rsp[i];

    expected = load_be32(&buf[2]);
    if (expected > (int)maxlen || expected < TPM_HEADER_SIZE) {
        if (has_idle) crb_go_idle(dev);
        return -EINVAL;
    }

    for (int i = TPM_HEADER_SIZE; i < expected; i++) buf[i] = rsp[i];
    if (has_idle) crb_go_idle(dev);
    return expected;
}

/* Initialize the CRB interface. */
int tpm_crb_init(tpm_device_t *dev)
{
    uint32_t pa_low, pa_high, rsp_pa_low, rsp_pa_high;
    uint64_t cmd_pa, rsp_pa;
    uint32_t cmd_size, rsp_size;
    int      rc;
    int      is_acpi_start = (dev->crb_sm == ACPI_TPM2_START_METHOD);

    if (is_acpi_start) {
        /* Method 2: no head registers, no cmdReady/goIdle. Locality is handled by ACPI/firmware. */
        dev->request_locality    = crb_nop_req_locality;
        dev->relinquish_locality = crb_nop_rel_locality;
        dev->ready               = NULL;
        plogk("tpm_crb: ACPI Start method, skipping head regs.\n");
    } else {
        /*
         * Methods 7, 8: standard CRB with head registers.
         * Request locality to wake up the device before reading tail regs.
         */
        rc = crb_request_locality(dev, 0);
        if (rc < 0) {
            plogk("tpm_crb: Failed to request locality.\n");
            return -EIO;
        }

        rc = crb_cmd_ready(dev);
        if (rc < 0) {
            plogk("tpm_crb: Failed to enter command-ready state.\n");
            crb_relinquish_locality(dev, 0);
            return -EIO;
        }

        dev->request_locality    = crb_request_locality;
        dev->relinquish_locality = crb_relinquish_locality;
        dev->ready               = crb_go_idle;
    }

    /* Read command/response buffer addresses from tail registers */
    pa_low   = crb_read32(dev, CRB_CTRL_CMD_PA_L);
    pa_high  = crb_read32(dev, CRB_CTRL_CMD_PA_H);
    cmd_pa   = ((uint64_t)pa_high << 32) | pa_low;
    cmd_size = crb_read32(dev, CRB_CTRL_CMD_SIZE);

    rsp_pa_low  = crb_read32(dev, CRB_CTRL_RSP_PA_L);
    rsp_pa_high = crb_read32(dev, CRB_CTRL_RSP_PA_H);
    rsp_pa      = ((uint64_t)rsp_pa_high << 32) | rsp_pa_low;
    rsp_size    = crb_read32(dev, CRB_CTRL_RSP_SIZE);

    plogk("tpm_crb: CMD buf: 0x%llx (size %u), RSP buf: 0x%llx (size %u)\n", cmd_pa, cmd_size, rsp_pa, rsp_size);

    if (cmd_size == 0 || cmd_pa == 0) {
        plogk("tpm_crb: Invalid command buffer (size %u, pa 0x%llx)\n", cmd_size, cmd_pa);
        if (!is_acpi_start) {
            crb_go_idle(dev);
            crb_relinquish_locality(dev, 0);
        }
        return -EINVAL;
    }

    dev->crb_cmd_buf  = phys_to_virt(cmd_pa);
    dev->crb_cmd_size = cmd_size;

    if (rsp_pa != cmd_pa && rsp_pa != 0) {
        dev->crb_rsp_buf = phys_to_virt(rsp_pa);
    } else {
        dev->crb_rsp_buf = dev->crb_cmd_buf;
    }

    dev->status = crb_status;
    dev->send   = crb_send;
    dev->recv   = crb_recv;
    dev->cancel = crb_cancel;

    if (!is_acpi_start) {
        crb_go_idle(dev);
        crb_relinquish_locality(dev, 0);
    }
    return 0;
}

#endif
