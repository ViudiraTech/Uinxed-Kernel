/*
 *
 *      ntfs_jnl.c
 *      New Technology File System - write-ahead transaction log in $LogFile
 *
 *      2026/12/20 MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/core/fs_txn.h>
#include <fs/ntfs/ntfs.h>
#include <fs/ntfs/ntfs_jnl.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/byteorder.h>
#include <libs/util/crc32c.h>
#include <mem/heap.h>

#if CONFIG_NTFS_FS

const uint8_t ntfs_jnl_magic[NTFS_JNL_MAGIC_LEN] = {'U', 'X', 'N', 'T', 'F', 'S', 'J', '1'};

/* Advance a ring cursor, wrapping from the last log block back to block 1. */
static uint32_t ntfs_jnl_next(const ntfs_journal_t *journal, uint32_t block)
{
    block++;
    return block >= journal->total_blocks ? 1 : block;
}

/* Translate one logical journal block to its physical byte offset on the volume. */
static int ntfs_jnl_block_offset(ntfs_journal_t *journal, uint32_t block, uint64_t *offset)
{
    ntfs_mount_t *mnt = journal->mnt;
    uint64_t      file_off;
    uint64_t      cluster;
    uint32_t      within;

    if (!offset || block >= journal->total_blocks) return -EINVAL;
    file_off = (uint64_t)block * journal->block_size;
    cluster  = file_off >> mnt->cluster_bits;
    within   = (uint32_t)(file_off & mnt->cluster_mask);
    for (int i = 0; i < journal->run_count; i++) {
        if (cluster < (uint64_t)journal->vcn[i] || cluster >= (uint64_t)(journal->vcn[i] + journal->run[i])) continue;
        if (journal->lcn[i] < 0) return -EIO;
        int64_t lcn = journal->lcn[i] + (int64_t)(cluster - (uint64_t)journal->vcn[i]);
        if (lcn < 0 || lcn >= mnt->nr_clusters) return -EIO;
        uint64_t physical = ((uint64_t)lcn << mnt->cluster_bits) + within;
        if (physical + journal->block_size > mnt->dev.sector_count * mnt->dev.sector_size) return -EIO;
        *offset = physical;
        return EOK;
    }
    return -EIO;
}

static int ntfs_jnl_read_block(ntfs_journal_t *journal, uint32_t block, void *data)
{
    uint64_t offset;
    int      status = ntfs_jnl_block_offset(journal, block, &offset);
    if (status != EOK) return status;
    return blockdev_read_bytes(&journal->mnt->dev, offset, data, journal->block_size);
}

static int ntfs_jnl_write_block(ntfs_journal_t *journal, uint32_t block, const void *data)
{
    uint64_t offset;
    int      status = ntfs_jnl_block_offset(journal, block, &offset);
    if (status != EOK) return status;
    return blockdev_write_bytes(&journal->mnt->dev, offset, data, journal->block_size);
}

/* Store the crc of a block whose crc field has just been zeroed. */
static void ntfs_jnl_seal(uint8_t *block, uint32_t size, uint32_t crc_offset)
{
    store_le32(block + crc_offset, 0);
    store_le32(block + crc_offset, crc32c_update(~0U, block, size));
}

static int ntfs_jnl_check_seal(const uint8_t *block, uint32_t size, uint32_t crc_offset)
{
    uint32_t stored = load_le32(block + crc_offset);
    uint8_t *copy   = malloc(size);
    int      ok;
    if (!copy) return 0;
    memcpy(copy, block, size);
    store_le32(copy + crc_offset, 0);
    ok = crc32c_update(~0U, copy, size) == stored;
    free(copy);
    return ok;
}

