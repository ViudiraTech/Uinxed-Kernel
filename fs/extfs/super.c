/*
 *
 *      super.c
 *      ext2/ext3/ext4 filesystem - superblock handling
 *
 *      2026/7/29 By JiTianYu391
 *      Copyright (C) 2026 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/extfs/extfs.h>
#include <fs/extfs/extfs_jnl.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/byteorder.h>
#include <libs/util/crc32c.h>
#include <mem/heap.h>

#if CONFIG_EXTFS

/*
 * Superblock handling
 * Reads and validates the on-disk superblock, detects the ext2/3/4
 * feature set, and provides the block-addressed disk I/O primitives
 * (optionally routed through the current journal transaction).
 */

/* Detect the ext2/3/4 revision from the superblock feature set. */
int extfs_detect_version(const ext2_super_block_t *es)
{
    const uint32_t ext4_compat   = EXT4_FEATURE_COMPAT_SPARSE_SUPER2;
    const uint32_t ext4_incompat = EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG | EXT4_FEATURE_INCOMPAT_CSUM_SEED | EXT4_FEATURE_INCOMPAT_LARGEDIR;
    const uint32_t ext4_ro
        = EXT4_FEATURE_RO_COMPAT_HUGE_FILE | EXT4_FEATURE_RO_COMPAT_GDT_CSUM | EXT4_FEATURE_RO_COMPAT_DIR_NLINK | EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE | EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;

    if (!es) return 0;
    if ((es->s_feature_compat & ext4_compat) || (es->s_feature_incompat & ext4_incompat) || (es->s_feature_ro_compat & ext4_ro)) return 4;
    if ((es->s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) || (es->s_feature_incompat & (EXT3_FEATURE_INCOMPAT_RECOVER | EXT3_FEATURE_INCOMPAT_JOURNAL_DEV))) return 3;
    return 2;
}

/* Convert a block number to a byte offset. */
static uint64_t extfs_block_offset(extfs_sb_info_t *sb, uint32_t block)
{
    return (uint64_t)block * sb->block_size;
}

/* Raw byte read, routed through the active transaction when one exists. */
static int extfs_disk_read(extfs_sb_info_t *sb, uint64_t offset, void *buf, size_t size)
{
    /*
     * The active-transaction pointer is read and the transaction's buffers are
     * walked under the log lock, so a concurrent commit cannot free the
     * transaction out from under the reader (fs_txn_read_bytes_active returns 0
     * when no transaction is active and the caller falls through to the device).
     */
    int served = sb->transaction_log_initialized ? fs_txn_read_bytes_active(&sb->transaction_log, &sb->active_transaction, offset, buf, size) : 0;
    if (served > 0) return EOK;
    if (served < 0) return served;

    int status = blockdev_read_bytes(&sb->device, offset, buf, size);
    if (status != EOK) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("extfs: Drive %u: block read failed at byte %llu (size %zu): %d\n", sb->device.drive, offset, size, status);
        fs_txn_log_abort(&sb->transaction_log, status);
    }
    return status;
}

/* Read a 32-bit field from the superblock at a byte offset. */
static uint32_t extfs_super_u32(const ext2_super_block_t *super, size_t offset)
{
    uint32_t value;
    memcpy(&value, (const uint8_t *)super + offset, sizeof(value));
    return value;
}

/* Write a 32-bit field into the superblock at a byte offset. */
static void extfs_super_put_u32(ext2_super_block_t *super, size_t offset, uint32_t value)
{
    memcpy((uint8_t *)super + offset, &value, sizeof(value));
}

/* Update a CRC-16-CCITT checksum over the given data. */
static uint16_t extfs_crc16(uint16_t crc, const void *data, size_t size)
{
    const uint8_t *bytes = data;
    while (size--) {
        crc ^= *bytes++;
        for (uint32_t bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (uint16_t)(0xA001U & (uint16_t) - (int16_t)(crc & 1));
    }
    return crc;
}

/* Compute a group descriptor checksum for the enabled feature set. */
static uint16_t extfs_group_desc_checksum(extfs_sb_info_t *sb, uint32_t group, const ext2_group_desc_t *desc)
{
    const uint8_t *bytes           = (const uint8_t *)desc;
    size_t         checksum_offset = offsetof(ext2_group_desc_t, bg_checksum);
    size_t         checksum_end    = checksum_offset + sizeof(desc->bg_checksum);
    uint16_t       result          = 0;

    if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        static const uint8_t zero[2]  = {0};
        uint32_t             checksum = crc32c_update(sb->checksum_seed, &group, sizeof(group));
        checksum                      = crc32c_update(checksum, bytes, checksum_offset);
        checksum                      = crc32c_update(checksum, &zero, sizeof(zero));
        if (checksum_end < sb->desc_size) checksum = crc32c_update(checksum, bytes + checksum_end, sb->desc_size - checksum_end);
        result = (uint16_t)checksum;
    } else if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_GDT_CSUM) {
        result = extfs_crc16((uint16_t)~0U, sb->es->s_uuid, sizeof(sb->es->s_uuid));
        result = extfs_crc16(result, &group, sizeof(group));
        result = extfs_crc16(result, bytes, checksum_offset);
        if (checksum_end < sb->desc_size) result = extfs_crc16(result, bytes + checksum_end, sb->desc_size - checksum_end);
    }
    return result;
}

