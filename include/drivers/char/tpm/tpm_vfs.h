/*
 *
 *      tpm_vfs.h
 *      TPM character device state
 *
 *      2026/12/30 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_TPM_VFS_H_
#define INCLUDE_TPM_VFS_H_

#include <drivers/char/tpm/tpm.h>
#include <sync/mutex.h>

/* Max transient handles tracked per tpmrm0 open */
#define TPM_RM_MAX_HANDLES 16

/* Per-open state for /dev/tpm0 and /dev/tpmrm0. */
typedef struct {
        uint8_t  command[TPM_BUFSIZE];        // Request / in-place transmit buffer
        uint8_t  response[TPM_BUFSIZE];       // Staged response for read()
        size_t   response_len;
        size_t   read_offset;
        bool     has_response;
        bool     is_rm;                       // Opened via /dev/tpmrm0
        mutex_t  lock;                        // Serialises dup()ed descriptors
        uint32_t handles[TPM_RM_MAX_HANDLES]; // Transient handles owned by this open
        size_t   handle_count;
} tpm_chardev_state_t;

/* Request metadata saved before tpm_transmit() overwrites the command buffer. */
typedef struct {
        uint16_t tag;
        uint32_t cc;
        uint32_t handle0;
        uint32_t handle1;
        bool     is_tpm2;
} tpm_cmd_meta_t;

/* Register /dev/tpm0 and /dev/tpmrm0; call after devtmpfs is ready. */
#if CONFIG_TPM
void tpm_vfs_init(void);
#else
static inline void tpm_vfs_init(void) {}
#endif

#endif // INCLUDE_TPM_VFS_H_
