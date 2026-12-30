/*
 *
 *      xattr.c
 *      ext2/ext3/ext4 filesystem - extended attribute handling
 *
 *      2026/12/30 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/extfs/extfs.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/crc32c.h>
#include <mem/heap.h>

#if CONFIG_EXTFS

#    define EXTFS_XATTR_MAGIC           0xEA020000U
#    define EXTFS_XATTR_INDEX_USER      1
#    define EXTFS_XATTR_INDEX_TRUSTED   4
#    define EXTFS_XATTR_INDEX_SECURITY  6
#    define EXTFS_XATTR_HDR_SIZE        32
#    define EXTFS_XATTR_ENTRY_SIZE      16
#    define EXTFS_XATTR_MIN_ENTRY       20
#    define EXTFS_XATTR_BODY_MAGIC_SIZE 4

/* Decoded attribute entry from either the inode body or the external block. */
typedef struct extfs_xattr_kv {
        uint8_t        index;
        uint8_t        name_len;
        uint8_t        name[256];
        const uint8_t *value;
        uint32_t       value_size;
} extfs_xattr_kv_t;

/* Loaded view of one inode's attributes across both storage locations. */
typedef struct extfs_xattr_ctx {
        extfs_sb_info_t  *sb;
        extfs_handle_t   *h;
        uint8_t          *inode;
        uint32_t          hdr_off;
        uint32_t          body_off;
        uint32_t          body_space;
        uint8_t          *block;
        uint64_t          block_no;
        uint32_t          block_refcount;
        extfs_xattr_kv_t *entries;
        int               count;
        int               capacity;
} extfs_xattr_ctx_t;

/* Read a little-endian 16-bit xattr field. */
static uint16_t extfs_xattr_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

/* Read a little-endian 32-bit xattr field. */
static uint32_t extfs_xattr_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Store a little-endian 16-bit xattr field. */
static void extfs_xattr_put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

/* Store a little-endian 32-bit xattr field. */
static void extfs_xattr_put32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
    p[2] = (uint8_t)(value >> 16);
    p[3] = (uint8_t)(value >> 24);
}

/* Split a full attribute name into its on-disk index and suffix. */
static int extfs_xattr_parse_name(const char *name, uint8_t *index, const char **suffix, size_t *suffix_len)
{
    if (!name) return -EOPNOTSUPP;
    if (!strncmp(name, "user.", 5)) {
        *index  = EXTFS_XATTR_INDEX_USER;
        *suffix = name + 5;
    } else if (!strncmp(name, "trusted.", 8)) {
        *index  = EXTFS_XATTR_INDEX_TRUSTED;
        *suffix = name + 8;
    } else if (!strncmp(name, "security.", 9)) {
        *index  = EXTFS_XATTR_INDEX_SECURITY;
        *suffix = name + 9;
    } else {
        return -EOPNOTSUPP;
    }

    size_t len = strlen(*suffix);
    if (!len || len > 255) return -ERANGE;
    *suffix_len = len;
    return EOK;
}

/* Return the namespace prefix for an on-disk attribute index. */
static const char *extfs_xattr_index_prefix(uint8_t index, size_t *prefix_len)
{
    switch (index) {
        case EXTFS_XATTR_INDEX_USER :
            *prefix_len = 5;
            return "user.";
        case EXTFS_XATTR_INDEX_TRUSTED :
            *prefix_len = 8;
            return "trusted.";
        case EXTFS_XATTR_INDEX_SECURITY :
            *prefix_len = 9;
            return "security.";
        default :
            return NULL;
    }
}

/* Combine the low and high inode xattr block fields. */
static uint64_t extfs_inode_xattr_block(const ext2_inode_t *raw)
{
    return raw->i_file_acl | ((uint64_t)raw->l_i_file_acl_high << 32);
}