/* Whether the inode's extra field reserves room for the upper checksum. */
static int extfs_inode_has_checksum_hi(extfs_sb_info_t *sb, const uint8_t *inode)
{
    uint16_t extra = 0;
    if (sb->inode_size <= 131) return 0;
    memcpy(&extra, inode + 128, sizeof(extra));
    return extra >= 4;
}

/* Compute the metadata_csum checksum over an inode, zeroing its fields. */
static uint32_t extfs_inode_checksum(extfs_sb_info_t *sb, uint32_t ino, uint8_t *inode)
{
    uint16_t checksum_lo, checksum_hi = 0;
    uint32_t generation;
    memcpy(&checksum_lo, inode + 124, sizeof(checksum_lo));
    memset(inode + 124, 0, sizeof(checksum_lo));
    int has_hi = extfs_inode_has_checksum_hi(sb, inode);
    if (has_hi) {
        memcpy(&checksum_hi, inode + 130, sizeof(checksum_hi));
        memset(inode + 130, 0, sizeof(checksum_hi));
    }
    memcpy(&generation, inode + 100, sizeof(generation));
    uint32_t checksum = crc32c_update(sb->checksum_seed, &ino, sizeof(ino));
    checksum          = crc32c_update(checksum, &generation, sizeof(generation));
    checksum          = crc32c_update(checksum, inode, sb->inode_size);
    memcpy(inode + 124, &checksum_lo, sizeof(checksum_lo));
    if (has_hi) memcpy(inode + 130, &checksum_hi, sizeof(checksum_hi));
    return checksum;
}

/* Refresh a block or inode bitmap checksum in the group descriptor. */
int extfs_update_bitmap_checksum(extfs_sb_info_t *sb, uint32_t group, int inode_bitmap, const void *bitmap)
{
    if (!sb || !bitmap || group >= sb->groups_count) return -EINVAL;
    if (!(sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) return EOK;
    ext2_group_desc_t *desc     = &sb->group_desc[group];
    size_t             bytes    = inode_bitmap ? (sb->inodes_per_group + 7) / 8 : (sb->blocks_per_group + 7) / 8;
    uint32_t           checksum = crc32c_update(sb->checksum_seed, bitmap, bytes);
    if (inode_bitmap) {
        desc->bg_inode_bitmap_csum_lo = (uint16_t)checksum;
        if (sb->desc_size >= 64) desc->bg_inode_bitmap_csum_hi = (uint16_t)(checksum >> 16);
    } else {
        desc->bg_block_bitmap_csum_lo = (uint16_t)checksum;
        if (sb->desc_size >= 64) desc->bg_block_bitmap_csum_hi = (uint16_t)(checksum >> 16);
    }
    return EOK;
}

/* Raw byte write, staged through the active transaction when one exists. */
static int extfs_disk_write(extfs_sb_info_t *sb, uint64_t offset, const void *buf, size_t size)
{
    int served = sb->block_size ? fs_txn_stage_bytes_active(&sb->transaction_log, &sb->active_transaction, offset, buf, size, FS_TXN_METADATA) : 0;
    if (served > 0) return EOK;
    if (served < 0) return served;

    int status = blockdev_write_bytes(&sb->device, offset, buf, size);
    if (status != EOK) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("extfs: Drive %u: block write failed at byte %llu (size %zu): %d\n", sb->device.drive, offset, size, status);
        fs_txn_log_abort(&sb->transaction_log, status);
    }
    return status;
}

