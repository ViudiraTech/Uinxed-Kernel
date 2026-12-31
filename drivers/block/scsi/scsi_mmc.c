/*
 *
 *      scsi_mmc.c
 *      SCSI Multimedia Commands
 *
 *      2026/12/29 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/block/scsi/scsi_cmds.h>
#include <drivers/block/scsi/scsi_mmc.h>
#include <libs/std/errno.h>
#include <libs/util/byteorder.h>

/* All queries here use a two-byte allocation length at CDB offset 7. */
static bool scsi_mmc_query(scsi_mmc_packet_t send, uint8_t drive, uint8_t *cdb, uint8_t *data, uint16_t bytes)
{
    size_t length = bytes;
    store_be16(cdb + 7, bytes);
    return send(drive, cdb, bytes, data, &length) == 0 && length == bytes;
}

/* Ask for the last track, then the invisible track if a new track is needed. */
static bool scsi_mmc_track(scsi_mmc_packet_t send, uint8_t drive, uint16_t last, scsi_mmc_media_t *media)
{
    uint8_t track[SCSI_CDB_LEN] = {GPCMD_READ_TRACK_INFO, 1};
    uint8_t info[24]            = {0};

    for (int i = 0; i < 2; i++) {
        if (!i && !last) continue;
        store_be32(track + 2, i ? 0xff : last);
        if (!scsi_mmc_query(send, drive, track, info, sizeof(info)) || load_be16(info) < 22 || !(info[7] & 1)) continue;
        uint32_t next        = load_be32(info + 12);
        uint32_t free_blocks = load_be32(info + 16);
        if (!free_blocks || free_blocks > UINT32_MAX - next) continue;
        media->next        = next;
        media->blocks      = next + free_blocks;
        media->granularity = (info[6] & 0x10) ? load_be32(info + 20) : 1;
        media->sequential  = true;
        return true;
    }
    return false;
}

/* Decode a failed WRITE without retrying a possibly committed recording. */
static bool scsi_mmc_feature(scsi_mmc_packet_t send, uint8_t drive, uint16_t profile, uint16_t code, uint8_t *data, uint16_t bytes)
{
    uint8_t cdb[SCSI_CDB_LEN] = {GPCMD_GET_CONFIGURATION, 2};
    store_be16(cdb + 2, code);
    if (!scsi_mmc_query(send, drive, cdb, data, 8) || load_be16(data + 6) != profile || load_be32(data) < (uint32_t)bytes - 4) return false;
    if (!scsi_mmc_query(send, drive, cdb, data, bytes) || load_be16(data + 6) != profile || load_be32(data) < (uint32_t)bytes - 4) return false;
    return load_be16(data + 8) == code && (data[10] & 1) && data[11] >= bytes - 12;
}

/* A DVD+ feature is also present on readers. Its Write bit must be set. */
static bool scsi_mmc_plus_write(scsi_mmc_packet_t send, uint8_t drive, uint16_t profile)
{
    uint8_t data[16] = {0};
    return scsi_mmc_feature(send, drive, profile, profile + 0x10, data, sizeof(data)) && (data[12] & 1);
}

/* Require an active recording feature in addition to a writable track. */
static bool scsi_mmc_can_append(scsi_mmc_packet_t send, uint8_t drive, uint16_t profile)
{
    uint8_t  data[12] = {0};
    uint16_t feature;
    switch (profile) {
        case 0x09 :
        case 0x0a :
            feature = 0x2d;
            break; // CD track-at-once
        case 0x11 :
        case 0x14 :
        case 0x15 :
            feature = 0x2f;
            break; // DVD-R/RW
        case 0x16 :
            feature = 0x33;
            break; // DVD-R layer jump
        case 0x1b :
        case 0x2b :
            return scsi_mmc_plus_write(send, drive, profile);
        case 0x21 :
            feature = 0x31;
            break; // DDCD-R
        case 0x22 :
            feature = 0x32;
            break; // DDCD-RW
        case 0x41 :
            feature = 0x41;
            break; // BD-R SRM
        case 0x51 :
        case 0x58 :
            feature = 0x51;
            break; // HD DVD-R
        default :
            return false;
    }
    return scsi_mmc_feature(send, drive, profile, feature, data, sizeof(data)) || scsi_mmc_feature(send, drive, profile, 0x21, data, sizeof(data)); // Incremental Streaming Writable
}