/* Write the log header and flush it, updating the in-memory ring state. */
static int ntfs_jnl_write_header(ntfs_journal_t *journal, uint32_t sequence, uint32_t start, uint32_t head)
{
    uint8_t *header = journal->header;
    int      status;

    if (start >= journal->total_blocks || head == 0 || head >= journal->total_blocks) return -EINVAL;
    store_le32(header + NTFS_JNL_HDR_BLOCK_SIZE, journal->block_size);
    store_le32(header + NTFS_JNL_HDR_TOTAL_BLOCKS, journal->total_blocks);
    store_le32(header + NTFS_JNL_HDR_SEQUENCE, sequence);
    store_le32(header + NTFS_JNL_HDR_START, start);
    store_le32(header + NTFS_JNL_HDR_HEAD, head);
    ntfs_jnl_seal(header, journal->block_size, NTFS_JNL_HDR_CRC);
    status = ntfs_jnl_write_block(journal, 0, header);
    if (status == EOK) status = blockdev_flush(&journal->mnt->dev);
    if (status == EOK) {
        journal->sequence = sequence;
        journal->start    = start;
        journal->head     = head;
    }
    return status;
}

/* Check that a block read from block 0 is a header this driver wrote. */
static int ntfs_jnl_header_valid(ntfs_journal_t *journal, const uint8_t *header)
{
    if (memcmp(header, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN) != 0) return 0;
    if (load_le32(header + NTFS_JNL_HDR_VERSION) != NTFS_JNL_VERSION) return 0;
    if (load_le32(header + NTFS_JNL_HDR_BLOCK_SIZE) != journal->block_size) return 0;
    if (load_le32(header + NTFS_JNL_HDR_TOTAL_BLOCKS) != journal->total_blocks) return 0;
    if (!ntfs_jnl_check_seal(header, journal->block_size, NTFS_JNL_HDR_CRC)) return 0;
    uint32_t start = load_le32(header + NTFS_JNL_HDR_START);
    uint32_t head  = load_le32(header + NTFS_JNL_HDR_HEAD);
    if (start >= journal->total_blocks) return 0;
    if (head == 0 || head >= journal->total_blocks) return 0;
    return 1;
}

/* Drop all staged records of the current transaction. */
static void ntfs_jnl_free_records(ntfs_journal_t *journal)
{
    ntfs_jnl_record_t *record = journal->records;
    while (record) {
        ntfs_jnl_record_t *next = record->next;
        free(record->data);
        free(record);
        record = next;
    }
    journal->records      = NULL;
    journal->tail         = NULL;
    journal->record_count = 0;
}

/* Check a TX descriptor; on success return the number of staged records. */
static int ntfs_jnl_parse_descriptor(const ntfs_journal_t *journal, const uint8_t *block, uint32_t sequence, uint32_t *count)
{
    if (memcmp(block, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN) != 0) return 0;
    if (load_le32(block + NTFS_JNL_BLK_KIND) != NTFS_JNL_KIND_TX) return 0;
    if (load_le32(block + NTFS_JNL_BLK_SEQUENCE) != sequence) return 0;
    if (!ntfs_jnl_check_seal(block, journal->block_size, NTFS_JNL_TX_CRC)) return 0;
    uint32_t value = load_le32(block + NTFS_JNL_TX_COUNT);
    if (value > (journal->ring_blocks - 2) / 2) return 0;
    *count = value;
    return 1;
}

/* Extract the target home block from a CHUNK header. */
static int ntfs_jnl_parse_chunk(ntfs_journal_t *journal, const uint8_t *block, uint32_t sequence, uint32_t index, uint64_t *home_block, uint32_t *payload_crc)
{
    if (memcmp(block, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN) != 0) return 0;
    if (load_le32(block + NTFS_JNL_BLK_KIND) != NTFS_JNL_KIND_CHUNK) return 0;
    if (load_le32(block + NTFS_JNL_BLK_SEQUENCE) != sequence) return 0;
    if (load_le32(block + NTFS_JNL_CHUNK_INDEX) != index) return 0;
    if (!ntfs_jnl_check_seal(block, journal->block_size, NTFS_JNL_CHUNK_CRC)) return 0;
    uint64_t home = load_le64(block + NTFS_JNL_CHUNK_HOME);
    if (home >= journal->mnt->dev.sector_count) return 0;
    *home_block  = home;
    *payload_crc = load_le32(block + NTFS_JNL_CHUNK_PAYLOAD);
    return 1;
}