/* Checksum an external xattr block for metadata_csum volumes. */
static uint32_t extfs_xattr_block_checksum(extfs_sb_info_t *sb, uint32_t block, const uint8_t *buffer)
{
    uint64_t block64  = block;
    uint32_t zero     = 0;
    uint32_t checksum = crc32c_update(sb->checksum_seed, &block64, sizeof(block64));
    checksum          = crc32c_update(checksum, buffer, 16);
    checksum          = crc32c_update(checksum, &zero, sizeof(zero));
    return crc32c_update(checksum, buffer + 20, sb->block_size - 20);
}

/* Read and validate an inode's external xattr block. */
static int extfs_xattr_read_block(extfs_sb_info_t *sb, uint64_t block, uint8_t **out)
{
    if (!block || block > UINT32_MAX || block >= sb->blocks_count) return -EIO;
    uint8_t *buffer = malloc(sb->block_size);

    if (!buffer) return -ENOMEM;
    int status = extfs_read_block(sb, (uint32_t)block, buffer);
    if (status == EOK) {
        if (extfs_xattr_le32(buffer) != EXTFS_XATTR_MAGIC || !extfs_xattr_le32(buffer + 4) || extfs_xattr_le32(buffer + 8) != 1) status = -EIO;
    }
    if (status == EOK && (sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) {
        if (extfs_xattr_le32(buffer + 16) != extfs_xattr_block_checksum(sb, (uint32_t)block, buffer)) status = -EIO;
    }
    if (status != EOK) {
        free(buffer);
        return status;
    }

    *out = buffer;
    return EOK;
}

/* Commit an xattr transaction, aborting it on failure. */
static int extfs_xattr_finish(extfs_sb_info_t *sb, fs_txn_t *transaction, int status)
{
    if (status != EOK) {
        extfs_transaction_abort(sb, transaction, status);
        return status;
    }
    return extfs_transaction_commit(sb, transaction);
}

/* Compute the in-inode xattr region for an inode, or zero when absent. */
static void extfs_xattr_ibody_region(extfs_sb_info_t *sb, const uint8_t *inode, uint32_t *hdr_off, uint32_t *body_off, uint32_t *body_space)
{
    *hdr_off    = 0;
    *body_off   = 0;
    *body_space = 0;
    if (sb->inode_size <= EXT2_GOOD_OLD_INODE_SIZE) return;
    uint16_t extra = extfs_xattr_le16(inode + EXT2_GOOD_OLD_INODE_SIZE);
    if (extra < 4 || 128U + extra + EXTFS_XATTR_BODY_MAGIC_SIZE + 4U > sb->inode_size) return;
    *hdr_off    = 128U + extra;
    *body_off   = *hdr_off + EXTFS_XATTR_BODY_MAGIC_SIZE;
    *body_space = sb->inode_size - *body_off;
}

/* Decode entries from one xattr area into the shared entry array. */
static int extfs_xattr_parse_area(const uint8_t *entries_start, const uint8_t *value_base, uint32_t entry_limit, uint32_t value_limit, extfs_xattr_kv_t *entries, int *count, int max_entries)
{
    uint32_t offset = 0;

    while (offset + 4 <= entry_limit) {
        const uint8_t *entry    = entries_start + offset;
        uint8_t        name_len = entry[0];
        if (!name_len) return EOK;
        if (offset + EXTFS_XATTR_ENTRY_SIZE > entry_limit) return -EIO;
        uint8_t  index      = entry[1];
        uint16_t value_offs = extfs_xattr_le16(entry + 2);
        uint32_t value_inum = extfs_xattr_le32(entry + 4);
        uint32_t value_size = extfs_xattr_le32(entry + 8);
        uint32_t entry_len  = ((uint32_t)EXTFS_XATTR_ENTRY_SIZE + name_len + 3U) & ~3U;
        if (offset + entry_len > entry_limit || *count >= max_entries) return -EIO;
        if (value_inum) return -EOPNOTSUPP;
        if (value_size && (value_size > value_limit || (uint32_t)value_offs + value_size > value_limit)) return -EIO;
        entries[*count].index      = index;
        entries[*count].name_len   = name_len;
        entries[*count].value      = value_size ? value_base + value_offs : NULL;
        entries[*count].value_size = value_size;
        memcpy(entries[*count].name, entry + EXTFS_XATTR_ENTRY_SIZE, name_len);
        entries[*count].name[name_len] = '\0';
        (*count)++;
        offset += entry_len;
    }
    return -EIO;
}

/* Free a loaded xattr context. */
static void extfs_xattr_ctx_free(extfs_xattr_ctx_t *ctx)
{
    free(ctx->entries);
    free(ctx->block);
    free(ctx->inode);
    memset(ctx, 0, sizeof(*ctx));
}

/* Read an inode and decode attributes from its body and external block. */
static int extfs_xattr_ctx_load(extfs_handle_t *h, extfs_xattr_ctx_t *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    if (!h || !h->sb) return -EINVAL;
    extfs_sb_info_t *sb = h->sb;
    ctx->sb             = sb;
    ctx->h              = h;
    ctx->inode          = malloc(sb->inode_size);
    if (!ctx->inode) return -ENOMEM;
    int status = extfs_read_inode_bytes(sb, h->inode_no, ctx->inode);
    if (status != EOK) goto fail;

    extfs_xattr_ibody_region(sb, ctx->inode, &ctx->hdr_off, &ctx->body_off, &ctx->body_space);
    ext2_inode_t raw;
    memcpy(&raw, ctx->inode, sizeof(raw));
    uint64_t block_no = extfs_inode_xattr_block(&raw);
    if (block_no) {
        status = extfs_xattr_read_block(sb, block_no, &ctx->block);
        if (status != EOK) goto fail;
        ctx->block_no       = block_no;
        ctx->block_refcount = extfs_xattr_le32(ctx->block + 4);
    }

    int max       = (int)(sb->inode_size / EXTFS_XATTR_MIN_ENTRY) + (int)(sb->block_size / EXTFS_XATTR_MIN_ENTRY) + 4;
    ctx->entries  = calloc((size_t)max, sizeof(extfs_xattr_kv_t));
    ctx->capacity = max;
    if (!ctx->entries) {
        status = -ENOMEM;
        goto fail;
    }
    ctx->count = 0;
    if (ctx->hdr_off && extfs_xattr_le32(ctx->inode + ctx->hdr_off) == EXTFS_XATTR_MAGIC) {
        status = extfs_xattr_parse_area(ctx->inode + ctx->body_off, ctx->inode + ctx->body_off, ctx->body_space, ctx->body_space, ctx->entries, &ctx->count, ctx->capacity);
        if (status != EOK) goto fail;
    }
    if (ctx->block) {
        status = extfs_xattr_parse_area(ctx->block + EXTFS_XATTR_HDR_SIZE, ctx->block, sb->block_size, sb->block_size, ctx->entries, &ctx->count, ctx->capacity);
        if (status != EOK) goto fail;
    }
    return EOK;
fail:
    extfs_xattr_ctx_free(ctx);
    return status;
}

/* Find an entry by on-disk index and suffix name. */
static int extfs_xattr_find(const extfs_xattr_ctx_t *ctx, uint8_t index, const char *suffix, size_t suffix_len)
{
    for (int i = 0; i < ctx->count; i++) {
        if (ctx->entries[i].index == index && ctx->entries[i].name_len == suffix_len && memcmp(ctx->entries[i].name, suffix, suffix_len) == 0) return i;
    }
    return -1;
}

/* Sort entries the way ext4 expects: by name index, then by name. */
static void extfs_xattr_sort(extfs_xattr_kv_t *entries, int count)
{
    for (int i = 1; i < count; i++) {
        extfs_xattr_kv_t key = entries[i];
        int              j   = i - 1;
        while (j >= 0) {
            int cmp = 0;
            if (entries[j].index != key.index) {
                cmp = (int)entries[j].index - (int)key.index;
            } else {
                int len = entries[j].name_len < key.name_len ? entries[j].name_len : key.name_len;
                cmp     = memcmp(entries[j].name, key.name, (size_t)len);
                if (!cmp) cmp = (int)entries[j].name_len - (int)key.name_len;
            }
            if (cmp <= 0) break;
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }
}

/* Hash one entry the way ext4 does (name bytes then padded value words). */
static uint32_t extfs_xattr_entry_hash(const uint8_t *name, uint32_t name_len, const uint8_t *value, uint32_t value_len)
{
    uint32_t hash = 0;
    for (uint32_t i = 0; i < name_len; i++) hash = (hash << 5) ^ (hash >> 27) ^ name[i];
    uint32_t words = (value_len + 3U) >> 2;
    for (uint32_t i = 0; i < words; i++) hash = (hash << 16) ^ (hash >> 16) ^ extfs_xattr_le32(value + ((size_t)i * 4U));
    return hash;
}

/* Pack entries into a block (with header) or inode body area. */
static int extfs_xattr_pack(extfs_xattr_kv_t *entries, int count, uint8_t *buffer, uint32_t space, int is_block)
{
    memset(buffer, 0, space);
    uint32_t entry_start = is_block ? EXTFS_XATTR_HDR_SIZE : 0;
    if (count > (int)((space - entry_start) / EXTFS_XATTR_MIN_ENTRY)) return -ENOSPC;

    uint16_t *offsets = malloc((size_t)(count ? count : 1) * sizeof(uint16_t));
    if (!offsets) return -ENOMEM;

    uint32_t value_top = space;
    for (int i = 0; i < count; i++) {
        if (!entries[i].value_size) {
            offsets[i] = 0;
            continue;
        }
        if (entries[i].value_size > space) {
            free(offsets);
            return -E2BIG;
        }
        uint32_t next = (value_top - entries[i].value_size) & ~3U;
        if (next < entry_start) {
            free(offsets);
            return -ENOSPC;
        }
        value_top  = next;
        offsets[i] = (uint16_t)value_top;
    }

    uint32_t block_hash = 0;
    uint32_t entry_off  = entry_start;
    for (int i = 0; i < count; i++) {
        uint32_t entry_len = ((uint32_t)EXTFS_XATTR_ENTRY_SIZE + entries[i].name_len + 3U) & ~3U;
        if (entry_off + entry_len + 4U > value_top) {
            free(offsets);
            return -ENOSPC;
        }
        uint8_t *entry = buffer + entry_off;
        entry[0]       = entries[i].name_len;
        entry[1]       = entries[i].index;
        extfs_xattr_put16(entry + 2, offsets[i]);
        extfs_xattr_put32(entry + 4, 0);
        extfs_xattr_put32(entry + 8, entries[i].value_size);
        extfs_xattr_put32(entry + 12, 0);
        memcpy(entry + EXTFS_XATTR_ENTRY_SIZE, entries[i].name, entries[i].name_len);
        if (entries[i].value_size) memcpy(buffer + offsets[i], entries[i].value, entries[i].value_size);
        if (is_block) {
            uint32_t entry_hash = extfs_xattr_entry_hash(entries[i].name, entries[i].name_len, entries[i].value_size ? buffer + offsets[i] : NULL, entries[i].value_size);
            extfs_xattr_put32(entry + 12, entry_hash);
            if (!entry_hash) {
                block_hash = 0;
            } else {
                block_hash = (block_hash << 16) ^ (block_hash >> 16) ^ entry_hash;
            }
        }
        entry_off += entry_len;
    }
    free(offsets);

    if (is_block) {
        extfs_xattr_put32(buffer, EXTFS_XATTR_MAGIC);
        extfs_xattr_put32(buffer + 4, 1);
        extfs_xattr_put32(buffer + 8, 1);
        extfs_xattr_put32(buffer + 12, block_hash);
        extfs_xattr_put32(buffer + 16, 0);
    }
    return EOK;
}

/* Store the checksum of a freshly built xattr block. */
static void extfs_xattr_seal_block(extfs_sb_info_t *sb, uint32_t block, uint8_t *buffer)
{
    if (!(sb->es->s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)) return;
    extfs_xattr_put32(buffer + 16, 0);
    extfs_xattr_put32(buffer + 16, extfs_xattr_block_checksum(sb, block, buffer));
}

/* Update the accounted sector count after adding or dropping one xattr block. */
static void extfs_xattr_adjust_blocks(extfs_sb_info_t *sb, ext2_inode_t *raw, int64_t blocks)
{
    int64_t delta = blocks * (int64_t)(sb->block_size / 512);
    if (sb->es->s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
        uint64_t total       = raw->i_blocks | ((uint64_t)raw->l_i_blocks_high << 32);
        total                = (uint64_t)((int64_t)total + delta);
        raw->i_blocks        = (uint32_t)total;
        raw->l_i_blocks_high = (uint16_t)(total >> 32);
    } else {
        raw->i_blocks = (uint32_t)((int64_t)raw->i_blocks + delta);
    }
}

/* Decrement the reference count of a shared xattr block. */
static int extfs_xattr_unref_block(extfs_sb_info_t *sb, uint32_t block, uint8_t *buffer)
{
    uint32_t refcount = extfs_xattr_le32(buffer + 4);
    if (refcount <= 1) return EOK;
    refcount--;
    extfs_xattr_put32(buffer + 4, refcount);
    extfs_xattr_seal_block(sb, block, buffer);
    return extfs_write_block(sb, block, buffer);
}

/* Split entries between the inode body and external block, then persist both. */
static int extfs_xattr_persist(extfs_xattr_ctx_t *ctx, extfs_xattr_kv_t *entries, int count)
{
    extfs_sb_info_t *sb = ctx->sb;
    extfs_xattr_sort(entries, count);

    extfs_xattr_kv_t *body_entries  = calloc((size_t)ctx->capacity, sizeof(extfs_xattr_kv_t));
    extfs_xattr_kv_t *block_entries = calloc((size_t)ctx->capacity, sizeof(extfs_xattr_kv_t));
    uint8_t          *body_tmp      = ctx->body_space ? malloc(ctx->body_space) : NULL;
    uint8_t          *block_tmp     = NULL;
    int               status        = EOK;
    int               body_count    = 0;
    int               block_count   = 0;
    if (!body_entries || !block_entries || (ctx->body_space && !body_tmp)) {
        status = -ENOMEM;
        goto out;
    }

    for (int i = 0; i < count; i++) {
        int placed = 0;
        if (ctx->body_space) {
            body_entries[body_count] = entries[i];
            if (extfs_xattr_pack(body_entries, body_count + 1, body_tmp, ctx->body_space, 0) == EOK) {
                body_count++;
                placed = 1;
            }
        }
        if (!placed) block_entries[block_count++] = entries[i];
    }
    if (body_count) {
        /* A failed trial pack may have clobbered the scratch body buffer. */
        status = extfs_xattr_pack(body_entries, body_count, body_tmp, ctx->body_space, 0);
        if (status != EOK) goto out;
    }
    if (block_count) {
        block_tmp = malloc(sb->block_size);
        if (!block_tmp) {
            status = -ENOMEM;
            goto out;
        }
        status = extfs_xattr_pack(block_entries, block_count, block_tmp, sb->block_size, 1);
        if (status != EOK) goto out;
    }

    fs_txn_t transaction;
    status = extfs_transaction_begin(sb, &transaction, 8192);
    if (status != EOK) goto out;

    ext2_inode_t *raw = (ext2_inode_t *)ctx->inode;

    /* Update the in-inode attribute area. */
    if (ctx->hdr_off) {
        if (body_count) {
            extfs_xattr_put32(ctx->inode + ctx->hdr_off, EXTFS_XATTR_MAGIC);
            memcpy(ctx->inode + ctx->body_off, body_tmp, ctx->body_space);
        } else {
            memset(ctx->inode + ctx->hdr_off, 0, sb->inode_size - ctx->hdr_off);
        }
    }

    /* Move the external block between its old/new/empty states. */
    if (block_count) {
        uint32_t block_number = 0;
        int      reused       = 0;
        if (ctx->block_no && ctx->block_refcount <= 1) {
            block_number = (uint32_t)ctx->block_no;
            reused       = 1;
            extfs_xattr_seal_block(sb, block_number, block_tmp);
            status = extfs_write_block(sb, block_number, block_tmp);
        } else {
            if (ctx->block_no) status = extfs_xattr_unref_block(sb, (uint32_t)ctx->block_no, ctx->block);
            if (status == EOK) status = extfs_alloc_block(sb, 0, &block_number);
            if (status == EOK) {
                extfs_xattr_seal_block(sb, block_number, block_tmp);
                status = extfs_write_block(sb, block_number, block_tmp);
            }
        }
        if (status == EOK && !reused) {
            if (!ctx->block_no) extfs_xattr_adjust_blocks(sb, raw, 1);
            raw->i_file_acl        = block_number;
            raw->l_i_file_acl_high = 0;
        }
    } else if (ctx->block_no) {
        if (ctx->block_refcount > 1) {
            status = extfs_xattr_unref_block(sb, (uint32_t)ctx->block_no, ctx->block);
        } else {
            extfs_free_block(sb, (uint32_t)ctx->block_no);
        }
        if (status == EOK) {
            extfs_xattr_adjust_blocks(sb, raw, -1);
            raw->i_file_acl        = 0;
            raw->l_i_file_acl_high = 0;
        }
    }

    if (status == EOK) {
        raw->i_ctime = timer_realtime_seconds32();
        status       = extfs_write_inode_bytes(sb, ctx->h->inode_no, ctx->inode);
    }
    status = extfs_xattr_finish(sb, &transaction, status);
    if (status != EOK) (void)extfs_load_inode(ctx->h);
out:
    free(block_tmp);
    free(body_tmp);
    free(block_entries);
    free(body_entries);
    return status;
}

/* Read an extended attribute value from an inode. */
int64_t extfs_xattr_get(extfs_handle_t *h, const char *name, void *value, size_t size)
{
    uint8_t     index;
    const char *suffix;
    size_t      suffix_len;
    int         status = extfs_xattr_parse_name(name, &index, &suffix, &suffix_len);
    if (status != EOK) return status;

    extfs_xattr_ctx_t ctx;
    status = extfs_xattr_ctx_load(h, &ctx);
    if (status != EOK) return status;

    int64_t result = -ENODATA;
    int     found  = extfs_xattr_find(&ctx, index, suffix, suffix_len);
    if (found >= 0) {
        extfs_xattr_kv_t *entry = &ctx.entries[found];
        if (size == 0) {
            result = (int64_t)entry->value_size;
        } else if (!value) {
            result = -EFAULT;
        } else if (size < entry->value_size) {
            result = -ERANGE;
        } else {
            if (entry->value_size) memcpy(value, entry->value, entry->value_size);
            result = (int64_t)entry->value_size;
        }
    }
    extfs_xattr_ctx_free(&ctx);
    return result;
}

/* List the extended attribute names stored on an inode. */
int64_t extfs_xattr_list(extfs_handle_t *h, char *list, size_t size)
{
    extfs_xattr_ctx_t ctx;
    int               status = extfs_xattr_ctx_load(h, &ctx);
    if (status != EOK) return status;

    int64_t total = 0;
    for (int i = 0; i < ctx.count; i++) {
        size_t prefix_len = 0;
        if (extfs_xattr_index_prefix(ctx.entries[i].index, &prefix_len)) total += (int64_t)prefix_len + ctx.entries[i].name_len + 1;
    }
    if (size == 0 || total == 0) {
        extfs_xattr_ctx_free(&ctx);
        return total;
    }
    if (!list) {
        extfs_xattr_ctx_free(&ctx);
        return -EFAULT;
    }
    if (size < (size_t)total) {
        extfs_xattr_ctx_free(&ctx);
        return -ERANGE;
    }

    char *out = list;
    for (int i = 0; i < ctx.count; i++) {
        size_t      prefix_len = 0;
        const char *prefix     = extfs_xattr_index_prefix(ctx.entries[i].index, &prefix_len);
        if (!prefix) continue;
        memcpy(out, prefix, prefix_len);
        out += prefix_len;
        memcpy(out, ctx.entries[i].name, ctx.entries[i].name_len);
        out += ctx.entries[i].name_len;
        *out++ = '\0';
    }
    extfs_xattr_ctx_free(&ctx);
    return total;
}

/* Set or replace an extended attribute on an inode. */
int extfs_xattr_set(extfs_handle_t *h, const char *name, const void *value, size_t size, int flags)
{
    if (!h || !h->sb) return -EINVAL;
    if (h->sb->read_only) return -EROFS;
    uint8_t     index;
    const char *suffix;
    size_t      suffix_len;
    int         status = extfs_xattr_parse_name(name, &index, &suffix, &suffix_len);
    if (status != EOK) return status;

    extfs_xattr_ctx_t ctx;
    status = extfs_xattr_ctx_load(h, &ctx);
    if (status != EOK) return status;

    int found = extfs_xattr_find(&ctx, index, suffix, suffix_len);
    if (found >= 0 && (flags & 1)) {
        status = -EEXIST;
        goto out;
    }
    if (found < 0 && (flags & 2)) {
        status = -ENODATA;
        goto out;
    }
    if (found >= 0) {
        ctx.entries[found].value      = value;
        ctx.entries[found].value_size = (uint32_t)size;
    } else {
        if (ctx.count >= ctx.capacity) {
            status = -ENOSPC;
            goto out;
        }
        ctx.entries[ctx.count].index      = index;
        ctx.entries[ctx.count].name_len   = (uint8_t)suffix_len;
        ctx.entries[ctx.count].value      = value;
        ctx.entries[ctx.count].value_size = (uint32_t)size;
        memcpy(ctx.entries[ctx.count].name, suffix, suffix_len);
        ctx.entries[ctx.count].name[suffix_len] = '\0';
        ctx.count++;
    }
    status = extfs_xattr_persist(&ctx, ctx.entries, ctx.count);
out:
    extfs_xattr_ctx_free(&ctx);
    return status;
}

/* Remove an extended attribute from an inode. */
int extfs_xattr_remove(extfs_handle_t *h, const char *name)
{
    if (!h || !h->sb) return -EINVAL;
    if (h->sb->read_only) return -EROFS;
    uint8_t     index;
    const char *suffix;
    size_t      suffix_len;
    int         status = extfs_xattr_parse_name(name, &index, &suffix, &suffix_len);
    if (status != EOK) return status;

    extfs_xattr_ctx_t ctx;
    status = extfs_xattr_ctx_load(h, &ctx);
    if (status != EOK) return status;

    int found = extfs_xattr_find(&ctx, index, suffix, suffix_len);
    if (found < 0) {
        status = -ENODATA;
        goto out;
    }
    for (int i = found; i + 1 < ctx.count; i++) ctx.entries[i] = ctx.entries[i + 1];
    ctx.count--;
    status = extfs_xattr_persist(&ctx, ctx.entries, ctx.count);
out:
    extfs_xattr_ctx_free(&ctx);
    return status;
}

/* Clear the in-inode attribute area before an inode is freed and reused. */
int extfs_xattr_clear_ibody(extfs_sb_info_t *sb, uint32_t ino)
{
    if (!sb || sb->inode_size <= EXT2_GOOD_OLD_INODE_SIZE) return EOK;
    uint8_t *inode = malloc(sb->inode_size);

    if (!inode) return -ENOMEM;
    int status = extfs_read_inode_bytes(sb, ino, inode);
    if (status == EOK) {
        uint32_t hdr_off, body_off, body_space;
        extfs_xattr_ibody_region(sb, inode, &hdr_off, &body_off, &body_space);
        if (hdr_off) {
            uint8_t *zero = calloc(1, sb->inode_size - hdr_off);
            if (!zero) {
                free(inode);
                return -ENOMEM;
            }
            int dirty = memcmp(inode + hdr_off, zero, sb->inode_size - hdr_off) != 0;
            free(zero);
            if (dirty) {
                memset(inode + hdr_off, 0, sb->inode_size - hdr_off);
                status = extfs_write_inode_bytes(sb, ino, inode);
            }
        }
    }
    free(inode);
    return status;
}

#endif
