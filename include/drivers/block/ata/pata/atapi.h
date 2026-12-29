/*
 *
 *      atapi.h
 *      ATAPI (ATA Packet Interface) driver header
 *
 *      2026/7/23 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_ATAPI_H_
#define INCLUDE_ATAPI_H_

#include <drivers/block/ata/ata_cmds.h>
#include <drivers/block/scsi/scsi_cmds.h>
#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

#define ATAPI_IREASON_MASK 0x03
#define ATAPI_COD          0x01
#define ATAPI_IO           0x02
#define ATAPI_PKT_DMA      0x01
#define ATAPI_DMADIR       0x04

#define ATAPI_PASS_THRU 4

#define ATAPI_PROT_NODATA 0
#define ATAPI_PROT_PIO    1
#define ATAPI_PROT_DMA    2

#define ATAPI_ID_SECTOR_SIZE         0x00
#define ATAPI_ID_MAX_BYTE_COUNT      0x01
#define ATAPI_ID_CAPABILITIES        0x02
#define ATAPI_ID_INTERLEAVE_SIZE     0x02
#define ATAPI_ID_SUBCHANNEL_BUFFER   0x03
#define ATAPI_ID_VENDOR_SPECIFIC     0x04
#define ATAPI_ID_BSIZE               0x04
#define ATAPI_ID_TYPE_HID            0x04
#define ATAPI_ID_PROTOCOL_VERSION    0x05
#define ATAPI_ID_AUDIO_PAUSE_LEN     0x06
#define ATAPI_ID_SERIAL              0x07
#define ATAPI_ID_CACHE_SIZE          0x08
#define ATAPI_ID_BUFFER_SIZE         0x09
#define ATAPI_ID_MODEL               0x0a
#define ATAPI_ID_FIRMWARE            0x17
#define ATAPI_ID_MANAGEMENT_PROTOCOL 0x64

typedef struct {
        uint8_t  reserved;
        uint8_t  channel;
        uint8_t  drive;
        uint16_t type;
        uint16_t pkt_prot;
        uint16_t capabilities;
        uint32_t lba_size;
        uint32_t blk_size;
        uint8_t  write_protected; // latched until removal or medium change
        uint8_t  model[41];
        uint8_t  dma_enabled;
        uint8_t  dma_capable;
        uint8_t  dma_dir;
} atapi_device_t;

extern atapi_device_t atapi_devices[4];

/* Parse ATAPI identify data (called after the ATAPI signature is detected) */
uint8_t atapi_identify(uint8_t channel, uint8_t drive, uint8_t dev_index);

/* Soft reset the ATAPI device */
void atapi_soft_reset(uint8_t drive);

/* Clear the unit attention raised by a channel reset; the caller holds the channel lock */
void atapi_reset_recover(uint8_t drive);

/* Send a TEST UNIT READY command */
uint8_t atapi_test_unit_ready(uint8_t drive);

/* Send an INQUIRY command, filling buf with the standard inquiry data */
uint8_t atapi_inquiry(uint8_t drive, void *buf);

/* Send READ CAPACITY, returning the LBA count and block size */
uint8_t atapi_read_capacity(uint8_t drive, uint32_t *lba_size, uint32_t *blk_size);

/* Refresh capacity after a possible disc change */
int atapi_revalidate(uint8_t drive, uint32_t *lba_size, uint32_t *blk_size);

/* Send REQUEST SENSE, returning the sense key and ASC/ASCQ */
uint8_t atapi_request_sense(uint8_t drive, uint8_t *sense_key, uint8_t *asc, uint8_t *ascq);

/* Send START STOP UNIT (load/eject) */
uint8_t atapi_start_stop(uint8_t drive, uint8_t start, uint8_t loej);

/* Core ATAPI packet send: executes the caller-provided CDB */
uint8_t atapi_send_packet(uint8_t drive, const uint8_t *cdb, uint32_t byte_limit, uint8_t direction, void *buf, size_t *xfer_len);

/* Select the ATA packet protocol locally for SCSI multimedia commands. */
uint8_t atapi_mmc_packet(uint8_t drive, const uint8_t *cdb, uint32_t bytes, void *buffer, size_t *length);

/* Read sectors from an ATAPI device using READ(12) */
uint8_t atapi_read(uint8_t drive, uint32_t lba, uint8_t num_sectors, uint16_t *buf);

/* Classify a SCSI opcode as misc/read/write/read-cd */
int atapi_cmd_type(uint8_t opcode);

#endif // INCLUDE_ATAPI_H_