/* Read one metadata block, honoring the active transaction. */
int extfs_read_block(extfs_sb_info_t *sb, uint32_t phys_block, void *buf)
{
    if (!sb || !sb->es || !buf || phys_block >= sb->blocks_count) {
        if (sb && sb->es) plogk("extfs: Drive %u: read of block %u out of range (count %llu)\n", sb->device.drive, phys_block, sb->blocks_count);
        return -EINVAL;
    }
    int served = fs_txn_read_active(&sb->transaction_log, &sb->active_transaction, phys_block, buf);
    if (served > 0) return EOK;
    if (served < 0) return served;
    return extfs_disk_read(sb, extfs_block_offset(sb, phys_block), buf, sb->block_size);
}

/* Stage a metadata block write through the active transaction. */
int extfs_write_block(extfs_sb_info_t *sb, uint32_t phys_block, const void *buf)
{
    if (!sb || !sb->es || !buf || sb->read_only) return sb && sb->read_only ? -EROFS : -EINVAL;
    if (phys_block >= sb->blocks_count) {
        plogk("extfs: Drive %u: write to block %u out of range (count %llu)\n", sb->device.drive, phys_block, sb->blocks_count);
        return -EINVAL;
    }
    int served = fs_txn_stage_active(&sb->transaction_log, &sb->active_transaction, phys_block, buf, FS_TXN_METADATA);
    if (served > 0) return EOK;
    if (served < 0) return served;
    return extfs_disk_write(sb, extfs_block_offset(sb, phys_block), buf, sb->block_size);
}

/* Stage an ordered data block write through the active transaction. */
int extfs_write_data_block(extfs_sb_info_t *sb, uint32_t phys_block, const void *buf)
{
    if (!sb || !sb->es || !buf || sb->read_only) return sb && sb->read_only ? -EROFS : -EINVAL;
    if (phys_block >= sb->blocks_count) {
        plogk("extfs: Drive %u: data write to block %u out of range (count %llu)\n", sb->device.drive, phys_block, sb->blocks_count);
        return -EIO;
    }
    int served = fs_txn_stage_active(&sb->transaction_log, &sb->active_transaction, phys_block, buf, FS_TXN_ORDERED_DATA);
    if (served > 0) return EOK;
    if (served < 0) return served;
    return blockdev_write_bytes(&sb->device, extfs_block_offset(sb, phys_block), buf, sb->block_size);
}

/* Begin a transaction, making it the volume's active one. */
int extfs_transaction_begin(extfs_sb_info_t *sb, fs_txn_t *transaction, uint32_t credits)
{
    int  status;
    bool busy;

    if (!sb || !transaction || !sb->transaction_log_initialized) return -EINVAL;
    if (sb->read_only) return -EROFS;

    /*
     * Read the active pointer under the log lock: the publish here and the
     * clear in commit/abort happen under the same lock, so this check is
     * data-race-free.  Mutual exclusion between two concurrent begins is
     * provided by fs_txn_begin()->fs_txn_claim_log() (only one transaction
     * owns the log at a time); the check is a fast-path rejection, and a
     * begin that passes it but finds the log already claimed simply waits.
     */
    fs_txn_log_lock(&sb->transaction_log);
    busy = sb->active_transaction != NULL;
    fs_txn_log_unlock(&sb->transaction_log);
    if (busy) return -EBUSY;

    status = fs_txn_begin(&sb->transaction_log, credits, transaction);
    if (status == EOK) {
        /* Publish under the log lock so readers take a consistent snapshot. */
        fs_txn_log_lock(&sb->transaction_log);
        sb->active_transaction = transaction;
        fs_txn_log_unlock(&sb->transaction_log);
    }
    return status;
}

/* Commit the active transaction, downgrading to read-only on failure. */
int extfs_transaction_commit(extfs_sb_info_t *sb, fs_txn_t *transaction)
{
    if (!sb || !transaction || sb->active_transaction != transaction) return -EINVAL;

    /*
     * Keep active_transaction published for the whole commit and hold the
     * log lock across it.  fs_txn_read_active()/fs_txn_stage_active() read
     * *active_pp under the same lock, so a concurrent reader/writer either
     * stages through the transaction (before commit starts) or falls back to
     * the device (after commit and the pointer clear, both under the lock) -
     * it can never bypass to the device while the commit is still flushing
     * ordered data, metadata or the checkpoint, which would observe (or
     * interleave with) a half-committed state.  fs_txn_commit() requires the
     * lock for its buffer-list walks and for the final free.
     */
    fs_txn_log_lock(&sb->transaction_log);
    int status             = fs_txn_commit(transaction);
    sb->active_transaction = 0;
    fs_txn_log_unlock(&sb->transaction_log);
    if (status != EOK) sb->read_only = 1;
    return status;
}

