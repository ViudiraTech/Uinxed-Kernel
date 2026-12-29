/*
 *
 *      tpm_vfs.c
 *      TPM character devices (/dev/tpm0, /dev/tpmrm0)
 *
 *      2026/8/6 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/base/device.h>
#include <drivers/char/tpm/tpm_vfs.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/byteorder.h>
#include <mem/heap.h>
#include <process/uaccess.h>

#if CONFIG_TPM

/* Return true for transient object and session handles that FlushContext accepts. */
static bool tpm_rm_trackable_handle(uint32_t handle)
{
    uint32_t type = handle & 0xFF000000u;
    return type == 0x80000000u || type == 0x02000000u || type == 0x03000000u;
}

/* Record a transient handle created through this resource-manager open. */
static void tpm_rm_add_handle(tpm_chardev_state_t *state, uint32_t handle)
{
    if (!state || !state->is_rm || !tpm_rm_trackable_handle(handle)) return;
    for (size_t i = 0; i < state->handle_count; i++)
        if (state->handles[i] == handle) return;
    if (state->handle_count < TPM_RM_MAX_HANDLES) state->handles[state->handle_count++] = handle;
}

/* Forget a handle that the caller has already flushed. */
static void tpm_rm_remove_handle(tpm_chardev_state_t *state, uint32_t handle)
{
    if (!state || !state->is_rm) return;
    for (size_t i = 0; i < state->handle_count; i++) {
        if (state->handles[i] == handle) {
            state->handles[i] = state->handles[state->handle_count - 1];
            state->handle_count--;
            return;
        }
    }
}

/* Decode the parts of a command needed for resource tracking before it is overwritten. */
static void tpm_cmd_meta_parse(const uint8_t *command, size_t length, tpm_cmd_meta_t *meta)
{
    memset(meta, 0, sizeof(*meta));
    if (!command || length < TPM_HEADER_SIZE) return;
    meta->tag     = load_be16(command);
    meta->is_tpm2 = (meta->tag == TPM2_ST_NO_SESSIONS || meta->tag == TPM2_ST_SESSIONS);
    meta->cc      = load_be32(command + 6);
    if (length >= TPM_HEADER_SIZE + 4) meta->handle0 = load_be32(command + TPM_HEADER_SIZE);
    if (length >= TPM_HEADER_SIZE + 8) meta->handle1 = load_be32(command + TPM_HEADER_SIZE + 4);
}

/* Track transient handles created, consumed or invalidated by a TPM 2.0 response. */
static void tpm_rm_note_response(tpm_chardev_state_t *state, const tpm_cmd_meta_t *meta, const uint8_t *response, size_t length)
{
    if (!state || !state->is_rm || !meta || !meta->is_tpm2 || !response || length < TPM_HEADER_SIZE) return;

    uint16_t tag = load_be16(response);
    if (tag != TPM2_ST_NO_SESSIONS && tag != TPM2_ST_SESSIONS) return;
    if (load_be32(response + 6) != 0) return;

    switch (meta->cc) {
        case TPM2_CC_CREATE_PRIMARY :
        case TPM2_CC_LOAD :
        case TPM2_CC_LOAD_EXTERNAL :
        case TPM2_CC_CREATE_LOADED :
        case TPM2_CC_CONTEXT_LOAD :
        case TPM2_CC_START_AUTH_SESSION :
        case TPM2_CC_HMAC_START :
        case TPM2_CC_HASH_SEQ_START :
            if (length >= TPM_HEADER_SIZE + 4) tpm_rm_add_handle(state, load_be32(response + TPM_HEADER_SIZE));
            break;
        case TPM2_CC_FLUSH_CONTEXT :
        case TPM2_CC_SEQUENCE_COMPLETE :
            tpm_rm_remove_handle(state, meta->handle0);
            break;
        case TPM2_CC_EVENT_SEQ_COMPLETE :
            tpm_rm_remove_handle(state, meta->handle0);
            tpm_rm_remove_handle(state, meta->handle1);
            break;
        case TPM2_CC_STARTUP :
        case TPM2_CC_CLEAR :
            state->handle_count = 0;
            break;
        default :
            break;
    }
}

/* Flush every transient handle still owned by this open (last descriptor closed). */
static void tpm_rm_flush_handles(tpm_chardev_state_t *state)
{
    tpm_device_t *tpm = tpm_get_device();
    if (!state || !state->is_rm || !tpm) return;
    for (size_t i = 0; i < state->handle_count; i++) {
        uint8_t flush[TPM_HEADER_SIZE + 4];
        store_be16(&flush[0], TPM2_ST_NO_SESSIONS);
        store_be32(&flush[2], (uint32_t)sizeof(flush));
        store_be32(&flush[6], TPM2_CC_FLUSH_CONTEXT);
        store_be32(&flush[10], state->handles[i]);
        (void)tpm_transmit(tpm, flush, sizeof(flush), sizeof(flush));
    }
    state->handle_count = 0;
}

/* Allocate per-open state for a TPM character device. */
static int tpm_chardev_open(vfs_node_t node, uint64_t flags, void **private_data)
{
    (void)flags;
    tpm_chardev_state_t *state = calloc(1, sizeof(*state));
    if (!state) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("tpm: Failed to allocate TPM device state.\n");
        return -ENOMEM;
    }
    mutex_init(&state->lock);
    state->is_rm  = node && node->rdev == MKDEV(TPM_DEV_MAJOR, TPMRM0_MINOR);
    *private_data = state;
    return 0;
}

/* Flush tpmrm0-owned handles and free the per-open state. */
static void tpm_chardev_release(vfs_node_t node, void *private_data)
{
    (void)node;
    tpm_chardev_state_t *state = private_data;
    if (!state) return;
    tpm_rm_flush_handles(state);
    free(state);
}