/* Check that a commit block seals a transaction with the given checksum. */
static int ntfs_jnl_parse_commit(ntfs_journal_t *journal, const uint8_t *block, uint32_t sequence, uint32_t count, uint32_t tx_crc)
{
    if (memcmp(block, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN) != 0) return 0;
    if (load_le32(block + NTFS_JNL_BLK_KIND) != NTFS_JNL_KIND_COMMIT) return 0;
    if (load_le32(block + NTFS_JNL_BLK_SEQUENCE) != sequence) return 0;
    if (load_le32(block + NTFS_JNL_COMMIT_COUNT) != count) return 0;
    if (load_le32(block + NTFS_JNL_COMMIT_TXCRC) != tx_crc) return 0;
    return ntfs_jnl_check_seal(block, journal->block_size, NTFS_JNL_COMMIT_CRC);
}

/* Replay committed transactions from the ring and reset the cursor past them. */
static int ntfs_jnl_recover(void *context)
{
    ntfs_journal_t *journal = context;
    ntfs_mount_t   *mnt;
    uint8_t        *buffer  = NULL;
    uint64_t       *homes   = NULL;
    uint8_t        *payload = NULL;
    uint32_t        cursor, sequence;
    uint32_t        committed = 0;
    int             status    = EOK;

    if (!journal) return -EINVAL;
    mnt                     = journal->mnt;
    journal->in_commit      = 0;
    journal->header_started = 0;
    if (journal->start == 0) return EOK;

    buffer = malloc(journal->block_size);
    if (!buffer) return -ENOMEM;
    cursor   = journal->start;
    sequence = journal->sequence;

    for (uint32_t guard = 0; guard < journal->ring_blocks; guard++) {
        uint32_t count = 0, position, tx_crc;
        int      valid = 1;

        status = ntfs_jnl_read_block(journal, cursor, buffer);
        if (status != EOK) goto out;
        if (!ntfs_jnl_parse_descriptor(journal, buffer, sequence, &count)) break;
        tx_crc = crc32c_update(~0U, buffer, journal->block_size);

        if (count) {
            homes   = malloc((size_t)count * sizeof(*homes));
            payload = malloc((size_t)count * journal->block_size);
            if (!homes || !payload) {
                status = -ENOMEM;
                goto out;
            }
        }

        position = ntfs_jnl_next(journal, cursor);
        for (uint32_t index = 0; index < count && valid; index++) {
            uint64_t home;
            uint32_t payload_crc;
            uint8_t *chunk = payload + ((size_t)index * journal->block_size);

            status = ntfs_jnl_read_block(journal, position, buffer);
            if (status != EOK) goto out;
            if (!ntfs_jnl_parse_chunk(journal, buffer, sequence, index, &home, &payload_crc)) {
                valid = 0;
                break;
            }
            tx_crc   = crc32c_update(tx_crc, buffer, journal->block_size);
            position = ntfs_jnl_next(journal, position);
            status   = ntfs_jnl_read_block(journal, position, chunk);
            if (status != EOK) goto out;
            if (crc32c_update(~0U, chunk, journal->block_size) != payload_crc) {
                valid = 0;
                break;
            }
            tx_crc       = crc32c_update(tx_crc, chunk, journal->block_size);
            homes[index] = home;
            position     = ntfs_jnl_next(journal, position);
        }
        if (!valid) {
            free(homes);
            free(payload);
            homes   = NULL;
            payload = NULL;
            break;
        }

        status = ntfs_jnl_read_block(journal, position, buffer);
        if (status != EOK) goto out;
        if (!ntfs_jnl_parse_commit(journal, buffer, sequence, count, tx_crc)) {
            free(homes);
            free(payload);
            homes   = NULL;
            payload = NULL;
            break;
        }

        /* The commit record is durable: replay every home block. */
        for (uint32_t index = 0; index < count; index++) {
            status = blockdev_write_bytes(&mnt->dev, homes[index] * (uint64_t)journal->block_size, payload + ((size_t)index * journal->block_size), journal->block_size);
            if (status != EOK) goto out;
        }
        free(homes);
        free(payload);
        homes   = NULL;
        payload = NULL;
        cursor  = ntfs_jnl_next(journal, position);
        sequence++;
        if (!sequence) sequence = 1;
        committed++;
    }

    if (committed) status = blockdev_flush(&mnt->dev);
    if (status == EOK) status = ntfs_jnl_write_header(journal, sequence, 0, cursor);
    if (status == EOK && committed) plogk("ntfs: Drive %u: journal recovery replayed %u committed transaction(s).\n", mnt->dev.drive, committed);
out:
    free(homes);
    free(payload);
    free(buffer);
    return status;
}