/* Abort a transaction and reload the allocator counters it changed. */
void extfs_transaction_abort(extfs_sb_info_t *sb, fs_txn_t *transaction, int error)
{
    if (!sb || !transaction || sb->active_transaction != transaction) return;
    fs_txn_log_lock(&sb->transaction_log);
    sb->active_transaction = 0;
    fs_txn_abort(transaction, error);
    fs_txn_log_unlock(&sb->transaction_log);

    /* Discard allocator counter changes that only existed in the aborted transaction. */
    if (blockdev_read_bytes(&sb->device, 1024, sb->es, sizeof(*sb->es)) != EOK) {
        sb->read_only = 1;
        return;
    }
    for (uint32_t i = 0; i < sb->gdb_count; i++) {
        uint32_t count     = sb->desc_per_block;
        uint32_t remaining = sb->groups_count - (i * sb->desc_per_block);
        if (remaining < count) count = remaining;
        uint64_t offset = extfs_block_offset(sb, sb->s_first_data_block + 1 + i);
        for (uint32_t j = 0; j < count; j++) {
            if (blockdev_read_bytes(&sb->device, offset + ((uint64_t)j * sb->desc_size), &sb->group_desc[(i * sb->desc_per_block) + j], sb->desc_size) != EOK) {
                sb->read_only = 1;
                return;
            }
        }
    }
}

/* Read a whole on-disk inode, verifying metadata_csum when enabled. */
int extfs_read_inode_bytes(extfs_sb_info_t *sb, uint32_t ino, uint8_t *inode)
{
    uint32_t group, offset, block;
    uint64_t byte_offset;

    if (!sb || !sb->es || !inode || ino == 0 || ino > sb->es->s_inodes_count) return -EINVAL;

    group       = (ino - 1) / sb->inodes_per_group;
    offset      = (ino - 1) % sb->inodes_per_group;
    block       = sb->group_desc[group].bg_inode_table + ((offset * sb->inode_size) / sb->block_size);
    byte_offset = extfs_block_offset(sb, block) + ((offset * sb->inode_size) % sb->block_size);

    int status = extfs_disk_read(sb, byte_offset, inode, sb->inode_size);
    if (status == EOK && (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) {
        uint16_t stored_lo, stored_hi = 0;
        memcpy(&stored_lo, inode + 124, sizeof(stored_lo));
        if (extfs_inode_has_checksum_hi(sb, inode)) memcpy(&stored_hi, inode + 130, sizeof(stored_hi));
        uint32_t calculated = extfs_inode_checksum(sb, ino, inode);
        uint32_t stored     = stored_lo | (uint32_t)stored_hi << 16;
        uint32_t mask       = extfs_inode_has_checksum_hi(sb, inode) ? UINT32_MAX : UINT16_MAX;
        if ((stored & mask) != (calculated & mask)) {
            plogk("extfs: Drive %u: inode %u checksum mismatch.\n", sb->device.drive, ino);
            status = -EIO;
        }
    }
    return status;
}

/* Write a whole on-disk inode after refreshing its checksum. */
int extfs_write_inode_bytes(extfs_sb_info_t *sb, uint32_t ino, uint8_t *inode)
{
    uint32_t group, offset, block;
    uint64_t byte_offset;

    if (!sb || !sb->es || !inode || sb->read_only) return sb && sb->read_only ? -EROFS : -EINVAL;
    if (ino == 0 || ino > sb->es->s_inodes_count) return -EINVAL;

    group       = (ino - 1) / sb->inodes_per_group;
    offset      = (ino - 1) % sb->inodes_per_group;
    block       = sb->group_desc[group].bg_inode_table + ((offset * sb->inode_size) / sb->block_size);
    byte_offset = extfs_block_offset(sb, block) + ((offset * sb->inode_size) % sb->block_size);

    if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        uint32_t checksum = extfs_inode_checksum(sb, ino, inode);
        memcpy(inode + 124, &checksum, 2);
        if (extfs_inode_has_checksum_hi(sb, inode)) memcpy(inode + 130, (uint8_t *)&checksum + 2, 2);
    }
    return extfs_disk_write(sb, byte_offset, inode, sb->inode_size);
}

/* Read a raw inode, verifying its metadata_csum when enabled. */
int extfs_read_inode_raw(extfs_sb_info_t *sb, uint32_t ino, ext2_inode_t *raw)
{
    if (!sb || !raw) return -EINVAL;
    uint8_t *inode = malloc(sb->inode_size);
    if (!inode) return -ENOMEM;
    int status = extfs_read_inode_bytes(sb, ino, inode);
    memset(raw, 0, sizeof(*raw));
    if (status == EOK) memcpy(raw, inode, sizeof(*raw));
    free(inode);
    return status;
}