/* Execute a command already staged in state->command and stage the response. */
static int64_t tpm_chardev_run(tpm_chardev_state_t *state, tpm_device_t *tpm, size_t size)
{
    tpm_cmd_meta_t meta;
    tpm_cmd_meta_parse(state->command, size, &meta);

    /* tpm_transmit() sends the command buffer and returns the response length in the same buffer (in-place). */
    int rc = tpm_transmit(tpm, state->command, TPM_BUFSIZE, size);
    if (rc < 0) return (int64_t)rc;

    state->response_len = (size_t)rc;
    memcpy(state->response, state->command, state->response_len);
    state->has_response = true;
    state->read_offset  = 0;
    tpm_rm_note_response(state, &meta, state->response, state->response_len);
    return (int64_t)size;
}

/* Submit a kernel-buffer command and stage the response for the subsequent read(). */
static int64_t tpm_chardev_write(void *ctx, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size)
{
    tpm_chardev_state_t *state = private_data;
    tpm_device_t        *tpm   = tpm_get_device();
    int64_t              rc;

    (void)ctx;
    (void)flags;
    (void)offset;

    if (!state || !tpm || (!addr && size)) return -EINVAL;
    if (!size) return 0;
    if (size > tpm_device_max_xfer(tpm) || size > TPM_BUFSIZE) return -EINVAL;

    mutex_lock(&state->lock);
    memcpy(state->command, addr, size);
    rc = tpm_chardev_run(state, tpm, size);
    mutex_unlock(&state->lock);
    return rc;
}

/* Submit a userspace-buffer command straight from the syscall path (no 4 KiB bounce chunking). */
static int64_t tpm_chardev_write_user(void *ctx, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc)
{
    tpm_chardev_state_t *state = private_data;
    tpm_device_t        *tpm   = tpm_get_device();
    int64_t              rc;

    (void)ctx;
    (void)flags;
    (void)offset;

    if (!state || !tpm || (!addr && size)) return -EINVAL;
    if (!size) return 0;
    if (size > tpm_device_max_xfer(tpm) || size > TPM_BUFSIZE) return -EINVAL;

    mutex_lock(&state->lock);
    if (copy_from_user_process_nofault_current(proc, state->command, addr, size)) {
        if (!user_access_ok_process(proc, addr, size, 0) || copy_from_user_process_nofault_current(proc, state->command, addr, size)) {
            mutex_unlock(&state->lock);
            return -EFAULT;
        }
    }

    rc = tpm_chardev_run(state, tpm, size);
    mutex_unlock(&state->lock);
    return rc;
}

/* Copy buffered response data to a kernel or userspace buffer. */
static int64_t tpm_chardev_read_common(tpm_chardev_state_t *state, void *addr, size_t size, struct process *proc, bool user)
{
    if (!state || (!addr && size)) return -EINVAL;
    if (!size) return 0;

    mutex_lock(&state->lock);
    if (!state->has_response || state->read_offset >= state->response_len) {
        mutex_unlock(&state->lock);
        return 0;
    }

    size_t         available = state->response_len - state->read_offset;
    size_t         actual    = size < available ? size : available;
    const uint8_t *source    = state->response + state->read_offset;
    if (user) {
        if (copy_to_user_process_nofault_current(proc, addr, source, actual)) {
            if (!user_access_ok_process(proc, addr, actual, 1) || copy_to_user_process_nofault_current(proc, addr, source, actual)) {
                mutex_unlock(&state->lock);
                return -EFAULT;
            }
        }
    } else {
        memcpy(addr, source, actual);
    }

    state->read_offset += actual;
    mutex_unlock(&state->lock);
    return (int64_t)actual;
}

/* Return buffered response data staged by the last write(). */
static int64_t tpm_chardev_read(void *ctx, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size)
{
    (void)ctx;
    (void)flags;
    (void)offset;
    return tpm_chardev_read_common(private_data, addr, size, NULL, false);
}

/* Copy buffered response data directly into a userspace buffer (no 4 KiB bounce chunking). */
static int64_t tpm_chardev_read_user(void *ctx, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc)
{
    (void)ctx;
    (void)flags;
    (void)offset;
    return tpm_chardev_read_common(private_data, addr, size, proc, true);
}

/* No ioctls are supported on the TPM character device. */
static int tpm_chardev_ioctl(void *ctx, void *private_data, uint64_t flags, size_t request, void *argument)
{
    (void)ctx;
    (void)private_data;
    (void)flags;
    (void)request;
    (void)argument;
    return -ENOTTY;
}

/* Register /dev/tpm0 and /dev/tpmrm0 if a TPM is present. */
void tpm_vfs_init(void)
{
    static const vfs_device_ops_t tpm_ops = {
        .open            = tpm_chardev_open,
        .release         = tpm_chardev_release,
        .file_read       = tpm_chardev_read,
        .file_write      = tpm_chardev_write,
        .file_read_user  = tpm_chardev_read_user,
        .file_write_user = tpm_chardev_write_user,
        .file_ioctl      = tpm_chardev_ioctl,
    };

    if (!tpm_get_device()) return;
    if (devtmpfs_register_char_device("/dev/tpm0", MKDEV(TPM_DEV_MAJOR, TPM0_MINOR), MKDEV(TPM_DEV_MAJOR, TPM0_MINOR), file_stream, &tpm_ops) == 0) devtmpfs_set_mode("/dev/tpm0", 0600);
    if (devtmpfs_register_char_device("/dev/tpmrm0", MKDEV(TPM_DEV_MAJOR, TPMRM0_MINOR), MKDEV(TPM_DEV_MAJOR, TPMRM0_MINOR), file_stream, &tpm_ops) == 0) devtmpfs_set_mode("/dev/tpmrm0", 0600);
}

#endif