/* Begin a journal transaction: reserve ring space from the current head. */
static int ntfs_jnl_begin(void *context, uint32_t transaction_id, uint32_t buffers)
{
    ntfs_journal_t *journal = context;
    (void)transaction_id;

    if (!journal) return -EINVAL;
    if (journal->in_commit) return -EINVAL;
    ntfs_jnl_free_records(journal);

    if (buffers > (journal->ring_blocks - 2) / 2) return -ENOSPC;
    journal->tx_cursor      = journal->head;
    journal->tx_sequence    = journal->sequence;
    journal->next_cursor    = journal->head;
    journal->in_commit      = 1;
    journal->header_started = 0;
    return EOK;
}

/* Stage one metadata home block into the current transaction. */
static int ntfs_jnl_log_block(void *context, uint32_t transaction_id, uint64_t home_block, const void *data, uint32_t flags)
{
    ntfs_journal_t    *journal = context;
    ntfs_jnl_record_t *record;
    (void)transaction_id;
    (void)flags;

    if (!journal || !journal->in_commit || !data) return -EINVAL;
    if (home_block >= journal->mnt->dev.sector_count) return -EIO;
    if (journal->record_count >= (journal->ring_blocks - 2) / 2) return -ENOSPC;
    record = calloc(1, sizeof(*record));

    if (!record) return -ENOMEM;
    record->data = malloc(journal->block_size);

    if (!record->data) {
        free(record);
        return -ENOMEM;
    }
    memcpy(record->data, data, journal->block_size);
    record->home_block = home_block;

    if (journal->tail) {
        journal->tail->next = record;
    } else {
        journal->records = record;
    }
    journal->tail = record;
    journal->record_count++;
    return EOK;
}

/* Write the descriptor, chunks and commit record for the transaction. */
static int ntfs_jnl_commit(void *context, uint32_t transaction_id)
{
    ntfs_journal_t    *journal = context;
    ntfs_jnl_record_t *record;
    uint8_t           *block;
    uint8_t           *header;
    uint32_t           cursor, count, tx_crc;
    uint32_t           sequence;
    int                status;
    (void)transaction_id;

    if (!journal || !journal->in_commit) return -EINVAL;
    count    = journal->record_count;
    sequence = journal->tx_sequence;
    if (count > (journal->ring_blocks - 2) / 2) return -ENOSPC;

    block = malloc(journal->block_size);
    if (!block) return -ENOMEM;

    /* Publish where the pending transaction starts before writing it. */
    journal->header_started = 1;
    status                  = ntfs_jnl_write_header(journal, sequence, journal->tx_cursor, journal->tx_cursor);
    if (status != EOK) goto out;
    cursor = journal->tx_cursor;

    memset(block, 0, journal->block_size);
    memcpy(block, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN);
    store_le32(block + NTFS_JNL_BLK_KIND, NTFS_JNL_KIND_TX);
    store_le32(block + NTFS_JNL_BLK_SEQUENCE, sequence);
    store_le32(block + NTFS_JNL_TX_COUNT, count);
    ntfs_jnl_seal(block, journal->block_size, NTFS_JNL_TX_CRC);
    tx_crc = crc32c_update(~0U, block, journal->block_size);
    status = ntfs_jnl_write_block(journal, cursor, block);
    cursor = ntfs_jnl_next(journal, cursor);

    uint32_t index = 0;
    for (record = journal->records; record && status == EOK; record = record->next, index++) {
        uint32_t payload_crc = crc32c_update(~0U, record->data, journal->block_size);
        memset(block, 0, journal->block_size);
        memcpy(block, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN);
        store_le32(block + NTFS_JNL_BLK_KIND, NTFS_JNL_KIND_CHUNK);
        store_le32(block + NTFS_JNL_BLK_SEQUENCE, sequence);
        store_le32(block + NTFS_JNL_CHUNK_INDEX, index);
        store_le32(block + NTFS_JNL_CHUNK_PAYLOAD, payload_crc);
        store_le64(block + NTFS_JNL_CHUNK_HOME, record->home_block);
        ntfs_jnl_seal(block, journal->block_size, NTFS_JNL_CHUNK_CRC);
        tx_crc = crc32c_update(tx_crc, block, journal->block_size);
        status = ntfs_jnl_write_block(journal, cursor, block);
        cursor = ntfs_jnl_next(journal, cursor);
        if (status == EOK) {
            tx_crc = crc32c_update(tx_crc, record->data, journal->block_size);
            status = ntfs_jnl_write_block(journal, cursor, record->data);
            cursor = ntfs_jnl_next(journal, cursor);
        }
    }
    if (status == EOK && index != count) status = -EIO;

    /* Descriptor and payload must be stable before the commit record. */
    if (status == EOK) status = blockdev_flush(&journal->mnt->dev);
    if (status == EOK) {
        header = block;
        memset(header, 0, journal->block_size);
        memcpy(header, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN);
        store_le32(header + NTFS_JNL_BLK_KIND, NTFS_JNL_KIND_COMMIT);
        store_le32(header + NTFS_JNL_BLK_SEQUENCE, sequence);
        store_le32(header + NTFS_JNL_COMMIT_COUNT, count);
        store_le32(header + NTFS_JNL_COMMIT_TXCRC, tx_crc);
        ntfs_jnl_seal(header, journal->block_size, NTFS_JNL_COMMIT_CRC);
        status = ntfs_jnl_write_block(journal, cursor, header);
        cursor = ntfs_jnl_next(journal, cursor);
        if (status == EOK) status = blockdev_flush(&journal->mnt->dev);
    }
    if (status == EOK) journal->next_cursor = cursor;
out:
    free(block);
    return status;
}