/* Read the ext4 creation timestamp from the inode extra fields. */
int extfs_read_birthtime(extfs_sb_info_t *sb, uint32_t ino, int64_t *seconds, int32_t *nanoseconds)
{
    uint32_t group, offset, block;
    uint64_t byte_offset;
    int      status = -EOPNOTSUPP;

    if (!sb || !sb->es || !seconds || !nanoseconds || sb->inode_size < 152 || ino == 0 || ino > sb->es->s_inodes_count || extfs_detect_version(sb->es) < 4) return -EOPNOTSUPP;
    group       = (ino - 1) / sb->inodes_per_group;
    offset      = (ino - 1) % sb->inodes_per_group;
    block       = sb->group_desc[group].bg_inode_table + ((offset * sb->inode_size) / sb->block_size);
    byte_offset = extfs_block_offset(sb, block) + ((offset * sb->inode_size) % sb->block_size);

    uint8_t *inode = malloc(sb->inode_size);
    if (!inode) return -ENOMEM;
    if (extfs_disk_read(sb, byte_offset, inode, sb->inode_size) == EOK) {
        uint16_t extra = load_le16(inode + 128);
        if (extra >= 24 && extra <= sb->inode_size - 128) {
            uint32_t crtime       = load_le32(inode + 144);
            uint32_t crtime_extra = load_le32(inode + 148);
            if (crtime) {
                *seconds     = (int64_t)(int32_t)crtime + ((int64_t)(crtime_extra & 3U) << 32);
                *nanoseconds = (int32_t)((crtime_extra >> 2) & 0x3fffffffU);
                status       = EOK;
            } else {
                status = -ENOENT;
            }
        } else {
            status = -ENOENT;
        }
    }
    free(inode);
    return status;
}

/* Read the extended atime/mtime/ctime fields from an ext4 inode. */
int extfs_read_inode_times(extfs_sb_info_t *sb, uint32_t ino, const ext2_inode_t *raw, int64_t *atime, int32_t *atime_ns, int64_t *mtime, int32_t *mtime_ns, int64_t *ctime, int32_t *ctime_ns)
{
    uint32_t group, offset, block;
    uint64_t byte_offset;

    if (!sb || !sb->es || !raw || !atime || !atime_ns || !mtime || !mtime_ns || !ctime || !ctime_ns) return -EINVAL;
    if (extfs_detect_version(sb->es) < 4 || sb->inode_size < 144 || ino == 0 || ino > sb->es->s_inodes_count) return -EOPNOTSUPP;

    group       = (ino - 1) / sb->inodes_per_group;
    offset      = (ino - 1) % sb->inodes_per_group;
    block       = sb->group_desc[group].bg_inode_table + ((offset * sb->inode_size) / sb->block_size);
    byte_offset = extfs_block_offset(sb, block) + ((offset * sb->inode_size) % sb->block_size);

    uint8_t *inode = malloc(sb->inode_size);
    if (!inode) return -ENOMEM;
    int status = extfs_disk_read(sb, byte_offset, inode, sb->inode_size);
    if (status == EOK) {
        uint16_t extra = (uint16_t)(inode[128] | ((uint16_t)inode[129] << 8));
        if (extra >= 16 && extra <= sb->inode_size - 128) {
            uint32_t ctime_extra = load_le32(inode + 132);
            uint32_t mtime_extra = load_le32(inode + 136);
            uint32_t atime_extra = load_le32(inode + 140);
            *ctime               = (int64_t)(int32_t)raw->i_ctime + ((int64_t)(ctime_extra & 3U) << 32);
            *ctime_ns            = (int32_t)((ctime_extra >> 2) & 0x3FFFFFFFU);
            *mtime               = (int64_t)(int32_t)raw->i_mtime + ((int64_t)(mtime_extra & 3U) << 32);
            *mtime_ns            = (int32_t)((mtime_extra >> 2) & 0x3FFFFFFFU);
            *atime               = (int64_t)(int32_t)raw->i_atime + ((int64_t)(atime_extra & 3U) << 32);
            *atime_ns            = (int32_t)((atime_extra >> 2) & 0x3FFFFFFFU);
            status               = EOK;
        } else {
            status = -EOPNOTSUPP;
        }
    }
    free(inode);
    return status;
}

