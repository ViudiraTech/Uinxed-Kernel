/*
 *
 *      scsi_mmc.h
 *      SCSI Multimedia Commands
 *
 *      2026/12/29 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_SCSI_MMC_H_
#define INCLUDE_SCSI_MMC_H_

#include <libs/std/stdbool.h>
#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

/* Maximum number of bytes that can be written in a single packet. */
#define SCSI_MMC_WRITE_BYTES (64U * 1024U)

/* Function pointer type for sending MMC packets. */
typedef uint8_t (*scsi_mmc_packet_t)(uint8_t drive, const uint8_t *cdb, uint32_t bytes, void *buffer, size_t *length);

/* Structure representing the media properties. */
typedef struct {
        uint32_t blocks;
        uint32_t next;
        uint32_t granularity;
        bool     sequential;
} scsi_mmc_media_t;

/* Only accept current media, never the drive's list of supported profiles. */
scsi_mmc_media_t scsi_mmc_probe(scsi_mmc_packet_t send, uint8_t drive, uint32_t blocks, uint32_t block_size);

/* Recheck the medium before writing through a potentially stale open handle. */
int scsi_mmc_write_sectors(scsi_mmc_packet_t send, uint8_t drive, uint32_t blocks, uint32_t block_size, uint64_t lba, uint32_t count, const void *buffer, uint8_t *write_protected);

/* Flush the cache before writing through a potentially stale open handle. */
int scsi_mmc_flush(scsi_mmc_packet_t send, uint8_t drive);

#endif // INCLUDE_SCSI_MMC_H_