/* Advance the ring past the committed transaction once home blocks are durable. */
static int ntfs_jnl_checkpoint(void *context, uint32_t transaction_id)
{
    ntfs_journal_t *journal = context;
    uint32_t        next_sequence;
    int             status;
    (void)transaction_id;

    if (!journal || !journal->in_commit) return -EINVAL;
    next_sequence = journal->tx_sequence + 1;

    if (!next_sequence) next_sequence = 1;
    status = ntfs_jnl_write_header(journal, next_sequence, 0, journal->next_cursor);

    if (status == EOK) {
        journal->in_commit      = 0;
        journal->header_started = 0;
        ntfs_jnl_free_records(journal);
    }
    return status;
}

/* Drop a transaction that never produced a durable commit record. */
static void ntfs_jnl_abort(void *context, uint32_t transaction_id, int error)
{
    ntfs_journal_t *journal = context;
    (void)transaction_id;
    (void)error;

    if (!journal) return;
    if (journal->in_commit && journal->header_started) {
        /* start was already visible on disk: clear it and reuse the cursor. */
        (void)ntfs_jnl_write_header(journal, journal->sequence, 0, journal->tx_cursor);
    }
    journal->in_commit      = 0;
    journal->header_started = 0;
    ntfs_jnl_free_records(journal);
}

static const fs_txn_backend_ops_t ntfs_jnl_ops = {
    .recover    = ntfs_jnl_recover,
    .begin      = ntfs_jnl_begin,
    .log_block  = ntfs_jnl_log_block,
    .commit     = ntfs_jnl_commit,
    .checkpoint = ntfs_jnl_checkpoint,
    .abort      = ntfs_jnl_abort,
};