/* Only accept current media, never the drive's list of supported profiles. */
scsi_mmc_media_t scsi_mmc_probe(scsi_mmc_packet_t send, uint8_t drive, uint32_t blocks, uint32_t block_size)
{
    uint8_t          config[SCSI_CDB_LEN] = {GPCMD_GET_CONFIGURATION, 0};
    uint8_t          mode[SCSI_CDB_LEN]   = {GPCMD_MODE_SENSE_10, 0x08, 0x3f};
    uint8_t          data[24]             = {0};
    uint8_t          header[8]            = {0};
    scsi_mmc_media_t media                = {0};

    if (!scsi_mmc_query(send, drive, config, data, 8) || load_be32(data) < 4) return media;
    uint16_t profile = load_be16(data + 6);
    if (!profile || profile == 0x08 || profile == 0x10 || profile == 0x20 || profile == 0x40 || profile == 0x50) return media;
    if (!scsi_mmc_query(send, drive, mode, header, sizeof(header)) || load_be16(header) < 6 || (header[3] & 0x80)) return media;

    /*
     * Complete is normal on formatted random-access media. A closed
     * recording must never be reopened via a conflicting feature report.
     */
    uint8_t disc[SCSI_CDB_LEN] = {GPCMD_READ_DISC_INFO};
    uint8_t info[12]           = {0};
    if (!scsi_mmc_query(send, drive, disc, info, sizeof(info)) || load_be16(info) < 10) return media;
    uint8_t status     = info[2] & 3;
    bool    rewritable = profile == 0x12 || profile == 0x13 || profile == 0x1a || profile == 0x2a || profile == 0x43 || profile == 0x52 || profile == 0x53 || profile == 0x5a;
    if (status == 3 || (status == 2 && !rewritable)) return media;
    uint16_t last = ((uint16_t)info[11] << 8) | info[6];

    /* Random Writable (0020h) describes the address range and write unit. */
    if (blocks && block_size && block_size <= 4096 && !(block_size & 1) && scsi_mmc_feature(send, drive, profile, 0x20, data, sizeof(data))) {
        if (load_be32(data + 12) < blocks - 1 || load_be32(data + 16) != block_size) return media;
        media.blocks      = blocks;
        media.granularity = load_be16(data + 20);
    } else if (blocks && block_size == 2048 && (profile == 0x1a || profile == 0x2a) && scsi_mmc_plus_write(send, drive, profile)) {
        media.blocks      = blocks;
        media.granularity = 1;
    } else if (blocks && block_size == 2048 && profile == 0x13 && scsi_mmc_feature(send, drive, profile, 0x2c, data, 12)) {
        /* DVD-RW restricted overwrite uses 32 KiB ECC blocks. */
        media.blocks      = blocks;
        media.granularity = 16;
    } else {
        /* A blank disc may have no readable capacity yet. */
        if ((blocks && block_size != 2048) || !scsi_mmc_can_append(send, drive, profile) || !scsi_mmc_track(send, drive, last, &media)) return (scsi_mmc_media_t) {0};
        block_size = 2048;
    }
    if (!media.granularity || media.granularity > SCSI_MMC_WRITE_BYTES / block_size) return (scsi_mmc_media_t) {0};
    return media;
}

/* Decode a failed WRITE without retrying a possibly committed recording. */
static int scsi_mmc_write_error(scsi_mmc_packet_t send, uint8_t drive)
{
    uint8_t cdb[SCSI_CDB_LEN]             = {GPCMD_REQUEST_SENSE, 0, 0, 0, SCSI_SENSE_BUFFER_SIZE};
    uint8_t sense[SCSI_SENSE_BUFFER_SIZE] = {0};
    size_t  length                        = sizeof(sense);
    if (send(drive, cdb, sizeof(sense), sense, &length) || length < 14) return -EIO;
    uint8_t format = sense[0] & 0x7f;
    if (format < 0x70 || format > 0x73) return -EIO;
    uint8_t key = (format < 0x72 ? sense[2] : sense[1]) & 0xf;
    uint8_t asc = format < 0x72 ? sense[12] : sense[2];
    if (key == 7 || asc == 0x27 || (key == 5 && asc == 0x20)) return -EROFS;
    if (asc == 0x3a) return -ENOMEDIUM;
    if (key == 0x0d) return -ENOSPC;
    return -EIO;
}

/* Recheck the medium before writing through a potentially stale open handle. */
int scsi_mmc_write_sectors(scsi_mmc_packet_t send, uint8_t drive, uint32_t blocks, uint32_t block_size, uint64_t lba, uint32_t count, const void *buffer, uint8_t *write_protected)
{
    const uint8_t *cursor            = buffer;
    uint8_t        cdb[SCSI_CDB_LEN] = {GPCMD_WRITE_10};

    if (!count) return EOK;
    if (!blocks) return -ENOMEDIUM;
    if (!buffer || lba >= blocks || count > blocks - lba) return -EINVAL;
    if (__atomic_load_n(write_protected, __ATOMIC_ACQUIRE)) return -EROFS;
    scsi_mmc_media_t media = scsi_mmc_probe(send, drive, blocks, block_size);
    if (!media.blocks) return -EROFS;
    if (media.sequential && lba != media.next) return -ESPIPE;
    if (lba >= media.blocks || count > media.blocks - lba) return -ENOSPC;
    if ((lba - media.next) % media.granularity || count % media.granularity) return -EINVAL;

    /* Bound both the AHCI staging buffer and the PACKET byte count. */
    uint32_t limit = SCSI_MMC_WRITE_BYTES / block_size;
    limit -= limit % media.granularity;
    while (count) {
        uint16_t chunk  = count > limit ? limit : count;
        uint32_t bytes  = chunk * block_size;
        size_t   length = bytes;
        store_be32(cdb + 2, lba);
        store_be16(cdb + 7, chunk);
        if (send(drive, cdb, bytes, (void *)cursor, &length)) {
            int error = scsi_mmc_write_error(send, drive);
            if (error == -EROFS) __atomic_store_n(write_protected, 1, __ATOMIC_RELEASE);
            return error;
        }
        if (length != bytes) return -EIO;
        cursor += bytes;
        lba += chunk;
        count -= chunk;
    }
    return EOK;
}

/* Flush the cache before writing through a potentially stale open handle. */
int scsi_mmc_flush(scsi_mmc_packet_t send, uint8_t drive)
{
    uint8_t cdb[SCSI_CDB_LEN] = {GPCMD_FLUSH_CACHE};
    return send(drive, cdb, 0, NULL, NULL) ? -EIO : EOK;
}