/* Write a raw inode, optionally updating the ext4 nanosecond fields. */
static int extfs_write_inode_internal(extfs_sb_info_t *sb, uint32_t ino, const ext2_inode_t *raw, const uint32_t *time_extra)
{
    uint32_t group, offset, block;
    uint64_t byte_offset;

    if (!sb || !raw || sb->read_only) return sb && sb->read_only ? -EROFS : -EINVAL;
    if (ino == 0 || ino > sb->es->s_inodes_count) return -EINVAL;

    group       = (ino - 1) / sb->inodes_per_group;
    offset      = (ino - 1) % sb->inodes_per_group;
    block       = sb->group_desc[group].bg_inode_table + ((offset * sb->inode_size) / sb->block_size);
    byte_offset = extfs_block_offset(sb, block) + ((offset * sb->inode_size) % sb->block_size);

    /* Preserve ext4 extra inode fields and update the checksum over the full inode. */
    uint8_t *inode = malloc(sb->inode_size);
    if (!inode) return -ENOMEM;
    int status = extfs_disk_read(sb, byte_offset, inode, sb->inode_size);
    if (status == EOK) {
        memcpy(inode, raw, sizeof(*raw));
        if (sb->inode_size > 128 && raw->i_mode) {
            uint16_t extra = 0, desired = 0;
            memcpy(&extra, inode + 128, 2);
            memcpy(&desired, (uint8_t *)sb->es + 350, 2);
            if (!desired) memcpy(&desired, (uint8_t *)sb->es + 348, 2);
            if (desired > sb->inode_size - 128) desired = (uint16_t)(sb->inode_size - 128);
            if (!extra && desired) memcpy(inode + 128, &desired, 2);
        }
        if (time_extra && extfs_detect_version(sb->es) >= 4) {
            uint16_t extra = 0;
            memcpy(&extra, inode + 128, 2);
            if (sb->inode_size >= 144 && extra >= 16 && extra <= sb->inode_size - 128) {
                store_le32(inode + 132, time_extra[0]);
                store_le32(inode + 136, time_extra[1]);
                store_le32(inode + 140, time_extra[2]);
            }
        }
        status = extfs_write_inode_bytes(sb, ino, inode);
    }
    free(inode);
    return status;
}

/* Encode milliseconds/seconds as the ext4 extra-time word. */
static uint32_t extfs_time_extra_word(int64_t seconds, int32_t nanoseconds)
{
    return (((uint32_t)nanoseconds & 0x3FFFFFFFU) << 2) | (uint32_t)(((uint64_t)seconds >> 32) & 3U);
}

/* Write a raw inode with updated ext4 nanosecond timestamps. */
int extfs_write_inode_times_raw(extfs_sb_info_t *sb, uint32_t ino, const ext2_inode_t *raw, int64_t atime, int32_t atime_ns, int64_t mtime, int32_t mtime_ns, int64_t ctime, int32_t ctime_ns)
{
    if (!sb || !raw) return -EINVAL;
    uint32_t extra[3];
    extra[0] = extfs_time_extra_word(ctime, ctime_ns);
    extra[1] = extfs_time_extra_word(mtime, mtime_ns);
    extra[2] = extfs_time_extra_word(atime, atime_ns);
    return extfs_write_inode_internal(sb, ino, raw, extra);
}

/* Write a raw inode, preserving extra fields and the checksum. */
int extfs_write_inode_raw(extfs_sb_info_t *sb, uint32_t ino, const ext2_inode_t *raw)
{
    return extfs_write_inode_internal(sb, ino, raw, NULL);
}

/* Read one group descriptor from the descriptor table. */
int extfs_read_group_desc(extfs_sb_info_t *sb, uint32_t group, ext2_group_desc_t *desc)
{
    uint32_t desc_block, desc_offset;
    uint64_t byte_offset;

    if (!sb || !desc || group >= sb->groups_count) return -EINVAL;
    desc_block  = sb->s_first_data_block + 1 + (group / sb->desc_per_block);
    desc_offset = group % sb->desc_per_block;
    byte_offset = extfs_block_offset(sb, desc_block) + ((uint64_t)desc_offset * sb->desc_size);

    memset(desc, 0, sizeof(*desc));
    return extfs_disk_read(sb, byte_offset, desc, sb->desc_size);
}