/* Open $LogFile (MFT record 2) and validate or initialize the log header. */
int ntfs_jnl_open(ntfs_mount_t *mnt, ntfs_journal_t **out)
{
    ntfs_journal_t *journal      = NULL;
    uint8_t        *record       = NULL;
    uint16_t        volume_flags = 0;
    uint32_t        offset;
    uint64_t        physical = 0;
    int             parsed   = 0;
    int             status   = -EOPNOTSUPP;

    if (!mnt || !out) return -EINVAL;
    *out = NULL;

    if (mnt->dev.sector_size < 512 || mnt->dev.sector_size > 4096 || (mnt->dev.sector_size & (mnt->dev.sector_size - 1))) return -EOPNOTSUPP;
    if (ntfs_mft_bootstrap_runlist(mnt) < 0) return -EIO;
    record = malloc(mnt->mft_size);

    if (!record) return -ENOMEM;
    if (ntfs_mft_read(mnt, 2, record) < 0 || load_le32(record) != MFT_MAGIC) goto out;
    if (!(load_le16(record + 0x16) & 1)) goto out;

    journal = calloc(1, sizeof(*journal));
    if (!journal) {
        status = -ENOMEM;
        goto out;
    }

    journal->mnt        = mnt;
    journal->block_size = mnt->dev.sector_size;
    offset              = load_le16(record + 0x14);
    while (offset + 24 <= mnt->mft_size) {
        attr_rec_t *attribute = (attr_rec_t *)(record + offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        if (type == AT_END) break;
        if (length < 24 || length > mnt->mft_size - offset) goto out;
        if (type == AT_DATA && !attribute->name_length) {
            uint16_t mapping_offset;
            uint16_t flags;
            if (!attribute->non_resident || length < 64) goto out;
            flags = load_le16((uint8_t *)&attribute->flags);
            if (flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED | ATTR_IS_SPARSE)) goto out;
            if (load_le64((uint8_t *)&attribute->d.nres.lowest_vcn) != 0) goto out;
            mapping_offset = load_le16((uint8_t *)&attribute->d.nres.mapping_pairs_off);
            if (mapping_offset < 64 || mapping_offset >= length) goto out;
            journal->run_count = ntfs_runlist_parse((uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), journal->vcn, journal->lcn, journal->run, 256);
            if (journal->run_count <= 0) goto out;
            journal->data_size = load_le64((uint8_t *)&attribute->d.nres.data_size);
            parsed             = 1;
            break;
        }
        offset += length;
    }

    if (!parsed) goto out;
    if (journal->data_size < journal->block_size || journal->data_size / journal->block_size < 16) goto out;
    journal->total_blocks = (uint32_t)(journal->data_size / journal->block_size);
    journal->ring_blocks  = journal->total_blocks - 1;
    journal->header       = malloc(journal->block_size);

    if (!journal->header) {
        status = -ENOMEM;
        goto out;
    }
    if (ntfs_jnl_block_offset(journal, 0, &physical) != EOK) goto out;

    status = ntfs_jnl_read_block(journal, 0, journal->header);
    if (status != EOK) goto out;
    if (ntfs_jnl_header_valid(journal, journal->header)) {
        journal->sequence = load_le32(journal->header + NTFS_JNL_HDR_SEQUENCE);
        journal->start    = load_le32(journal->header + NTFS_JNL_HDR_START);
        journal->head     = load_le32(journal->header + NTFS_JNL_HDR_HEAD);
        goto success;
    }

    /* Unformatted log: initialize only on a clean volume. */
    status = -EOPNOTSUPP;
    if (ntfs_get_volume_flags(mnt, &volume_flags) != EOK || volume_flags != 0) goto out;
    if (mnt->dev.read_only) goto out;
    memset(journal->header, 0, journal->block_size);
    memcpy(journal->header, ntfs_jnl_magic, NTFS_JNL_MAGIC_LEN);
    store_le32(journal->header + NTFS_JNL_HDR_VERSION, NTFS_JNL_VERSION);
    journal->sequence = 1;
    journal->start    = 0;
    journal->head     = 1;
    status            = ntfs_jnl_write_header(journal, 1, 0, 1);
    if (status != EOK) {
        status = -EIO;
        goto out;
    }
success:
    free(record);
    *out = journal;
    return EOK;
out:
    free(record);
    if (journal) {
        free(journal->header);
        free(journal);
    }
    return status;
}

/* Release a journal instance (all staged records and the header buffer). */
void ntfs_jnl_close(ntfs_journal_t *journal)
{
    if (!journal) return;
    ntfs_jnl_free_records(journal);
    free(journal->header);
    free(journal);
}

/* Return the journal's fs_txn backend operations. */
const fs_txn_backend_ops_t *ntfs_jnl_backend_ops(void)
{
    return &ntfs_jnl_ops;
}

#endif