/* Write one group descriptor, refreshing its checksum. */
int extfs_write_group_desc(extfs_sb_info_t *sb, uint32_t group, const ext2_group_desc_t *desc)
{
    uint32_t desc_block, desc_offset;
    uint64_t byte_offset;

    if (!sb || !desc || sb->read_only) return sb && sb->read_only ? -EROFS : -EINVAL;
    if (group >= sb->groups_count) return -EINVAL;
    desc_block  = sb->s_first_data_block + 1 + (group / sb->desc_per_block);
    desc_offset = group % sb->desc_per_block;
    byte_offset = extfs_block_offset(sb, desc_block) + ((uint64_t)desc_offset * sb->desc_size);

    ext2_group_desc_t copy            = *desc;
    copy.bg_checksum                  = extfs_group_desc_checksum(sb, group, &copy);
    sb->group_desc[group].bg_checksum = copy.bg_checksum;
    return extfs_disk_write(sb, byte_offset, &copy, sb->desc_size);
}

/* Read, validate and fully initialize the volume's superblock state. */
int extfs_read_super(extfs_sb_info_t *sb, const blockdev_device_t *device)
{
    int      status;
    uint32_t i;

    if (!sb || !device) return -EINVAL;
    memset(sb, 0, sizeof(*sb));
    memcpy(&sb->device, device, sizeof(sb->device));
    blockdev_retain(&sb->device);

    sb->es = calloc(1, sizeof(ext2_super_block_t));
    if (!sb->es) {
        blockdev_release(&sb->device);
        return -ENOMEM;
    }

    status = extfs_disk_read(sb, 1024, sb->es, sizeof(ext2_super_block_t));
    if (status != EOK) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EIO;
    }

    if (sb->es->s_magic != 0xEF53) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EINVAL;
    }

    if (sb->es->s_rev_level > EXT2_MAX_SUPP_REV || sb->es->s_log_block_size > 2 || !sb->es->s_blocks_per_group || !sb->es->s_inodes_per_group || sb->es->s_blocks_count <= sb->es->s_first_data_block) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EINVAL;
    }

    uint32_t supported_incompat = EXT2_FEATURE_INCOMPAT_FILETYPE | EXT3_FEATURE_INCOMPAT_RECOVER | EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT | EXT4_FEATURE_INCOMPAT_FLEX_BG
                                  | EXT4_FEATURE_INCOMPAT_CSUM_SEED | EXT4_FEATURE_INCOMPAT_LARGEDIR;
    uint32_t unsupported_incompat = sb->es->s_feature_incompat & ~supported_incompat;
    if (unsupported_incompat || (sb->es->s_feature_incompat & EXT3_FEATURE_INCOMPAT_JOURNAL_DEV)) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EOPNOTSUPP;
    }

    sb->log_block_size = sb->es->s_log_block_size;
    sb->block_size     = EXT2_MIN_BLOCK_SIZE << sb->log_block_size;
    sb->read_only      = device->read_only;

    sb->blocks_count = sb->es->s_blocks_count;
    if (sb->es->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) sb->blocks_count |= (uint64_t)extfs_super_u32(sb->es, 336) << 32;
    if (sb->blocks_count > UINT32_MAX) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EFBIG;
    }

    if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_BIGALLOC) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EOPNOTSUPP;
    }

    sb->checksum_seed = (sb->es->s_feature_incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) ? extfs_super_u32(sb->es, 624) : crc32c_update(~0U, sb->es->s_uuid, sizeof(sb->es->s_uuid));
    if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
        if (*((uint8_t *)sb->es + 373) != 1 || extfs_super_u32(sb->es, 1020) != crc32c_update(~0U, sb->es, 1020)) {
            free(sb->es);
            blockdev_release(&sb->device);
            return -EIO;
        }
    }

    uint32_t supported_ro = EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT2_FEATURE_RO_COMPAT_LARGE_FILE | EXT2_FEATURE_RO_COMPAT_BTREE_DIR | EXT4_FEATURE_RO_COMPAT_HUGE_FILE
                            | EXT4_FEATURE_RO_COMPAT_GDT_CSUM | EXT4_FEATURE_RO_COMPAT_DIR_NLINK | EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE | EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
    if (sb->es->s_feature_ro_compat & ~supported_ro) sb->read_only = 1;
    if (!(sb->es->s_state & EXT2_VALID_FS) && !(sb->es->s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL)) sb->read_only = 1;

    if (sb->es->s_blocks_per_group > sb->block_size * 8 || sb->es->s_inodes_per_group > sb->block_size * 8) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EINVAL;
    }

    sb->s_first_data_block = sb->es->s_first_data_block;
    sb->blocks_per_group   = sb->es->s_blocks_per_group;
    sb->inodes_per_group   = sb->es->s_inodes_per_group;
    sb->inode_size         = sb->es->s_inode_size;
    sb->s_first_ino        = sb->es->s_first_ino;

    if (sb->inode_size == 0) sb->inode_size = EXT2_GOOD_OLD_INODE_SIZE;

    if (sb->inode_size < sizeof(ext2_inode_t) || sb->inode_size > sb->block_size || (sb->inode_size & (sb->inode_size - 1))) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -EINVAL;
    }
    if (sb->s_first_ino == 0) sb->s_first_ino = EXT2_GOOD_OLD_FIRST_INO;
    sb->groups_count = (uint32_t)((sb->blocks_count - sb->s_first_data_block + sb->blocks_per_group - 1) / sb->blocks_per_group);
    sb->desc_size    = (sb->es->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) ? sb->es->s_desc_size : 32;
    if (sb->desc_size < 32 || sb->desc_size > sizeof(ext2_group_desc_t) || (sb->desc_size & 7)) {
        extfs_free_super(sb);
        return -EINVAL;
    }
    sb->desc_per_block = sb->block_size / sb->desc_size;
    sb->gdb_count      = (sb->groups_count + sb->desc_per_block - 1) / sb->desc_per_block;
    sb->group_desc     = calloc(sb->groups_count, sizeof(ext2_group_desc_t));
    if (!sb->group_desc) {
        free(sb->es);
        blockdev_release(&sb->device);
        return -ENOMEM;
    }

    for (i = 0; i < sb->gdb_count; i++) {
        uint32_t blk       = sb->s_first_data_block + 1 + i;
        uint64_t off       = extfs_block_offset(sb, blk);
        uint32_t count     = sb->desc_per_block;
        uint32_t remaining = sb->groups_count - (i * sb->desc_per_block);
        if (remaining < count) count = remaining;

        for (uint32_t j = 0; j < count; j++) {
            status = extfs_disk_read(sb, off + ((uint64_t)j * sb->desc_size), &sb->group_desc[(i * sb->desc_per_block) + j], sb->desc_size);
            if (status != EOK) {
                extfs_free_super(sb);
                return -EIO;
            }
        }
    }

    for (i = 0; i < sb->groups_count; i++) {
        ext2_group_desc_t *desc = &sb->group_desc[i];
        if (desc->bg_block_bitmap_hi || desc->bg_inode_bitmap_hi || desc->bg_inode_table_hi || desc->bg_block_bitmap >= sb->blocks_count || desc->bg_inode_bitmap >= sb->blocks_count
            || desc->bg_inode_table >= sb->blocks_count || desc->bg_checksum != extfs_group_desc_checksum(sb, i, desc)) {
            extfs_free_super(sb);
            return -EINVAL;
        }
    }

    const fs_txn_backend_ops_t *journal_ops = 0;
    if (sb->es->s_feature_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL) {
        status = extfs_jnl_open(sb, &sb->journal);
        if (status != EOK) {
            extfs_free_super(sb);
            return status;
        }
        journal_ops = extfs_jnl_backend_ops();
    } else if (sb->es->s_feature_incompat & EXT3_FEATURE_INCOMPAT_RECOVER) {
        extfs_free_super(sb);
        return -EINVAL;
    }

    status = fs_txn_log_init(&sb->transaction_log, &sb->device, sb->block_size, journal_ops, sb->journal);
    if (status != EOK) {
        extfs_free_super(sb);
        return status;
    }
    sb->transaction_log_initialized = 1;

    /* Replay the journal before exposing the root inode. */
    status = fs_txn_recover(&sb->transaction_log);
    if (status != EOK) {
        extfs_free_super(sb);
        return status;
    }

    return EOK;
}

/* Write the superblock, refreshing its checksum when enabled. */
int extfs_write_super(extfs_sb_info_t *sb)
{
    if (!sb || !sb->es) return -EINVAL;
    if (sb->read_only) return -EROFS;
    if (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) extfs_super_put_u32(sb->es, 1020, crc32c_update(~0U, sb->es, 1020));
    return extfs_disk_write(sb, 1024, sb->es, sizeof(ext2_super_block_t));
}

/* Release every resource owned by the superblock state. */
void extfs_free_super(extfs_sb_info_t *sb)
{
    if (!sb) return;
    if (sb->transaction_log_initialized) fs_txn_log_destroy(&sb->transaction_log);
    if (sb->journal) extfs_jnl_close(sb->journal);
    if (sb->group_desc) free(sb->group_desc);
    if (sb->es) free(sb->es);
    blockdev_release(&sb->device);
    memset(sb, 0, sizeof(*sb));
}

#endif
