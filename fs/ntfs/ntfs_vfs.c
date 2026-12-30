/*
 *
 *      ntfs_vfs.c
 *      New Technology File System - VFS integration
 *
 *      2026/7/26 By MicroFish & JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/core/fs_txn.h>
#include <fs/core/vfs_stub.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <fs/ntfs/ntfs.h>
#include <fs/ntfs/ntfs_index.h>
#include <fs/ntfs/ntfs_jnl.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/bitops.h>
#include <libs/util/byteorder.h>
#include <mem/heap.h>
#include <process/process.h>

#if CONFIG_NTFS_FS

/* Parse an unsigned option value with the given base. */
static int ntfs_parse_value(const char *p, const char *end, unsigned base, uint32_t *out)
{
    uint32_t value = 0;

    if (p == end) return -EINVAL;
    while (p < end) {
        if (*p < '0' || *p > '9') return -EINVAL;
        unsigned digit = (unsigned)(*p++ - '0');
        if (digit >= base || value > (UINT32_MAX - digit) / base) return -EINVAL;
        value = (value * base) + digit;
    }
    *out = value;
    return EOK;
}

/* Initialize NTFS defaults from the mounting process, as Linux does. */
static void ntfs_default_options(ntfs_mount_opts_t *opts)
{
    process_t *proc = process_current();
    opts->uid       = proc ? proc->uid : 0;
    opts->gid       = proc ? proc->gid : 0;
    opts->fmask     = proc ? (uint16_t)(proc->umask & 0777U) : 0;
    opts->dmask     = opts->fmask;
    opts->quiet     = 0;
}

/* Parse Linux NTFS mount options. */
static int ntfs_parse_options(const char *data, ntfs_mount_opts_t *opts)
{
    if (!opts) return -EINVAL;
    ntfs_default_options(opts);

    while (data && *data) {
        const char *p   = data;
        const char *end = strchr(p, ',');
        data            = end ? end + 1 : NULL;
        if (!end) end = p + strlen(p);
        if (p == end) continue;
        if ((size_t)(end - p) == 5 && !strncmp(p, "quiet", 5)) {
            opts->quiet = 1;
            continue;
        }

        const char *eq = memchr(p, '=', end - p);
        if (!eq) return -EINVAL;
        size_t   len   = (size_t)(eq - p);
        uint32_t value = 0;
        if (len == 3 && !strncmp(p, "uid", 3)) {
            if (ntfs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            opts->uid = value;
        } else if (len == 3 && !strncmp(p, "gid", 3)) {
            if (ntfs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            opts->gid = value;
        } else if (len == 5 && !strncmp(p, "umask", 5)) {
            if (ntfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->fmask = (uint16_t)value;
            opts->dmask = (uint16_t)value;
        } else if (len == 5 && !strncmp(p, "fmask", 5)) {
            if (ntfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->fmask = (uint16_t)value;
        } else if (len == 5 && !strncmp(p, "dmask", 5)) {
            if (ntfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->dmask = (uint16_t)value;
        } else {
            return -EINVAL;
        }
    }
    return EOK;
}

/* Apply mount-derived ownership and permissions to a node. */
static void ntfs_apply_attrs(ntfs_handle_t *h, vfs_node_t node)
{
    if (!h || !node || !h->mnt) return;
    ntfs_mount_opts_t *opts   = &h->mnt->opts;
    int                is_dir = (node->type & file_dir) || h->is_dir;
    uint16_t           mask   = is_dir ? opts->dmask : opts->fmask;
    uint16_t           mode   = (uint16_t)(0777U & ~mask);

    node->mode        = mode;
    node->permissions = mode;
    node->owner       = opts->uid;
    node->group       = opts->gid;
}

/* Reapply mount-derived attributes to a cached subtree. */
static void ntfs_reapply_attrs(vfs_node_t node)
{
    if (!node) return;
    ntfs_handle_t *h = node->handle;
    if (h) ntfs_apply_attrs(h, node);
    for (clist_t link = node->child; link; link = link->next) ntfs_reapply_attrs(link->data);
}

/* Report allocated 512-byte blocks; resident data lives in the MFT record. */
static uint64_t ntfs_handle_blocks(const ntfs_handle_t *h)
{
    if (!h || h->is_resident) return 0;
    return h->alloc_size / 512;
}

/* Materialize one directory index entry as a VFS child node. */
static void add_dir_entry(vfs_node_t parent, ntfs_mount_t *mnt, uint8_t *entry, uint32_t entry_len)
{
    uint64_t mft_ref = load_le64(entry);

    /* validate FILE_NAME attr fits inside the entry */
    if (entry_len < 0x52) return; // need at least: entry_hdr(0x10) + fname_hdr(0x42)
    fname_attr_t *fna      = (fname_attr_t *)(entry + 0x10);
    uint32_t      fn_bytes = (uint32_t)fna->name_len * 2;
    if (fn_bytes > 510 || (uint32_t)0x52 + fn_bytes > entry_len) return; // filename overflow

    uint16_t *fname16 = ntfs_utf16_from(entry, 0x52, fna->name_len);
    if (!fname16) return;
    char *fname8 = ntfs_utf8_from_utf16(fname16, fna->name_len);
    if (!fname8) {
        free(fname16);
        return;
    }

    if (!strcmp(fname8, ".") || !strcmp(fname8, "..")) {
        free(fname8);
        free(fname16);
        return;
    }
    if (vfs_do_search(parent, fname8)) {
        free(fname8);
        free(fname16);
        return;
    }

    ntfs_handle_t *ch = calloc(1, sizeof(ntfs_handle_t));
    if (!ch) {
        free(fname8);
        free(fname16);
        return;
    }
    ch->mnt           = mnt;
    ch->mft_no        = mft_ref & 0x0000FFFFFFFFFFFFULL;
    ch->parent_mft_no = load_le64((uint8_t *)&fna->parent_dir) & 0x0000FFFFFFFFFFFFULL;
    ch->name          = fname16;
    ch->name_length   = fna->name_len;
    ch->is_dir        = (load_le32((uint8_t *)&fna->fa) & (FILE_NAME_I30 | 0x10)) ? 1 : 0;
    ch->file_size     = load_le64((uint8_t *)&fna->data_size);
    ch->alloc_size    = load_le64((uint8_t *)&fna->alloc_size);
    ch->file_attr     = load_le32((uint8_t *)&fna->fa);

    vfs_node_t child = vfs_node_alloc(parent, fname8);
    free(fname8);
    if (child) {
        child->handle = ch;
        if (ch->is_dir) {
            child->type = file_dir;
        } else if (load_le32((uint8_t *)&fna->rp_tag) == IO_REPARSE_TAG_SYMLINK) {
            child->type = file_symlink;
        } else {
            child->type = file_none;
        }
        child->size   = ch->file_size;
        child->blocks = ch->alloc_size / 512;
        ntfs_apply_attrs(ch, child);

        /*
         * Loaded nodes must use the same synchronous unlink path as newly
         * created nodes so namespace/metadata failures reach the caller.
         */
        child->flags |= VFS_NODE_DELETE_SYNC;
    } else {
        free(ch->name);
        free(ch);
    }
}

/* Decode all timestamps from a standard-information attribute. */
static void ntfs_parse_standard_times(ntfs_handle_t *h, const attr_rec_t *attribute, uint32_t length)
{
    uint16_t value_offset;
    uint32_t value_length;

    if (!h || !attribute || attribute->non_resident || attribute->name_length) return;
    value_offset = load_le16((const uint8_t *)&attribute->d.res.value_offset);
    value_length = load_le32((const uint8_t *)&attribute->d.res.value_length);
    if (value_offset > length || length - value_offset < 32 || value_length < 32) return;

    const uint8_t *value = (const uint8_t *)attribute + value_offset;
    ntfs_filetime_to_unix(load_le64(value + 0), &h->birthtime, &h->birthtime_ns);
    ntfs_filetime_to_unix(load_le64(value + 8), &h->writetime, &h->writetime_ns);
    ntfs_filetime_to_unix(load_le64(value + 16), &h->createtime, &h->createtime_ns);
    ntfs_filetime_to_unix(load_le64(value + 24), &h->readtime, &h->readtime_ns);
}

/* Apply the handle's timestamps to a VFS node when present. */
static void ntfs_apply_times(ntfs_handle_t *h, vfs_node_t node)
{
    if (!h || !node) return;
    node->birthtime_valid = h->birthtime > 0;
    if (node->birthtime_valid) {
        node->birthtime    = h->birthtime;
        node->birthtime_ns = h->birthtime_ns;
    } else {
        node->birthtime    = 0;
        node->birthtime_ns = 0;
    }
    if (h->writetime > 0) {
        node->writetime    = h->writetime;
        node->writetime_ns = h->writetime_ns;
    }
    if (h->createtime > 0) {
        node->createtime    = h->createtime;
        node->createtime_ns = h->createtime_ns;
    }
    if (h->readtime > 0) {
        node->readtime    = h->readtime;
        node->readtime_ns = h->readtime_ns;
    }
}

/* Materialize a directory's index entries as VFS children. */
static int ntfs_load_directory(ntfs_handle_t *h, vfs_node_t node)
{
    ntfs_mount_t      *mnt        = h->mnt;
    ntfs_index_item_t *items      = NULL;
    uint32_t           item_count = 0;
    uint8_t           *mft        = malloc(mnt->mft_size);
    int                status;
    if (!mft) return -ENOMEM;
    if (ntfs_mft_read(mnt, h->mft_no, mft) < 0) {
        free(mft);
        return -EIO;
    }

    mft_rec_t *mr = (mft_rec_t *)mft;
    if (mr->magic != MFT_MAGIC) {
        free(mft);
        return -EIO;
    }
    h->nlink         = load_le16((uint8_t *)&mr->link_count);
    h->birthtime     = 0;
    h->birthtime_ns  = 0;
    h->readtime      = 0;
    h->readtime_ns   = 0;
    h->writetime     = 0;
    h->writetime_ns  = 0;
    h->createtime    = 0;
    h->createtime_ns = 0;
    h->alloc_size    = 0;

    uint32_t off = load_le16((uint8_t *)&mr->attrs);
    while (off + 16 <= mnt->mft_size) {
        attr_rec_t *a  = (attr_rec_t *)(mft + off);
        uint32_t    at = load_le32((uint8_t *)&a->type);
        uint32_t    al = load_le32((uint8_t *)&a->length);
        if (at == AT_END || al < 16 || off + al > mnt->mft_size) break;

        if (at == AT_INDEX_ALLOCATION && a->non_resident) h->alloc_size += load_le64((uint8_t *)&a->d.nres.alloc_size);
        if (at == AT_STANDARD_INFORMATION && !a->non_resident) {
            ntfs_parse_standard_times(h, a, al);
            uint32_t voff = load_le16((uint8_t *)&a->d.res.value_offset);
            if (off + voff + 36 <= mnt->mft_size) h->file_attr = load_le32(mft + off + voff + 32);
        }
        if (at == AT_DATA && a->name_length == 0) {
            uint16_t aflags = load_le16((uint8_t *)&a->flags);
            if (aflags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED)) {
                h->file_size   = 0;
                h->is_resident = 0;
            } else if (a->non_resident) {
                h->file_size = load_le64((uint8_t *)&a->d.nres.data_size);
                uint32_t mp  = load_le16((uint8_t *)&a->d.nres.mapping_pairs_off);
                if (mp < al) {
                    h->runlist_sz = al - mp;
                    free(h->runlist_buf);
                    h->runlist_buf = malloc(h->runlist_sz);
                    if (h->runlist_buf) {
                        memcpy(h->runlist_buf, mft + off + mp, h->runlist_sz);
                    } else {
                        plogk("ntfs: runlist malloc %u failed for mft %llu\n", h->runlist_sz, h->mft_no);
                        h->runlist_sz = 0;
                    }
                }
                h->is_resident = 0;
            } else {
                h->file_size  = load_le32((uint8_t *)&a->d.res.value_length);
                uint16_t voff = load_le16((uint8_t *)&a->d.res.value_offset);
                if (voff + h->file_size <= al && h->file_size > 0) {
                    h->runlist_sz = (uint32_t)h->file_size;
                    free(h->runlist_buf);
                    h->runlist_buf = malloc(h->runlist_sz);
                    if (h->runlist_buf) {
                        memcpy(h->runlist_buf, mft + off + voff, h->runlist_sz);
                    } else {
                        plogk("ntfs: resident data malloc %u failed for mft %llu\n", h->runlist_sz, h->mft_no);
                        h->runlist_sz = 0;
                        h->file_size  = 0;
                    }
                }
                h->is_resident = 1;
            }
        }
        off += al;
    }

    /*
     * Use the same validated collector as namespace mutation.  The previous
     * ad-hoc root/allocation parser could silently omit valid leaf entries,
     * leaving files present on disk but absent from the VFS child cache.
     */
    status = ntfs_directory_index_collect(mnt, mft, &items, &item_count, NULL);
    if (status < 0) {
        free(mft);
        return status;
    }
    for (uint32_t index = 0; index < item_count; index++) add_dir_entry(node, mnt, items[index].entry, items[index].length);
    ntfs_index_items_free(items, item_count);

    free(mft);
    h->dir_loaded = 1;
    node->visited = 1;
    node->blocks  = ntfs_handle_blocks(h);
    return 0;
}

/* Load a file's data runlist (or resident data) into the handle. */
static int ntfs_load_file_runlist(ntfs_handle_t *h, vfs_node_t node)
{
    ntfs_mount_t *mnt = h->mnt;
    uint8_t      *mft = malloc(mnt->mft_size);
    if (!mft) return -ENOMEM;
    if (ntfs_mft_read(mnt, h->mft_no, mft) < 0) {
        free(mft);
        return -EIO;
    }

    mft_rec_t *mr = (mft_rec_t *)mft;
    if (mr->magic != MFT_MAGIC) {
        free(mft);
        return -EIO;
    }
    h->nlink = load_le16((uint8_t *)&mr->link_count);

    /* Reload every access so writes through another hard-link handle stay visible. */
    free(h->runlist_buf);
    h->runlist_buf   = NULL;
    h->runlist_sz    = 0;
    h->file_size     = 0;
    h->alloc_size    = 0;
    h->is_resident   = 0;
    h->birthtime     = 0;
    h->birthtime_ns  = 0;
    h->readtime      = 0;
    h->readtime_ns   = 0;
    h->writetime     = 0;
    h->writetime_ns  = 0;
    h->createtime    = 0;
    h->createtime_ns = 0;

    if (node) node->size = 0;

    uint32_t off = load_le16((uint8_t *)&mr->attrs);
    while (off + 16 <= mnt->mft_size) {
        attr_rec_t *a  = (attr_rec_t *)(mft + off);
        uint32_t    at = load_le32((uint8_t *)&a->type);
        uint32_t    al = load_le32((uint8_t *)&a->length);
        if (at == AT_END || al < 16 || off + al > mnt->mft_size) break;
        if (at == AT_STANDARD_INFORMATION) ntfs_parse_standard_times(h, a, al);
        if (at == AT_DATA && a->name_length == 0) {
            uint16_t aflags = load_le16((uint8_t *)&a->flags);
            if (aflags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED)) {
                /* compressed/encrypted: refuse to return garbage */
                h->file_size = 0;
                if (node) node->size = 0;
                break;
            }
            if (a->non_resident) {
                h->file_size  = load_le64((uint8_t *)&a->d.nres.data_size);
                h->alloc_size = load_le64((uint8_t *)&a->d.nres.alloc_size);
                if (node) node->size = h->file_size;
                uint32_t mp = load_le16((uint8_t *)&a->d.nres.mapping_pairs_off);
                if (mp < al) {
                    h->runlist_sz  = al - mp;
                    h->runlist_buf = malloc(h->runlist_sz);
                    if (h->runlist_buf) {
                        memcpy(h->runlist_buf, mft + off + mp, h->runlist_sz);
                    } else {
                        plogk("ntfs: runlist malloc %u failed for file mft %llu\n", h->runlist_sz, h->mft_no);
                        h->runlist_sz = 0;
                    }
                }
                h->is_resident = 0;
            } else {
                h->file_size = load_le32((uint8_t *)&a->d.res.value_length);
                if (node) node->size = h->file_size;
                uint16_t voff = load_le16((uint8_t *)&a->d.res.value_offset);
                if (voff + h->file_size <= al && h->file_size > 0) {
                    h->runlist_sz  = (uint32_t)h->file_size;
                    h->runlist_buf = malloc(h->runlist_sz);
                    if (h->runlist_buf) {
                        memcpy(h->runlist_buf, mft + off + voff, h->runlist_sz);
                    } else {
                        plogk("ntfs: resident malloc %u failed for file mft %llu\n", h->runlist_sz, h->mft_no);
                        h->runlist_sz = 0;
                        h->file_size  = 0;
                        if (node) node->size = 0;
                    }
                }
                h->is_resident = 1;
            }
        }
        off += al;
    }

    free(mft);
    if (node) node->blocks = ntfs_handle_blocks(h);
    return 0;
}

/* Check the on-disk root before journal replay can modify a Windows hibernation volume. */
static int ntfs_check_hibernation(ntfs_mount_t *mnt)
{
    static const uint16_t hiberfile[] = {'H', 'I', 'B', 'E', 'R', 'F', 'I', 'L', '.', 'S', 'Y', 'S'};
    ntfs_index_item_t    *items       = NULL;
    uint32_t              count       = 0;
    uint8_t              *record      = malloc(mnt->mft_size);
    if (!record) return -ENOMEM;

    int status = ntfs_mft_read(mnt, 5, record);
    if (!status && load_le32(record) != MFT_MAGIC) status = -EIO;
    if (!status) status = ntfs_directory_index_collect(mnt, record, &items, &count, NULL);
    free(record);
    if (status < 0) return status;

    for (uint32_t i = 0; i < count; i++) {
        const fname_attr_t *key = (const fname_attr_t *)(items[i].entry + 16);
        uint16_t            name[sizeof(hiberfile) / sizeof(hiberfile[0])];
        if (key->name_len != sizeof(name) / sizeof(name[0])) continue;
        for (uint32_t k = 0; k < key->name_len; k++) name[k] = load_le16((const uint8_t *)key->name + (k * sizeof(uint16_t)));
        if (!ntfs_utf16_compare(mnt, name, key->name_len, hiberfile, key->name_len)) {
            status = -EROFS;
            break;
        }
    }
    ntfs_index_items_free(items, count);
    return status;
}

/* Mount an NTFS volume from its boot sector and MFT. */
static int ntfs_vfs_mount_impl(const char *src, vfs_node_t node, const char *options, int remount)
{
    int               status;
    bool              device_retained = false;
    ntfs_mount_opts_t opts;

    if (remount) {
        if (!node || !node->handle) return -EINVAL;
        ntfs_handle_t *h = node->handle;
        if (!h->mnt) return -EINVAL;
        status = ntfs_parse_options(options, &opts);
        if (status != EOK) return status;
        h->mnt->opts = opts;
        ntfs_reapply_attrs(node);
        return EOK;
    }
    if (!src || !node) return -EINVAL;
    status = ntfs_parse_options(options, &opts);
    if (status != EOK) return status;

    blockdev_device_t dev;
    status = devtmpfs_open_block_device(src, &dev);
    if (status == EOK) {
        device_retained = true;
    } else if (status == -ENOENT) {
        status = blockdev_open_name(src, &dev);
    }
    if (status != EOK) return status == -ENOENT ? -ENODEV : status;

    uint8_t boot[512];
    if (blockdev_read_bytes(&dev, 0, boot, 512) < 0) {
        if (device_retained) blockdev_release(&dev);
        return -EIO;
    }

    ntfs_boot_sector_t *bs = (ntfs_boot_sector_t *)boot;
    if (load_le64((uint8_t *)&bs->oem_id) != magicNTFS) {
        if (device_retained) blockdev_release(&dev);
        return -EINVAL;
    }

    uint16_t bps = load_le16((uint8_t *)&bs->bpb.bytes_per_sector);
    if (bps < 512 || bps > 4096 || (bps & (bps - 1))) {
        if (device_retained) blockdev_release(&dev);
        return -EINVAL;
    }

    int8_t   spc = bs->bpb.sectors_per_cluster;
    uint32_t sec_per_cluster;
    if ((uint8_t)spc >= 0xf4) {
        sec_per_cluster = 1U << -spc;
    } else {
        sec_per_cluster = (uint32_t)(uint8_t)spc;
    }
    if (!sec_per_cluster || (sec_per_cluster & (sec_per_cluster - 1))) {
        if (device_retained) blockdev_release(&dev);
        return -EINVAL;
    }

    ntfs_mount_t *mnt = calloc(1, sizeof(ntfs_mount_t));
    if (!mnt) {
        if (device_retained) blockdev_release(&dev);
        return -ENOMEM;
    }
    memcpy(&mnt->dev, &dev, sizeof(dev));

    mnt->opts         = opts;
    mnt->sector_size  = bps;
    mnt->cluster_size = bps * sec_per_cluster;
    mnt->cluster_bits = ctz32(mnt->cluster_size);
    mnt->cluster_mask = mnt->cluster_size - 1;

    int8_t cmr    = bs->clusters_per_mft_record;
    mnt->mft_size = cmr > 0 ? mnt->cluster_size << (ffs32((uint32_t)cmr) - 1) : (1U << -cmr);
    if (mnt->mft_size < 256 || mnt->mft_size > 65536) {
        if (device_retained) blockdev_release(&dev);
        free(mnt);
        return -EINVAL;
    }
    mnt->mft_bits = ctz32(mnt->mft_size);

    int8_t cir     = bs->clusters_per_index_record;
    mnt->indx_size = cir > 0 ? mnt->cluster_size << (ffs32((uint32_t)cir) - 1) : (1U << -cir);
    if (mnt->indx_size < 512 || mnt->indx_size > 65536) {
        if (device_retained) blockdev_release(&dev);
        free(mnt);
        return -EINVAL;
    }

    mnt->mft_lcn     = load_le64((uint8_t *)&bs->mft_lcn);
    mnt->mftmirr_lcn = load_le64((uint8_t *)&bs->mftmirr_lcn);
    mnt->nr_clusters = load_le64((uint8_t *)&bs->number_of_sectors) >> (ctz32(sec_per_cluster));
    if (mnt->mft_lcn >= mnt->nr_clusters || mnt->mftmirr_lcn >= mnt->nr_clusters) {
        if (device_retained) blockdev_release(&dev);
        free(mnt);
        return -EINVAL;
    }

    /* blocks per cluster for index allocation VCN -> LCN mapping */
    mnt->indx_vcn_per_cluster = mnt->cluster_size / mnt->indx_size;
    if (mnt->indx_vcn_per_cluster == 0) mnt->indx_vcn_per_cluster = 1;

    status = fs_txn_log_init(&mnt->transaction_log, &mnt->dev, mnt->dev.sector_size, NULL, NULL);
    if (device_retained) blockdev_release(&dev);
    if (status != EOK) {
        free(mnt);
        return status;
    }
    mnt->transaction_log_initialized = 1;

    /* Leave the backend unbound if the root cannot be checked safely. */
    if (!mnt->dev.read_only && ntfs_check_hibernation(mnt) == EOK) {
        ntfs_journal_t *journal = NULL;
        int             jstatus = ntfs_jnl_open(mnt, &journal);
        if (jstatus == EOK && journal) {
            mnt->journal                         = journal;
            mnt->transaction_log.ops             = ntfs_jnl_backend_ops();
            mnt->transaction_log.backend_context = journal;
        } else {
            plogk("ntfs: Drive %u: no usable $LogFile journal (%d); mounting read-only.\n", mnt->dev.drive, jstatus);
        }
    }

    status = fs_txn_recover(&mnt->transaction_log);
    if (status == -EOPNOTSUPP) {
        plogk("ntfs: Unsupported log recovery, mounting read-only.\n");
        ntfs_jnl_close(mnt->journal);
        mnt->journal                         = NULL;
        mnt->transaction_log.ops             = NULL;
        mnt->transaction_log.backend_context = NULL;
    } else if (status != EOK) {
        free(mnt->mft_runlist);
        if (mnt->journal) ntfs_jnl_close(mnt->journal);
        fs_txn_log_destroy(&mnt->transaction_log);
        free(mnt);
        return status;
    }
    if (ntfs_load_upcase(mnt) != EOK) plogk("ntfs: $UpCase unavailable; using ASCII case folding.\n");

    ntfs_handle_t *root_h = calloc(1, sizeof(ntfs_handle_t));
    if (!root_h) {
        free(mnt->upcase);
        free(mnt->bitmap_runlist);
        free(mnt->mft_runlist);
        if (mnt->journal) ntfs_jnl_close(mnt->journal);
        fs_txn_log_destroy(&mnt->transaction_log);
        free(mnt);
        return -ENOMEM;
    }
    root_h->mnt    = mnt;
    root_h->mft_no = 5;
    root_h->is_dir = 1;

    node->type   = file_dir;
    node->blksz  = mnt->cluster_size;
    node->handle = root_h;

    if (ntfs_load_directory(root_h, node) < 0) {
        node->handle = NULL;
        free(root_h);
        free(mnt->upcase);
        free(mnt->bitmap_runlist);
        free(mnt->mft_runlist);
        if (mnt->journal) ntfs_jnl_close(mnt->journal);
        fs_txn_log_destroy(&mnt->transaction_log);
        free(mnt);
        return -EIO;
    }

    /* Recovery may have changed the root directory. */
    if (vfs_do_search(node, "hiberfil.sys") || ntfs_prepare_write(mnt) < 0) plogk("ntfs: Volume mounted with write path disabled.\n");
    ntfs_apply_times(root_h, node);
    ntfs_apply_attrs(root_h, node);
    return 0;
}

/* Mount an NTFS volume with default options. */
static int ntfs_vfs_mount(const char *src, vfs_node_t node)
{
    return ntfs_vfs_mount_impl(src, node, NULL, 0);
}

/* Parse NTFS mount options and remount the volume. */
static int ntfs_vfs_mount_options(vfs_node_t node, const char *src, const char *options, bool remount)
{
    return ntfs_vfs_mount_impl(src, node, options, remount);
}

/* Unmount and release the NTFS mount. */
static void ntfs_vfs_unmount(void *root)
{
    ntfs_handle_t *h = root;
    if (!h) return;
    free(h->runlist_buf);
    if (h->mnt->journal) ntfs_jnl_close(h->mnt->journal);
    free(h->mnt->upcase);
    free(h->mnt->bitmap_runlist);
    free(h->mnt->mft_runlist);
    if (h->mnt->transaction_log_initialized) fs_txn_log_destroy(&h->mnt->transaction_log);
    free(h->mnt);
    free(h);
}

/* Lazily load a node's runlist or directory children. */
static void ntfs_vfs_open(void *parent, const char *name, vfs_node_t node)
{
    (void)parent;
    (void)name;
    if (!node || !node->handle) return;
    ntfs_handle_t *h = node->handle;

    if (!h->is_dir && !h->runlist_buf) ntfs_load_file_runlist(h, node);
    if (h->is_dir && !h->dir_loaded) ntfs_load_directory(h, node);
}

/* Read from a file, handling resident data and runlist extents. */
static size_t ntfs_vfs_read(void *file, void *addr, size_t offset, size_t size)
{
    ntfs_handle_t *h = file;
    if (!h || !addr || h->is_dir || !h->runlist_buf) return 0;
    if (h->is_resident) {
        if (offset >= h->file_size) return 0;
        size_t avail = (size_t)(h->file_size - offset);
        if (size > avail) size = avail;
        memcpy(addr, h->runlist_buf + offset, size);
        return size;
    }
    int r = ntfs_read_by_runlist(h->mnt, h->runlist_buf, h->runlist_sz, offset, addr, size, h->file_size);
    return r > 0 ? (size_t)r : 0;
}

/* Write to a file without the transaction wrapper. */
static int64_t ntfs_vfs_write_locked(ntfs_handle_t *h, const void *addr, size_t offset, size_t size)
{
    uint8_t *mft;
    uint32_t attr_offset;
    int      status;

    if (!h || !h->mnt) return -EINVAL;
    if (!size) return 0;
    if (h->is_dir) return -EISDIR;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;
    if (!addr || offset > UINT64_MAX - size) return -EINVAL;

    mft = malloc(h->mnt->mft_size);
    if (!mft) return -ENOMEM;
    if (ntfs_mft_read(h->mnt, h->mft_no, mft) < 0 || load_le32(mft) != MFT_MAGIC) {
        plogk("ntfs: Drive %u: MFT read failed or bad magic for record %llu during write.\n", h->mnt->dev.drive, h->mft_no);
        free(mft);
        return -EIO;
    }

    attr_offset = load_le16(mft + 0x14);
    while (attr_offset + 24 <= h->mnt->mft_size) {
        attr_rec_t *attribute = (attr_rec_t *)(mft + attr_offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);

        if (type == AT_END) break;
        if (length < 24 || attr_offset + length > h->mnt->mft_size) {
            free(mft);
            return -EIO;
        }
        if (type == AT_ATTRIBUTE_LIST) {
            plogk("ntfs: Drive %u: write of record %llu with unsupported ATTRIBUTE_LIST.\n", h->mnt->dev.drive, h->mft_no);
            free(mft);
            return -EOPNOTSUPP;
        }
        if (type == AT_DATA && !attribute->name_length) {
            uint16_t flags     = load_le16((uint8_t *)&attribute->flags);
            uint64_t write_end = (uint64_t)offset + size;

            if (flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED | ATTR_IS_SPARSE)) {
                plogk("ntfs: Drive %u: write to record %llu with unsupported attribute flags 0x%04x\n", h->mnt->dev.drive, h->mft_no, flags);
                free(mft);
                return -EOPNOTSUPP;
            }

            if (attribute->non_resident) {
                uint16_t mapping_offset;
                uint64_t data_size;
                uint64_t initialized_size;
                int64_t  written;

                if (length < 64 || load_le64((uint8_t *)&attribute->d.nres.lowest_vcn) != 0) {
                    plogk("ntfs: Drive %u: corrupt non-resident attribute in record %llu (corrupt runlist)\n", h->mnt->dev.drive, h->mft_no);
                    free(mft);
                    return -EIO;
                }
                mapping_offset   = load_le16((uint8_t *)&attribute->d.nres.mapping_pairs_off);
                data_size        = load_le64((uint8_t *)&attribute->d.nres.data_size);
                initialized_size = load_le64((uint8_t *)&attribute->d.nres.init_size);
                if (mapping_offset < 64 || mapping_offset >= length || initialized_size > data_size) {
                    plogk("ntfs: Drive %u: invalid attribute layout in record %llu\n", h->mnt->dev.drive, h->mft_no);
                    free(mft);
                    return -EIO;
                }
                if (write_end > data_size) {
                    int64_t grown = ntfs_nonresident_grow(h, mft, attribute, length, mapping_offset, offset, addr, size, data_size, initialized_size);
                    free(mft);
                    return grown;
                }

                if (write_end > initialized_size && offset > initialized_size) {
                    status = ntfs_zero_by_runlist(h->mnt, (uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), initialized_size, offset - initialized_size, data_size);
                    if (status < 0) {
                        free(mft);
                        return status;
                    }
                }
                written = ntfs_write_by_runlist_direct(h->mnt, (uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), offset, addr, size, data_size);
                if (written != (int64_t)size) {
                    free(mft);
                    return written < 0 ? written : -EIO;
                }
                if (write_end > initialized_size) store_le64((uint8_t *)&attribute->d.nres.init_size, write_end);
                status = ntfs_record_touch(mft, h->mnt->mft_size, 1);
                if (status == EOK) status = ntfs_mft_write(h->mnt, h->mft_no, mft);
                free(mft);
                return status < 0 ? status : written;
            }
            uint16_t value_offset = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_length = load_le32((uint8_t *)&attribute->d.res.value_length);
            uint8_t *new_cache;

            if (value_offset > length || value_length > length - value_offset || write_end > UINT32_MAX) {
                free(mft);
                return -EIO;
            }
            if (write_end > length - value_offset) {
                int64_t converted = ntfs_resident_convert(h, mft, attribute, length, value_offset, value_length, offset, addr, size);
                free(mft);
                return converted;
            }

            if (write_end > value_length) {
                memset((uint8_t *)attribute + value_offset + value_length, 0, (size_t)write_end - value_length);
                value_length = (uint32_t)write_end;
                store_le32((uint8_t *)&attribute->d.res.value_length, value_length);
            }
            memcpy((uint8_t *)attribute + value_offset + offset, addr, size);

            new_cache = malloc(value_length);
            if (!new_cache) {
                free(mft);
                return -ENOMEM;
            }
            memcpy(new_cache, (uint8_t *)attribute + value_offset, value_length);
            status = ntfs_record_touch(mft, h->mnt->mft_size, 1);
            if (status == EOK) status = ntfs_mft_write(h->mnt, h->mft_no, mft);
            if (status < 0) {
                free(new_cache);
                free(mft);
                return status;
            }
            free(h->runlist_buf);
            h->runlist_buf = new_cache;
            h->runlist_sz  = value_length;
            h->file_size   = value_length;
            h->is_resident = 1;
            free(mft);
            return (int64_t)size;
        }
        attr_offset += length;
    }

    free(mft);
    return -EIO;
}

/* Resize a file without the transaction wrapper. */
static int ntfs_vfs_resize_locked(ntfs_handle_t *h, uint64_t size)
{
    uint8_t *mft;
    uint32_t attr_offset;

    if (!h || !h->mnt || h->is_dir) return h && h->is_dir ? -EISDIR : -EINVAL;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;
    if (size == h->file_size) return EOK;
    if (size > h->file_size) {
        uint8_t zero    = 0;
        int64_t written = ntfs_vfs_write_locked(h, &zero, size - 1, 1);
        if (written < 0) return (int)written;
        return written == 1 ? EOK : -EIO;
    }

    mft = malloc(h->mnt->mft_size);
    if (!mft) return -ENOMEM;
    if (ntfs_mft_read(h->mnt, h->mft_no, mft) < 0 || load_le32(mft) != MFT_MAGIC) {
        free(mft);
        return -EIO;
    }

    attr_offset = load_le16(mft + 0x14);
    while (attr_offset + 24 <= h->mnt->mft_size) {
        attr_rec_t *attribute = (attr_rec_t *)(mft + attr_offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        int         status    = -EIO;

        if (type == AT_END) break;
        if (length < 24 || attr_offset + length > h->mnt->mft_size || type == AT_ATTRIBUTE_LIST) break;
        if (type != AT_DATA || attribute->name_length) {
            attr_offset += length;
            continue;
        }
        if (load_le16((uint8_t *)&attribute->flags) & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED | ATTR_IS_SPARSE)) {
            free(mft);
            return -EOPNOTSUPP;
        }

        if (!attribute->non_resident) {
            uint16_t value_offset = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_length = load_le32((uint8_t *)&attribute->d.res.value_length);
            uint8_t *new_cache    = NULL;

            if (value_offset > length || value_length > length - value_offset || size > value_length) break;
            if (size) {
                new_cache = malloc((size_t)size);
                if (!new_cache) {
                    free(mft);
                    return -ENOMEM;
                }
                memcpy(new_cache, (uint8_t *)attribute + value_offset, (size_t)size);
            }
            memset((uint8_t *)attribute + value_offset + size, 0, value_length - (uint32_t)size);
            store_le32((uint8_t *)&attribute->d.res.value_length, (uint32_t)size);
            status = ntfs_record_touch(mft, h->mnt->mft_size, 1);
            if (status == EOK) status = ntfs_mft_write(h->mnt, h->mft_no, mft);
            if (status == EOK) {
                free(h->runlist_buf);
                h->runlist_buf = new_cache;
                h->runlist_sz  = (uint32_t)size;
                h->file_size   = size;
                h->is_resident = 1;
                new_cache      = NULL;
            }
            free(new_cache);
            free(mft);
            return status;
        }

        if (length < 64 || load_le64((uint8_t *)&attribute->d.nres.lowest_vcn) != 0) break;
        uint16_t mapping_offset = load_le16((uint8_t *)&attribute->d.nres.mapping_pairs_off);
        uint64_t data_size      = load_le64((uint8_t *)&attribute->d.nres.data_size);
        uint64_t allocated_size = load_le64((uint8_t *)&attribute->d.nres.alloc_size);
        uint64_t initialized    = load_le64((uint8_t *)&attribute->d.nres.init_size);
        if (mapping_offset < 64 || mapping_offset >= length || size > data_size || initialized > data_size || allocated_size % h->mnt->cluster_size) break;

        int64_t  vcn[256], lcn[256], run[256];
        int64_t  kept_lcn[256], kept_run[256], free_lcn[256], free_run[256];
        int      run_count       = ntfs_runlist_parse((uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), vcn, lcn, run, 256);
        uint64_t allocated_count = allocated_size >> h->mnt->cluster_bits;
        uint64_t required_count  = (size + h->mnt->cluster_size - 1) >> h->mnt->cluster_bits;
        int      kept_count = 0, free_count = 0;
        if (run_count <= 0 || (uint64_t)(vcn[run_count - 1] + run[run_count - 1]) != allocated_count) break;
        for (int index = 0; index < run_count; index++) {
            if (lcn[index] < 0 || run[index] <= 0) break;
            uint64_t keep = 0;
            if ((uint64_t)vcn[index] < required_count) {
                keep = required_count - (uint64_t)vcn[index];
                if (keep > (uint64_t)run[index]) keep = (uint64_t)run[index];
            }
            if (keep) {
                kept_lcn[kept_count] = lcn[index];
                kept_run[kept_count] = (int64_t)keep;
                kept_count++;
            }
            if (keep < (uint64_t)run[index]) {
                free_lcn[free_count] = lcn[index] + (int64_t)keep;
                free_run[free_count] = run[index] - (int64_t)keep;
                free_count++;
            }
        }
        if ((required_count && !kept_count) || free_count > 256) break;

        uint8_t *new_cache    = NULL;
        int      encoded_size = 0;
        if (required_count) {
            new_cache = calloc(1, length - mapping_offset);
            if (!new_cache) {
                free(mft);
                return -ENOMEM;
            }
            encoded_size = ntfs_runlist_encode(kept_lcn, kept_run, kept_count, new_cache, length - mapping_offset);
            if (encoded_size < 0) {
                free(new_cache);
                break;
            }
            uint64_t retained_size = required_count << h->mnt->cluster_bits;
            if (retained_size > size && ntfs_zero_by_runlist(h->mnt, (uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), size, retained_size - size, allocated_size) < 0) {
                free(new_cache);
                break;
            }
        }
        status = ntfs_bitmap_change_extents(h->mnt, free_lcn, free_run, free_count, 0);
        if (status != EOK) {
            free(new_cache);
            free(mft);
            return status;
        }

        if (!required_count) {
            uint32_t bytes_in_use = load_le32(mft + 0x18);
            uint16_t flags        = load_le16((uint8_t *)&attribute->flags);
            uint16_t instance     = load_le16((uint8_t *)&attribute->instance);
            if (bytes_in_use > h->mnt->mft_size || attr_offset + length > bytes_in_use) {
                status = -EIO;
            } else {
                memmove(mft + attr_offset + 24, mft + attr_offset + length, bytes_in_use - attr_offset - length);
                memset(mft + bytes_in_use - (length - 24), 0, length - 24);
                attribute = (attr_rec_t *)(mft + attr_offset);
                memset(attribute, 0, 24);
                store_le32((uint8_t *)&attribute->type, AT_DATA);
                store_le32((uint8_t *)&attribute->length, 24);
                store_le16((uint8_t *)&attribute->flags, flags);
                store_le16((uint8_t *)&attribute->instance, instance);
                store_le16((uint8_t *)&attribute->d.res.value_offset, 24);
                store_le32(mft + 0x18, bytes_in_use - length + 24);
                status = ntfs_record_touch(mft, h->mnt->mft_size, 1);
            }
        } else {
            memset((uint8_t *)attribute + mapping_offset, 0, length - mapping_offset);
            memcpy((uint8_t *)attribute + mapping_offset, new_cache, (size_t)encoded_size);
            store_le64((uint8_t *)&attribute->d.nres.highest_vcn, required_count - 1);
            store_le64((uint8_t *)&attribute->d.nres.alloc_size, required_count << h->mnt->cluster_bits);
            store_le64((uint8_t *)&attribute->d.nres.data_size, size);
            store_le64((uint8_t *)&attribute->d.nres.init_size, initialized > size ? size : initialized);
            status = ntfs_record_touch(mft, h->mnt->mft_size, 1);
        }
        if (status == EOK) status = ntfs_mft_write(h->mnt, h->mft_no, mft);
        if (status != EOK) {
            (void)ntfs_bitmap_change_extents(h->mnt, free_lcn, free_run, free_count, 1);
        } else {
            free(h->runlist_buf);
            h->runlist_buf = new_cache;
            h->runlist_sz  = required_count ? (uint32_t)encoded_size : 0;
            h->file_size   = size;
            h->alloc_size  = required_count << h->mnt->cluster_bits;
            h->is_resident = !required_count;
            new_cache      = NULL;
        }
        free(new_cache);
        free(mft);
        return status;
    }

    free(mft);
    return -EIO;
}

/* VFS write callback wrapped in a transaction. */
static size_t ntfs_vfs_write(void *file, const void *addr, size_t offset, size_t size)
{
    ntfs_handle_t *h = file;
    fs_txn_t       transaction;
    int64_t        written;
    uint64_t       credits;
    int            error;
    int            status;

    if (!h || !h->mnt) return 0;
    spin_lock(&h->mnt->write_lock);

    credits = (((uint64_t)size + h->mnt->dev.sector_size - 1) / h->mnt->dev.sector_size) + 8192;
    if (credits > UINT32_MAX) {
        spin_unlock(&h->mnt->write_lock);
        return (size_t)(int64_t)-EOVERFLOW;
    }
    status = ntfs_transaction_begin(h->mnt, &transaction, (uint32_t)credits);
    if (status != EOK) {
        spin_unlock(&h->mnt->write_lock);
        return (size_t)(int64_t)status;
    }
    uint64_t old_size = h->file_size;
    written           = ntfs_vfs_write_locked(h, addr, offset, size);
    if (written == (int64_t)size) {
        error = old_size == h->file_size ? EOK : ntfs_directory_index_resize(h);
    } else if (written < 0) {
        error = (int)written;
    } else {
        error = -EIO;
    }
    status = ntfs_transaction_finish(h->mnt, &transaction, error);
    if (status != EOK || error != EOK) {
        (void)ntfs_load_file_runlist(h, NULL);
        spin_unlock(&h->mnt->write_lock);
        return (size_t)(int64_t)(status != EOK ? status : error);
    }
    spin_unlock(&h->mnt->write_lock);
    return (size_t)written;
}

/* VFS resize callback wrapped in a transaction. */
static int ntfs_vfs_resize(void *file, uint64_t size)
{
    ntfs_handle_t *h = file;
    fs_txn_t       transaction;
    int            result;
    int            status;

    if (!h || !h->mnt) return -EINVAL;
    spin_lock(&h->mnt->write_lock);

    status = ntfs_transaction_begin(h->mnt, &transaction, 65536);
    if (status != EOK) {
        spin_unlock(&h->mnt->write_lock);
        return status;
    }
    uint64_t old_size = h->file_size;
    result            = ntfs_vfs_resize_locked(h, size);
    if (!result && old_size != h->file_size) result = ntfs_directory_index_resize(h);
    status = ntfs_transaction_finish(h->mnt, &transaction, result);
    if (result != EOK || status != EOK) {
        (void)ntfs_load_file_runlist(h, NULL);
        spin_unlock(&h->mnt->write_lock);
        return result != EOK ? result : status;
    }
    spin_unlock(&h->mnt->write_lock);
    return EOK;
}

/* Decode a symlink target from the record's reparse-point attribute. */
static long ntfs_symlink_target(ntfs_handle_t *handle, char *out, size_t cap)
{
    uint8_t *record;
    long     result = -EIO;

    if (!handle) return -EINVAL;
    record = malloc(handle->mnt->mft_size);

    if (!record) return -ENOMEM;
    if (ntfs_mft_read(handle->mnt, handle->mft_no, record) < 0) goto out;
    uint32_t offset = load_le16(record + 0x14);
    uint32_t used   = load_le32(record + 0x18);

    while (offset + 24 <= used) {
        attr_rec_t *attribute = (attr_rec_t *)(record + offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        if (type == AT_END) break;
        if (length < 24 || offset > used - length) break;
        if (type == AT_REPARSE_POINT && !attribute->non_resident && !attribute->name_length) {
            uint16_t value_offset = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_length = load_le32((uint8_t *)&attribute->d.res.value_length);
            if (value_offset > length || value_length < 20 || value_length > length - value_offset) break;
            uint8_t *value = (uint8_t *)attribute + value_offset;
            if (load_le32(value) != IO_REPARSE_TAG_SYMLINK || load_le16(value + 4) != value_length - 8) break;
            uint16_t substitute_offset = load_le16(value + 8);
            uint16_t substitute_length = load_le16(value + 10);
            if ((substitute_offset & 1) || (substitute_length & 1) || substitute_offset > value_length - 20 || substitute_length > value_length - 20 - substitute_offset) break;
            uint16_t *target = ntfs_utf16_from(value + 20, substitute_offset, substitute_length / 2);
            char     *utf8   = ntfs_utf8_from_utf16(target, substitute_length / 2);
            free(target);
            if (!utf8) break;
            size_t target_length = strlen(utf8);
            if (out && cap) {
                size_t copy = target_length < cap ? target_length : cap - 1;
                memcpy(out, utf8, copy);
                out[copy] = '\0';
            }
            free(utf8);
            result = (long)target_length;
            break;
        }
        offset += length;
    }
out:
    free(record);
    return result;
}

/* Read a symlink target from the record's reparse-point attribute. */
static size_t ntfs_vfs_readlink(vfs_node_t n, void *a, size_t o, size_t s)
{
    char   target[1024];
    long   length;
    size_t copied = 0;

    if (!n || !n->handle || !a || !s) return 0;
    length = ntfs_symlink_target(n->handle, target, sizeof(target));
    if (length <= 0) return 0;
    if (o < (size_t)length) {
        copied = (size_t)length - o;
        if (copied > s) copied = s;
        memcpy(a, target + o, copied);
    }
    return copied;
}

/* Reuse a freed FILE slot's sequence number so stale references cannot match its replacement. */
static int ntfs_free_slot_sequence(ntfs_mount_t *mnt, uint64_t number, uint8_t *record, uint16_t *seq)
{
    if (ntfs_read_by_runlist(mnt, mnt->mft_runlist, mnt->mft_runlist_size, number * mnt->mft_size, record, mnt->mft_size, mnt->mft_data_size) != (int)mnt->mft_size) return -EIO;
    *seq = 1;
    if (load_le32(record) != MFT_MAGIC) return 0;
    if (ntfs_record_unpack(mnt, record, mnt->mft_size) || (load_le16(record + 22) & 1)) return -EIO;
    if (load_le16(record + 16)) *seq = load_le16(record + 16);
    return 0;
}

/* Create a file or directory record and link it into the parent index. */
static int ntfs_namespace_create_locked(ntfs_handle_t *parent, const char *source_name, vfs_node_t node, int directory)
{
    ntfs_mount_t  *mnt;
    ntfs_handle_t *child         = NULL;
    uint8_t       *parent_record = NULL;
    uint8_t       *child_record  = NULL;
    uint16_t      *name          = NULL;
    uint8_t        name_length;
    uint64_t       record_number;
    uint64_t       parent_reference;
    uint64_t       child_reference;
    uint16_t       child_sequence = 1;
    int            status;

    if (!parent || !parent->mnt || !source_name || !node || !parent->is_dir) return -EINVAL;
    mnt = parent->mnt;
    if (!mnt->write_enabled || mnt->dev.read_only) return -EROFS;
    status = ntfs_name_from_utf8(source_name, &name, &name_length);
    if (status < 0) return status;
    parent_record = malloc(mnt->mft_size);
    child_record  = malloc(mnt->mft_size);
    child         = calloc(1, sizeof(*child));
    if (!parent_record || !child_record || !child) {
        status = -ENOMEM;
        goto out;
    }
    child->name = malloc((uint32_t)name_length * sizeof(uint16_t));
    if (!child->name) {
        status = -ENOMEM;
        goto out;
    }
    memcpy(child->name, name, (uint32_t)name_length * sizeof(uint16_t));

    if (ntfs_mft_read(mnt, parent->mft_no, parent_record) < 0 || load_le32(parent_record) != MFT_MAGIC || !(load_le16(parent_record + 0x16) & 2)) {
        status = -EIO;
        goto out;
    }
    status = ntfs_mft_bitmap_find_free(mnt, &record_number);
    if (status < 0) goto out;
    status = ntfs_free_slot_sequence(mnt, record_number, child_record, &child_sequence);
    if (status < 0) goto out;
    parent_reference = parent->mft_no | ((uint64_t)load_le16(parent_record + 0x10) << 48);
    child_reference  = record_number | ((uint64_t)child_sequence << 48);
    status           = ntfs_build_file_record(mnt, child_record, record_number, child_sequence, parent_reference, name, name_length, directory);
    if (status < 0) goto out;
    status = ntfs_mft_write(mnt, record_number, child_record);
    if (status < 0) goto out;
    status = ntfs_mft_bitmap_set(mnt, record_number, 1);
    if (status < 0) goto out;
    status = ntfs_directory_index_insert(mnt, parent_record, child_reference, parent_reference, name, name_length, directory ? FILE_NAME_I30 : 0x20, 0, 0);
    if (status < 0) {
        ntfs_mft_bitmap_set(mnt, record_number, 0);
        goto out;
    }
    status = ntfs_mft_write(mnt, parent->mft_no, parent_record);
    if (status < 0) {
        ntfs_directory_index_remove(mnt, parent_record, record_number, name, name_length);
        ntfs_index_reclaim_abort(mnt);
        ntfs_mft_bitmap_set(mnt, record_number, 0);
        goto out;
    }

    child->mnt           = mnt;
    child->mft_no        = record_number;
    child->parent_mft_no = parent->mft_no;
    child->name_length   = name_length;
    child->file_attr     = directory ? FILE_NAME_I30 : 0x20;
    child->is_dir        = directory;
    child->is_resident   = directory ? 0 : 1;
    child->nlink         = 1;
    node->handle         = child;
    node->inode          = record_number;
    node->nlink          = 1;
    node->size           = 0;
    node->blocks         = 0;
    node->blksz          = mnt->cluster_size;
    node->type           = directory ? file_dir : file_none;
    node->flags |= VFS_NODE_DELETE_SYNC;

    ntfs_apply_attrs(child, node);
    child  = NULL;
    status = 0;
out:
    if (child) free(child->name);
    free(child);
    free(child_record);
    free(parent_record);
    free(name);
    return status;
}

/* Create a namespace entry inside a transaction. */
static int ntfs_namespace_create(ntfs_handle_t *parent, const char *name, vfs_node_t node, int directory)
{
    int status;

    if (!parent || !parent->mnt) return -EINVAL;
    fs_txn_t transaction;
    spin_lock(&parent->mnt->write_lock);

    status = ntfs_transaction_begin(parent->mnt, &transaction, 65536);
    if (status != EOK) {
        spin_unlock(&parent->mnt->write_lock);
        return status;
    }
    status = ntfs_namespace_create_locked(parent, name, node, directory);
    status = ntfs_transaction_finish(parent->mnt, &transaction, status);
    spin_unlock(&parent->mnt->write_lock);
    return status;
}

/* Add a second file-name attribute and index entry for an inode. */
static int ntfs_namespace_hardlink_locked(ntfs_handle_t *parent, ntfs_handle_t *target, const char *source_name, vfs_node_t node)
{
    ntfs_mount_t  *mnt;
    ntfs_handle_t *link          = NULL;
    uint8_t       *parent_record = NULL;
    uint8_t       *target_record = NULL;
    uint8_t       *old_record    = NULL;
    uint16_t      *name          = NULL;
    uint8_t        name_length;
    uint64_t       parent_reference;
    uint64_t       target_reference;
    uint16_t       links;
    int            status;

    if (!parent || !target || !node || !source_name || parent->mnt != target->mnt || !parent->is_dir || target->is_dir) return -EINVAL;
    mnt = parent->mnt;
    if (target->mft_no < 24 || !mnt->write_enabled || mnt->dev.read_only) return -EROFS;
    status = ntfs_name_from_utf8(source_name, &name, &name_length);
    if (status < 0) return status;
    parent_record = malloc(mnt->mft_size);
    target_record = malloc(mnt->mft_size);
    old_record    = malloc(mnt->mft_size);
    link          = calloc(1, sizeof(*link));
    if (!parent_record || !target_record || !old_record || !link) {
        status = -ENOMEM;
        goto out;
    }
    link->name = malloc((uint32_t)name_length * sizeof(uint16_t));
    if (!link->name) {
        status = -ENOMEM;
        goto out;
    }
    memcpy(link->name, name, (uint32_t)name_length * sizeof(uint16_t));
    if (ntfs_mft_read(mnt, parent->mft_no, parent_record) < 0 || ntfs_mft_read(mnt, target->mft_no, target_record) < 0) {
        status = -EIO;
        goto out;
    }
    links = load_le16(target_record + 0x12);
    if (!links || links == UINT16_MAX || !(load_le16(target_record + 0x16) & 1)) {
        status = -EIO;
        goto out;
    }
    memcpy(old_record, target_record, mnt->mft_size);
    parent_reference = parent->mft_no | ((uint64_t)load_le16(parent_record + 0x10) << 48);
    target_reference = target->mft_no | ((uint64_t)load_le16(target_record + 0x10) << 48);
    status           = ntfs_file_name_add(mnt, target_record, parent_reference, name, name_length, target->file_attr, target->file_size);
    if (status < 0) goto out;
    store_le16(target_record + 0x12, links + 1);
    status = ntfs_mft_write(mnt, target->mft_no, target_record);
    if (status < 0) goto out;
    status = ntfs_directory_index_insert(mnt, parent_record, target_reference, parent_reference, name, name_length, target->file_attr, target->file_size, target->file_size);
    if (status < 0) {
        ntfs_mft_write(mnt, target->mft_no, old_record);
        goto out;
    }
    status = ntfs_mft_write(mnt, parent->mft_no, parent_record);
    if (status < 0) {
        ntfs_directory_index_remove(mnt, parent_record, target_reference, name, name_length);
        ntfs_index_reclaim_abort(mnt);
        ntfs_mft_write(mnt, target->mft_no, old_record);
        goto out;
    }
    link->mnt           = mnt;
    link->mft_no        = target->mft_no;
    link->parent_mft_no = parent->mft_no;
    link->file_size     = target->file_size;
    link->file_attr     = target->file_attr;
    link->name_length   = name_length;
    link->is_resident   = target->is_resident;
    link->alloc_size    = target->alloc_size;
    link->nlink         = (uint16_t)(links + 1);
    target->nlink       = (uint16_t)(links + 1);
    node->handle        = link;
    node->inode         = target->mft_no;
    node->nlink         = (uint16_t)(links + 1);
    node->size          = target->file_size;
    node->blocks        = ntfs_handle_blocks(link);
    node->blksz         = mnt->cluster_size;
    node->type          = file_none;
    node->flags |= VFS_NODE_DELETE_SYNC;

    ntfs_apply_attrs(link, node);
    link   = NULL;
    status = 0;
out:
    if (link) free(link->name);
    free(link);
    free(old_record);
    free(target_record);
    free(parent_record);
    free(name);
    return status;
}

/* Create a hard link inside a transaction. */
static int ntfs_namespace_hardlink(ntfs_handle_t *parent, ntfs_handle_t *target, const char *name, vfs_node_t node)
{
    if (!parent || !parent->mnt) return -EINVAL;
    int      status;
    fs_txn_t transaction;
    spin_lock(&parent->mnt->write_lock);

    status = ntfs_transaction_begin(parent->mnt, &transaction, 65536);
    if (status != EOK) {
        spin_unlock(&parent->mnt->write_lock);
        return status;
    }
    status = ntfs_namespace_hardlink_locked(parent, target, name, node);
    status = ntfs_transaction_finish(parent->mnt, &transaction, status);
    spin_unlock(&parent->mnt->write_lock);
    return status;
}

/* Create a symlink record and register its reparse-point index entry. */
static int ntfs_namespace_symlink_locked(ntfs_handle_t *parent, const char *source_name, const char *source_target, vfs_node_t node)
{
    ntfs_mount_t  *mnt;
    ntfs_handle_t *link          = NULL;
    uint8_t       *parent_record = NULL;
    uint8_t       *link_record   = NULL;
    uint16_t      *name          = NULL;
    uint16_t      *target        = NULL;
    uint8_t        name_length;
    uint8_t        target_length;
    uint64_t       record_number;
    uint64_t       parent_reference;
    uint64_t       link_reference;
    int            relative;
    int            status;

    if (!parent || !parent->mnt || !parent->is_dir || !source_name || !source_target || !node) return -EINVAL;
    mnt = parent->mnt;
    if (!mnt->write_enabled || mnt->dev.read_only) return -EROFS;
    status = ntfs_name_from_utf8(source_name, &name, &name_length);
    if (status < 0) return status;
    status = ntfs_utf16_from_utf8(source_target, &target, &target_length, 0);
    if (status < 0) goto out;
    relative = source_target[0] != '/' && source_target[0] != '\\'
               && !(((source_target[0] >= 'A' && source_target[0] <= 'Z') || (source_target[0] >= 'a' && source_target[0] <= 'z')) && source_target[1] == ':');
    parent_record = malloc(mnt->mft_size);
    link_record   = malloc(mnt->mft_size);
    link          = calloc(1, sizeof(*link));
    if (!parent_record || !link_record || !link) {
        status = -ENOMEM;
        goto out;
    }
    link->name = malloc((uint32_t)name_length * sizeof(uint16_t));
    if (!link->name) {
        status = -ENOMEM;
        goto out;
    }
    memcpy(link->name, name, (uint32_t)name_length * sizeof(uint16_t));
    if (ntfs_mft_read(mnt, parent->mft_no, parent_record) < 0 || !(load_le16(parent_record + 0x16) & 2)) {
        status = -EIO;
        goto out;
    }
    status = ntfs_mft_bitmap_find_free(mnt, &record_number);
    if (status < 0) goto out;
    parent_reference = parent->mft_no | ((uint64_t)load_le16(parent_record + 0x10) << 48);
    uint16_t sequence;
    status = ntfs_free_slot_sequence(mnt, record_number, link_record, &sequence);
    if (status < 0) goto out;
    link_reference = record_number | ((uint64_t)sequence << 48);
    status         = ntfs_build_symlink_record(mnt, link_record, record_number, sequence, parent_reference, name, name_length, target, target_length, relative);
    if (status < 0) goto out;
    status = ntfs_mft_write(mnt, record_number, link_record);
    if (status < 0) goto out;
    status = ntfs_mft_bitmap_set(mnt, record_number, 1);
    if (status < 0) goto out;
    status = ntfs_directory_index_insert(mnt, parent_record, link_reference, parent_reference, name, name_length, 0x20 | FILE_ATTRIBUTE_REPARSE_POINT, 0, 0);
    if (status < 0) {
        ntfs_mft_bitmap_set(mnt, record_number, 0);
        goto out;
    }
    status = ntfs_directory_index_set_reparse_tag(mnt, parent_record, record_number, name, name_length);
    if (status < 0) {
        ntfs_directory_index_remove(mnt, parent_record, record_number, name, name_length);
        ntfs_index_reclaim_abort(mnt);
        ntfs_mft_bitmap_set(mnt, record_number, 0);
        goto out;
    }
    status = ntfs_mft_write(mnt, parent->mft_no, parent_record);
    if (status < 0) {
        ntfs_directory_index_remove(mnt, parent_record, record_number, name, name_length);
        ntfs_index_reclaim_abort(mnt);
        ntfs_mft_bitmap_set(mnt, record_number, 0);
        goto out;
    }
    link->mnt           = mnt;
    link->mft_no        = record_number;
    link->parent_mft_no = parent->mft_no;
    link->file_attr     = 0x20 | FILE_ATTRIBUTE_REPARSE_POINT;
    link->name_length   = name_length;
    link->is_resident   = 1;
    link->file_size     = strlen(source_target);
    link->nlink         = 1;
    node->handle        = link;
    node->inode         = record_number;
    node->nlink         = 1;
    node->size          = link->file_size;
    node->blocks        = 0;
    node->blksz         = mnt->cluster_size;
    node->type          = file_symlink;
    node->flags |= VFS_NODE_DELETE_SYNC;

    ntfs_apply_attrs(link, node);
    link   = NULL;
    status = 0;
out:
    if (link) free(link->name);
    free(link);
    free(link_record);
    free(parent_record);
    free(target);
    free(name);
    return status;
}

/* Create a symlink inside a transaction. */
static int ntfs_namespace_symlink(ntfs_handle_t *parent, const char *name, const char *target, vfs_node_t node)
{
    int      status;
    fs_txn_t transaction;
    if (!parent || !parent->mnt) return -EINVAL;
    spin_lock(&parent->mnt->write_lock);

    status = ntfs_transaction_begin(parent->mnt, &transaction, 65536);
    if (status != EOK) {
        spin_unlock(&parent->mnt->write_lock);
        return status;
    }
    status = ntfs_namespace_symlink_locked(parent, name, target, node);
    status = ntfs_transaction_finish(parent->mnt, &transaction, status);
    spin_unlock(&parent->mnt->write_lock);
    return status;
}

/* Create a directory inside a transaction. */
static int ntfs_vfs_mkdir(void *p, const char *n, vfs_node_t nd)
{
    return ntfs_namespace_create(p, n, nd, 1);
}

/* Create a file inside a transaction. */
static int ntfs_vfs_mkfile(void *p, const char *n, vfs_node_t nd)
{
    return ntfs_namespace_create(p, n, nd, 0);
}

/* Create a hard link through the VFS. */
static int ntfs_vfs_link(void *p, const char *target_name, vfs_node_t node)
{
    vfs_node_t target;
    int        status;

    if (!p || !target_name || !node || !node->name) return -EINVAL;
    target = vfs_open_nofollow(target_name);
    if (!target || !target->handle) {
        if (target) vfs_close(target);
        return -ENOENT;
    }
    status = ntfs_namespace_hardlink(p, target->handle, node->name, node);
    vfs_close(target);
    return status;
}

/* Create a symlink through the VFS. */
static int ntfs_vfs_symlink(void *p, const char *target_name, vfs_node_t node)
{
    if (!node || !node->name) return -EINVAL;
    return ntfs_namespace_symlink(p, node->name, target_name, node);
}

/* Write the VFS timestamps into the record's standard-information and file-name attributes. */
static int ntfs_vfs_setattr_locked(ntfs_handle_t *h, vfs_node_t node)
{
    ntfs_mount_t *mnt = h->mnt;
    uint8_t      *mft = malloc(mnt->mft_size);
    if (!mft) return -ENOMEM;
    if (ntfs_mft_read(mnt, h->mft_no, mft) < 0 || load_le32(mft) != MFT_MAGIC) {
        free(mft);
        return -EIO;
    }

    uint64_t birth   = node->birthtime_valid ? ntfs_unix_to_filetime(node->birthtime, node->birthtime_ns) : 0;
    uint64_t mtime   = ntfs_unix_to_filetime(node->writetime, node->writetime_ns);
    uint64_t ctime   = ntfs_unix_to_filetime(node->createtime, node->createtime_ns);
    uint64_t atime   = ntfs_unix_to_filetime(node->readtime, node->readtime_ns);
    int      changed = 0;
    int      status  = EOK;
    uint32_t offset  = load_le16(mft + 0x14);
    uint32_t used    = load_le32(mft + 0x18);
    if (used > mnt->mft_size) {
        free(mft);
        return -EIO;
    }
    while (offset + 24 <= used) {
        attr_rec_t *attribute = (attr_rec_t *)(mft + offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        if (type == AT_END) break;
        if (length < 24 || length > used - offset) {
            status = -EIO;
            break;
        }
        if (!attribute->non_resident && !attribute->name_length && type == AT_STANDARD_INFORMATION) {
            uint16_t value_offset = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_length = load_le32((uint8_t *)&attribute->d.res.value_length);
            if (value_offset > length || value_length < 32 || value_length > length - value_offset) {
                status = -EIO;
                break;
            }
            uint8_t *value = (uint8_t *)attribute + value_offset;
            if (birth) store_le64(value + 0, birth);
            store_le64(value + 8, mtime);
            store_le64(value + 16, ctime);
            store_le64(value + 24, atime);
            changed = 1;
        } else if (!attribute->non_resident && !attribute->name_length && type == AT_FILE_NAME) {
            uint16_t value_offset = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_length = load_le32((uint8_t *)&attribute->d.res.value_length);
            if (value_offset <= length && value_length >= sizeof(fname_attr_t) && value_length <= length - value_offset) {
                fname_attr_t *file_name = (fname_attr_t *)((uint8_t *)attribute + value_offset);
                if (birth) store_le64((uint8_t *)&file_name->crtime, birth);
                store_le64((uint8_t *)&file_name->mtime_data, mtime);
                store_le64((uint8_t *)&file_name->mtime_mft, ctime);
                store_le64((uint8_t *)&file_name->atime, atime);
                changed = 1;
            }
        }
        offset += length;
    }
    if (status == EOK && changed) status = ntfs_mft_write(mnt, h->mft_no, mft);
    if (status == EOK) {
        if (birth) {
            h->birthtime    = node->birthtime;
            h->birthtime_ns = node->birthtime_ns;
        }
        h->writetime     = node->writetime;
        h->writetime_ns  = node->writetime_ns;
        h->createtime    = node->createtime;
        h->createtime_ns = node->createtime_ns;
        h->readtime      = node->readtime;
        h->readtime_ns   = node->readtime_ns;
    }
    free(mft);
    return status;
}

/* Validate a chmod request against mount-derived permissions. */
static int ntfs_vfs_chmod(vfs_node_t node, uint16_t mode)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!node || !h || !h->mnt) return -EINVAL;
    ntfs_mount_opts_t *opts   = &h->mnt->opts;
    int                is_dir = (node->type & file_dir) || h->is_dir;
    uint16_t           base   = (uint16_t)(0777U & ~(is_dir ? opts->dmask : opts->fmask));
    if ((mode & (uint16_t)~0777U) || (mode & 0777U) != base) return opts->quiet ? EOK : -EPERM;
    return EOK;
}

/* Persist VFS attribute changes, starting a transaction when needed. */
static int ntfs_vfs_setattr(vfs_node_t node)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;

    ntfs_mount_opts_t *opts = &h->mnt->opts;
    if (!opts->quiet && (node->owner != opts->uid || node->group != opts->gid)) return -EPERM;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;

    fs_txn_t transaction;
    int      status;
    spin_lock(&h->mnt->write_lock);

    status = ntfs_transaction_begin(h->mnt, &transaction, 65536);
    if (status == EOK) {
        status = ntfs_vfs_setattr_locked(h, node);
        status = ntfs_transaction_finish(h->mnt, &transaction, status);
    }
    spin_unlock(&h->mnt->write_lock);
    return status;
}

/* VFS callback: read file attribute flags from $STANDARD_INFORMATION. */
static int ntfs_vfs_getflags(vfs_node_t node, uint32_t *flags)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt || !flags) return -EINVAL;

    uint8_t *record = malloc(h->mnt->mft_size);
    if (!record) return -ENOMEM;

    int status = ntfs_mft_read(h->mnt, h->mft_no, record);
    if (status < 0 || load_le32(record) != MFT_MAGIC) {
        free(record);
        return status < 0 ? status : -EIO;
    }

    uint32_t offset = ntfs_find_attr_offset(record, h->mnt->mft_size, AT_STANDARD_INFORMATION);
    int64_t  result = -EIO;
    if (offset && !record[offset + 8]) {
        uint16_t value_off = load_le16(record + offset + 20);
        uint32_t value_len = load_le32(record + offset + 16);
        uint32_t attr_len  = load_le32(record + offset + 4);
        if (value_len >= 36 && value_off <= attr_len && value_len <= attr_len - value_off) {
            uint32_t file_attr = load_le32(record + offset + value_off + 32);
            *flags             = (file_attr & FILE_ATTRIBUTE_READONLY) ? FS_IMMUTABLE_FL : 0;
            result             = EOK;
        }
    }
    free(record);
    return (int)result;
}

/* VFS callback: update DOS read-only in the MFT record attributes. */
static int ntfs_vfs_setflags_locked(ntfs_handle_t *h, uint32_t flags)
{
    ntfs_mount_t *mnt    = h->mnt;
    uint8_t      *record = malloc(mnt->mft_size);
    if (!record) return -ENOMEM;

    int status = ntfs_mft_read(mnt, h->mft_no, record);
    if (status < 0 || load_le32(record) != MFT_MAGIC) {
        free(record);
        return status < 0 ? status : -EIO;
    }

    uint32_t offset  = load_le16(record + 0x14);
    uint32_t used    = load_le32(record + 0x18);
    int      changed = 0;
    if (used > mnt->mft_size) {
        free(record);
        return -EIO;
    }
    while (offset + 24 <= used) {
        attr_rec_t *attribute = (attr_rec_t *)(record + offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        if (type == AT_END) break;
        if (length < 24 || length > used - offset) {
            status = -EIO;
            break;
        }
        if (!attribute->non_resident && !attribute->name_length && (type == AT_STANDARD_INFORMATION || type == AT_FILE_NAME)) {
            uint16_t value_off = load_le16((uint8_t *)&attribute->d.res.value_offset);
            uint32_t value_len = load_le32((uint8_t *)&attribute->d.res.value_length);
            if (value_off <= length && value_len <= length - value_off) {
                uint8_t *value = (uint8_t *)attribute + value_off;
                if (type == AT_STANDARD_INFORMATION && value_len >= 36) {
                    uint32_t file_attr = load_le32(value + 32);
                    file_attr          = (flags & FS_IMMUTABLE_FL) ? (file_attr | FILE_ATTRIBUTE_READONLY) : (file_attr & ~FILE_ATTRIBUTE_READONLY);
                    store_le32(value + 32, file_attr);
                    changed = 1;
                } else if (type == AT_FILE_NAME && value_len >= sizeof(fname_attr_t)) {
                    fname_attr_t *file_name = (fname_attr_t *)value;
                    uint32_t      file_attr = load_le32((uint8_t *)file_name + offsetof(fname_attr_t, fa));
                    file_attr               = (flags & FS_IMMUTABLE_FL) ? (file_attr | FILE_ATTRIBUTE_READONLY) : (file_attr & ~FILE_ATTRIBUTE_READONLY);
                    store_le32((uint8_t *)file_name + offsetof(fname_attr_t, fa), file_attr);
                    changed = 1;
                }
            }
        }
        offset += length;
    }
    if (status == EOK && changed) {
        ntfs_record_touch(record, mnt->mft_size, 0);
        status = ntfs_mft_write(mnt, h->mft_no, record);
    }
    free(record);
    return status;
}

/* VFS callback: change file attribute flags. */
static int ntfs_vfs_setflags(vfs_node_t node, uint32_t flags)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;
    if (flags & ~(FS_SYNC_FL | FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL | FS_NOATIME_FL)) return -EOPNOTSUPP;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;
    fs_txn_t transaction;
    int      status;
    spin_lock(&h->mnt->write_lock);
    status = ntfs_transaction_begin(h->mnt, &transaction, 65536);
    if (status == EOK) {
        status = ntfs_vfs_setflags_locked(h, flags);
        status = ntfs_transaction_finish(h->mnt, &transaction, status);
    }
    spin_unlock(&h->mnt->write_lock);
    return status;
}

/* Read an MFT record and decode its $EA entries; all buffers stay alive for the caller. */
static int ntfs_ea_load(ntfs_handle_t *h, uint8_t **record_out, uint8_t **ea_data_out, ntfs_ea_entry_t **entries_out, int *count_out)
{
    ntfs_mount_t *mnt    = h->mnt;
    uint8_t      *record = malloc(mnt->mft_size);
    if (!record) return -ENOMEM;

    int status = ntfs_mft_read(mnt, h->mft_no, record);
    if (status == 0 && load_le32(record) != MFT_MAGIC) status = -EIO;
    if (status < 0) {
        free(record);
        return status;
    }

    uint8_t *ea_data = NULL;
    uint32_t ea_size = 0;
    status           = ntfs_record_load_ea(mnt, record, mnt->mft_size, &ea_data, &ea_size);
    if (status < 0) {
        free(record);
        return status;
    }

    ntfs_ea_entry_t *entries = calloc(NTFS_EA_MAX_ITEMS, sizeof(*entries));
    if (!entries) {
        free(ea_data);
        free(record);
        return -ENOMEM;
    }

    int count = 0;
    if (ea_size) status = ntfs_ea_parse(ea_data, ea_size, entries, NTFS_EA_MAX_ITEMS, &count);
    if (status < 0) {
        free(entries);
        free(ea_data);
        free(record);
        return status;
    }
    *record_out  = record;
    *ea_data_out = ea_data;
    *entries_out = entries;
    *count_out   = count;
    return EOK;
}

/* VFS callback: read an extended attribute. */
static int64_t ntfs_vfs_getxattr(vfs_node_t node, const char *name, void *value, size_t size)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;

    uint8_t         *record  = NULL;
    uint8_t         *ea_data = NULL;
    ntfs_ea_entry_t *entries = NULL;
    int              count   = 0;
    int              status  = ntfs_ea_load(h, &record, &ea_data, &entries, &count);
    if (status != EOK) return status;

    size_t  name_len = strlen(name);
    int64_t result   = -ENODATA;
    for (int i = 0; i < count; i++) {
        if (entries[i].name_len != name_len || memcmp(entries[i].name, name, name_len) != 0) continue;
        if (size == 0) {
            result = entries[i].value_len;
        } else if (!value) {
            result = -EFAULT;
        } else if (size < entries[i].value_len) {
            result = -ERANGE;
        } else {
            if (entries[i].value_len) memcpy(value, entries[i].value, entries[i].value_len);
            result = entries[i].value_len;
        }
        break;
    }
    free(entries);
    free(ea_data);
    free(record);
    return result;
}

/* VFS callback: list extended attribute names. */
static int64_t ntfs_vfs_listxattr(vfs_node_t node, char *list, size_t size)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;
    uint8_t         *record  = NULL;
    uint8_t         *ea_data = NULL;
    ntfs_ea_entry_t *entries = NULL;
    int              count   = 0;
    int              status  = ntfs_ea_load(h, &record, &ea_data, &entries, &count);
    if (status != EOK) return status;

    int64_t total = 0;
    for (int i = 0; i < count; i++) total += entries[i].name_len + 1;
    if (size == 0 || total == 0) {
        free(entries);
        free(ea_data);
        free(record);
        return total;
    }
    if (!list) {
        free(entries);
        free(ea_data);
        free(record);
        return -EFAULT;
    }
    if (size < (size_t)total) {
        free(entries);
        free(ea_data);
        free(record);
        return -ERANGE;
    }

    char *out = list;
    for (int i = 0; i < count; i++) {
        memcpy(out, entries[i].name, entries[i].name_len);
        out += entries[i].name_len;
        *out++ = '\0';
    }
    free(entries);
    free(ea_data);
    free(record);
    return total;
}

/* Update an MFT record's EA list under the volume write lock. */
static int ntfs_xattr_modify_locked(ntfs_handle_t *h, const char *name, const void *value, size_t size, int flags, int remove_only)
{
    ntfs_mount_t    *mnt     = h->mnt;
    uint8_t         *record  = NULL;
    uint8_t         *ea_data = NULL;
    ntfs_ea_entry_t *entries = NULL;
    int              count   = 0;
    int              status  = ntfs_ea_load(h, &record, &ea_data, &entries, &count);
    if (status != EOK) return status;

    size_t name_len = strlen(name);
    if (!name_len || name_len > 255) {
        status = -ERANGE;
        goto out;
    }

    int found = -1;
    for (int i = 0; i < count; i++) {
        if (entries[i].name_len == name_len && memcmp(entries[i].name, name, name_len) == 0) {
            found = i;
            break;
        }
    }
    if (remove_only) {
        if (found < 0) {
            status = -ENODATA;
            goto out;
        }
        for (int i = found; i + 1 < count; i++) entries[i] = entries[i + 1];
        count--;
    } else {
        if (found >= 0 && (flags & 1)) {
            status = -EEXIST;
            goto out;
        }
        if (found < 0 && (flags & 2)) {
            status = -ENODATA;
            goto out;
        }
        if (size > 65535) {
            status = -E2BIG;
            goto out;
        }
        if (found >= 0) {
            entries[found].value     = value;
            entries[found].value_len = (uint16_t)size;
        } else {
            if (count >= NTFS_EA_MAX_ITEMS) {
                status = -ENOSPC;
                goto out;
            }
            entries[count].name_len  = (uint8_t)name_len;
            entries[count].name      = (const uint8_t *)name;
            entries[count].value     = value;
            entries[count].value_len = (uint16_t)size;
            count++;
        }
    }
    if (count == 0) {
        status = ntfs_record_set_ea(mnt, record, NULL, 0, 0);
    } else {
        uint8_t *new_data = malloc(NTFS_EA_MAX_SIZE);
        if (!new_data) {
            status = -ENOMEM;
        } else {
            uint32_t new_size = 0;
            uint16_t new_pack = 0;
            status            = ntfs_ea_encode(entries, count, new_data, NTFS_EA_MAX_SIZE, &new_size, &new_pack);
            if (status == EOK) status = ntfs_record_set_ea(mnt, record, new_data, new_size, new_pack);
            free(new_data);
        }
    }
    if (status == EOK) {
        ntfs_record_touch(record, mnt->mft_size, 0);
        status = ntfs_mft_write(mnt, h->mft_no, record);
    }
out:
    free(entries);
    free(ea_data);
    free(record);
    return status;
}

/* VFS callback: set an extended attribute. */
static int ntfs_vfs_setxattr(vfs_node_t node, const char *name, const void *value, size_t size, int flags)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;
    fs_txn_t transaction;
    int      status;
    spin_lock(&h->mnt->write_lock);
    status = ntfs_transaction_begin(h->mnt, &transaction, 65536);
    if (status == EOK) {
        status = ntfs_xattr_modify_locked(h, name, value, size, flags, 0);
        status = ntfs_transaction_finish(h->mnt, &transaction, status);
    }
    spin_unlock(&h->mnt->write_lock);
    return status;
}

/* VFS callback: remove an extended attribute. */
static int ntfs_vfs_removexattr(vfs_node_t node, const char *name)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt) return -EINVAL;
    if (!h->mnt->write_enabled || h->mnt->dev.read_only || h->mft_no < 24) return -EROFS;
    fs_txn_t transaction;
    int      status;
    spin_lock(&h->mnt->write_lock);
    status = ntfs_transaction_begin(h->mnt, &transaction, 65536);
    if (status == EOK) {
        status = ntfs_xattr_modify_locked(h, name, NULL, 0, 0, 1);
        status = ntfs_transaction_finish(h->mnt, &transaction, status);
    }
    spin_unlock(&h->mnt->write_lock);
    return status;
}

/* Refresh a node's size and lazily load its children or runlist. */
static int ntfs_vfs_stat(void *file, vfs_node_t nd)
{
    ntfs_handle_t *h = file;
    if (!h || !nd) return -EINVAL;

    /*
     * VFS nodes materialized from a directory index already have a handle, so
     * traversal invokes stat rather than open.  Populate nested directories
     * here as well as regular-file data, otherwise only the mount root gets a
     * child cache and existing nested files disappear from pathname lookup.
     */
    if (h->is_dir) {
        if (!h->dir_loaded) {
            int status = ntfs_load_directory(h, nd);
            if (status < 0) return status;
        }
        ntfs_apply_times(h, nd);
    } else {
        int status = ntfs_load_file_runlist(h, nd);
        if (status < 0) return status;
        ntfs_apply_times(h, nd);
        if (nd->type & file_symlink) {
            long length  = ntfs_symlink_target(h, NULL, 0);
            h->file_size = length > 0 ? (uint64_t)length : 0;
        }
    }

    nd->size   = h->file_size;
    nd->blocks = ntfs_handle_blocks(h);
    nd->inode  = h->mft_no;
    nd->blksz  = h->mnt->cluster_size;
    nd->nlink  = h->nlink ? h->nlink : 1;
    ntfs_apply_attrs(h, nd);
    return 0;
}

/* Free a handle; the shared mount is released on unmount. */
static int ntfs_vfs_free(void *handle)
{
    ntfs_handle_t *h = handle;
    if (!h) return -EINVAL;
    free(h->runlist_buf);
    free(h->name);

    /* note: mnt is shared, freed by unmount */
    free(h);
    return 0;
}

/* Unlink a file or directory, freeing its extents and index blocks. */
static int ntfs_vfs_delete(void *p, vfs_node_t n)
{
    ntfs_handle_t *parent = p;
    ntfs_handle_t *child;
    ntfs_mount_t  *mnt;
    uint8_t       *parent_record;
    uint8_t       *child_record;
    uint8_t       *old_child_record;
    int64_t        data_lcn[256];
    int64_t        data_length[256];
    int64_t        index_lcn[256];
    int64_t        index_length[256];
    int64_t        ea_lcn[256];
    int64_t        ea_length[256];
    int            data_extents        = 0;
    int            index_extents       = 0;
    int            ea_extents          = 0;
    int            namespace_committed = 0;
    int            status;
    fs_txn_t       transaction;
    int            transaction_started = 0;

    if (!parent || !n || !n->handle) return -EINVAL;
    child = n->handle;
    mnt   = parent->mnt;
    if (!mnt || child->mnt != mnt || child->parent_mft_no != parent->mft_no || !child->name || !child->name_length) return -EINVAL;
    if (child->mft_no < 24) return -EROFS;
    if (!mnt->write_enabled || mnt->dev.read_only) return -EROFS;
    parent_record    = malloc(mnt->mft_size);
    child_record     = malloc(mnt->mft_size);
    old_child_record = malloc(mnt->mft_size);
    if (!parent_record || !child_record || !old_child_record) {
        free(parent_record);
        free(child_record);
        free(old_child_record);
        return -ENOMEM;
    }

    spin_lock(&mnt->write_lock);

    status = ntfs_transaction_begin(mnt, &transaction, 65536);
    if (status < 0) goto unlock;
    transaction_started = 1;
    if (ntfs_mft_read(mnt, parent->mft_no, parent_record) < 0 || ntfs_mft_read(mnt, child->mft_no, child_record) < 0) {
        status = -EIO;
        goto unlock;
    }
    uint16_t link_count = load_le16(child_record + 0x12);
    if (!(load_le16(child_record + 0x16) & 1) || !link_count) {
        status = -EIO;
        goto unlock;
    }
    if (link_count > 1) {
        uint64_t parent_reference = parent->mft_no | ((uint64_t)load_le16(parent_record + 0x10) << 48);
        memcpy(old_child_record, child_record, mnt->mft_size);
        status = ntfs_directory_index_remove(mnt, parent_record, child->mft_no, child->name, child->name_length);
        if (status < 0) goto unlock;
        status = ntfs_file_name_remove(mnt, child_record, parent_reference, child->name, child->name_length);
        if (status < 0) goto unlock;
        store_le16(child_record + 0x12, link_count - 1);
        status = ntfs_mft_write(mnt, child->mft_no, child_record);
        if (status < 0) goto unlock;
        status = ntfs_mft_write(mnt, parent->mft_no, parent_record);
        if (status < 0) {
            ntfs_mft_write(mnt, child->mft_no, old_child_record);
        } else {
            namespace_committed = 1;
            status              = ntfs_index_reclaim_commit(mnt);
        }
        goto unlock;
    }
    if (child->is_dir) {
        ntfs_index_attributes_t attributes;
        ntfs_index_item_t      *items      = NULL;
        uint32_t                item_count = 0;
        status                             = ntfs_directory_index_collect(mnt, child_record, &items, &item_count, &attributes);
        ntfs_index_items_free(items, item_count);
        if (status < 0) goto unlock;
        if (item_count) {
            status = -ENOTEMPTY;
            goto unlock;
        }
        if (attributes.allocation) {
            uint32_t allocation_length = load_le32((uint8_t *)&attributes.allocation->length);
            uint16_t mapping_offset    = load_le16((uint8_t *)&attributes.allocation->d.nres.mapping_pairs_off);
            int64_t  vcn[256];
            if (!attributes.allocation->non_resident || mapping_offset < 64 || mapping_offset >= allocation_length) {
                status = -EIO;
                goto unlock;
            }
            index_extents = ntfs_runlist_parse((uint8_t *)attributes.allocation + mapping_offset, (int)(allocation_length - mapping_offset), vcn, index_lcn, index_length, 256);
            if (index_extents <= 0) {
                status = -EIO;
                goto unlock;
            }
        }
    }
    uint32_t bytes_in_use = load_le32(child_record + 0x18);
    uint32_t offset       = load_le16(child_record + 0x14);
    while (offset + 24 <= bytes_in_use) {
        attr_rec_t *attribute = (attr_rec_t *)(child_record + offset);
        uint32_t    type      = load_le32((uint8_t *)&attribute->type);
        uint32_t    length    = load_le32((uint8_t *)&attribute->length);
        if (type == AT_END) break;
        if (length < 24 || offset > bytes_in_use - length || type == AT_ATTRIBUTE_LIST) {
            status = -EIO;
            goto unlock;
        }
        if (type == AT_DATA) {
            if (attribute->name_length) {
                if (attribute->non_resident) {
                    status = -EOPNOTSUPP;
                    goto unlock;
                }
            } else if (attribute->non_resident) {
                uint16_t flags          = load_le16((uint8_t *)&attribute->flags);
                uint16_t mapping_offset = load_le16((uint8_t *)&attribute->d.nres.mapping_pairs_off);
                int64_t  vcn[256];
                if (flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED | ATTR_IS_SPARSE) || length < 64 || mapping_offset < 64 || mapping_offset >= length || data_extents) {
                    status = -EOPNOTSUPP;
                    goto unlock;
                }
                data_extents = ntfs_runlist_parse((uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), vcn, data_lcn, data_length, 256);
                if (data_extents <= 0) {
                    status = -EIO;
                    goto unlock;
                }
                for (int i = 0; i < data_extents; i++) {
                    if (data_lcn[i] < 0 || data_length[i] <= 0 || data_lcn[i] >= mnt->nr_clusters || data_length[i] > mnt->nr_clusters - data_lcn[i]) {
                        status = -EIO;
                        goto unlock;
                    }
                }
            }
        } else if (type == AT_EA && attribute->non_resident) {
            uint16_t flags          = load_le16((uint8_t *)&attribute->flags);
            uint16_t mapping_offset = load_le16((uint8_t *)&attribute->d.nres.mapping_pairs_off);
            int64_t  vcn[256];
            if (attribute->name_length || (flags & (ATTR_IS_COMPRESSED | ATTR_IS_ENCRYPTED | ATTR_IS_SPARSE)) || length < 64 || mapping_offset < 64 || mapping_offset >= length || ea_extents) {
                status = -EOPNOTSUPP;
                goto unlock;
            }
            ea_extents = ntfs_runlist_parse((uint8_t *)attribute + mapping_offset, (int)(length - mapping_offset), vcn, ea_lcn, ea_length, 256);
            if (ea_extents <= 0) {
                status = -EIO;
                goto unlock;
            }
            for (int i = 0; i < ea_extents; i++) {
                if (ea_lcn[i] < 0 || ea_length[i] <= 0 || ea_lcn[i] >= mnt->nr_clusters || ea_length[i] > mnt->nr_clusters - ea_lcn[i]) {
                    status = -EIO;
                    goto unlock;
                }
            }
        }
        offset += length;
    }
    status = ntfs_directory_index_remove(mnt, parent_record, child->mft_no, child->name, child->name_length);
    if (status < 0) goto unlock;
    status = ntfs_mft_write(mnt, parent->mft_no, parent_record);
    if (status < 0) goto unlock;
    namespace_committed = 1;
    status              = ntfs_index_reclaim_commit(mnt);
    if (status < 0) goto unlock;
    if (data_extents) {
        status = ntfs_bitmap_change_extents(mnt, data_lcn, data_length, data_extents, 0);
        if (status < 0) goto unlock;
    }
    if (index_extents) {
        status = ntfs_bitmap_change_extents(mnt, index_lcn, index_length, index_extents, 0);
        if (status < 0) {
            if (data_extents) ntfs_bitmap_change_extents(mnt, data_lcn, data_length, data_extents, 1);
            goto unlock;
        }
    }
    if (ea_extents) {
        status = ntfs_bitmap_change_extents(mnt, ea_lcn, ea_length, ea_extents, 0);
        if (status < 0) {
            if (index_extents) ntfs_bitmap_change_extents(mnt, index_lcn, index_length, index_extents, 1);
            if (data_extents) ntfs_bitmap_change_extents(mnt, data_lcn, data_length, data_extents, 1);
            goto unlock;
        }
    }
    uint16_t sequence = load_le16(child_record + 0x10) + 1;
    store_le16(child_record + 0x10, sequence ? sequence : 1);
    store_le16(child_record + 0x12, 0);
    store_le16(child_record + 0x16, load_le16(child_record + 0x16) & (uint16_t)~1U);
    status = ntfs_mft_write(mnt, child->mft_no, child_record);
    if (status < 0) goto unlock;
    status = ntfs_mft_bitmap_set(mnt, child->mft_no, 0);
unlock:
    if (status < 0 && !namespace_committed) ntfs_index_reclaim_abort(mnt);
    if (transaction_started) status = ntfs_transaction_finish(mnt, &transaction, status);
    spin_unlock(&mnt->write_lock);
    free(child_record);
    free(old_child_record);
    free(parent_record);
    return status;
}

/* Rename or move a file's directory entry and file-name attribute. */
static int ntfs_vfs_rename(const vfs_rename_context_t *context)
{
    ntfs_handle_t *child;
    ntfs_handle_t *old_parent;
    ntfs_handle_t *new_parent;
    ntfs_mount_t  *mnt;
    const char    *nn;
    uint8_t       *old_parent_record = NULL;
    uint8_t       *new_parent_record = NULL;
    uint8_t       *child_record      = NULL;
    uint16_t      *new_name          = NULL;
    uint8_t        new_length;
    uint64_t       old_parent_reference;
    uint64_t       new_parent_reference;
    uint64_t       child_reference;
    int            same_parent;
    int            namespace_committed = 0;
    int            status;
    fs_txn_t       transaction;
    int            transaction_started = 0;

    if (!context || !context->source || !context->new_name || !context->old_parent || !context->new_parent) return -EINVAL;
    child = context->source->handle;
    nn    = context->new_name;

    if (!child || !child->mnt || !child->name || !child->name_length) return -EINVAL;
    old_parent = context->old_parent->handle;
    new_parent = context->new_parent->handle;

    if (!old_parent || !new_parent || old_parent->mnt != child->mnt || new_parent->mnt != child->mnt) return -EINVAL;
    if (child->mft_no < 24) return -EROFS;
    mnt         = child->mnt;
    same_parent = context->old_parent == context->new_parent;

    if (!mnt->write_enabled || mnt->dev.read_only) return -EROFS;
    status = ntfs_name_from_utf8(nn, &new_name, &new_length);

    if (status < 0) return status;
    if (same_parent && new_length == child->name_length) {
        int identical = 1;
        for (uint32_t index = 0; index < new_length; index++)
            if (new_name[index] != child->name[index]) identical = 0;
        if (identical) {
            free(new_name);
            return 0;
        }
    }

    /* Replacing an existing destination removes it before the namespace move. */
    if (context->target) {
        status = ntfs_vfs_delete(new_parent, context->target);
        if (status != EOK) {
            free(new_name);
            return status;
        }
    }

    old_parent_record = malloc(mnt->mft_size);
    child_record      = malloc(mnt->mft_size);
    if (!same_parent) new_parent_record = malloc(mnt->mft_size);
    if (!old_parent_record || !child_record || (!same_parent && !new_parent_record)) {
        status = -ENOMEM;
        goto out;
    }

    spin_lock(&mnt->write_lock);

    status = ntfs_transaction_begin(mnt, &transaction, 65536);
    if (status < 0) goto unlock_rename;

    transaction_started = 1;
    if (ntfs_mft_read(mnt, old_parent->mft_no, old_parent_record) < 0 || ntfs_mft_read(mnt, child->mft_no, child_record) < 0
        || (!same_parent && ntfs_mft_read(mnt, new_parent->mft_no, new_parent_record) < 0)) {
        status = -EIO;
        goto unlock_rename;
    }

    old_parent_reference = old_parent->mft_no | ((uint64_t)load_le16(old_parent_record + 0x10) << 48);
    new_parent_reference = same_parent ? old_parent_reference : (new_parent->mft_no | ((uint64_t)load_le16(new_parent_record + 0x10) << 48));
    child_reference      = child->mft_no | ((uint64_t)load_le16(child_record + 0x10) << 48);
    status               = ntfs_directory_index_remove(mnt, old_parent_record, child->mft_no, child->name, child->name_length);
    if (status < 0) goto unlock_rename;

    status = ntfs_directory_index_insert(mnt, same_parent ? old_parent_record : new_parent_record, child_reference, new_parent_reference, new_name, new_length,
                                         child->is_dir ? FILE_NAME_I30 : child->file_attr, child->file_size, child->file_size);
    if (status == EOK && (context->source->type & file_symlink))
        status = ntfs_directory_index_set_reparse_tag(mnt, same_parent ? old_parent_record : new_parent_record, child->mft_no, new_name, new_length);
    if (status < 0) goto unlock_rename;

    status = ntfs_file_name_replace(mnt, child_record, old_parent_reference, child->name, child->name_length, new_parent_reference, new_name, new_length);
    if (status < 0) goto unlock_rename;

    status = ntfs_mft_write(mnt, child->mft_no, child_record);
    if (status < 0) goto unlock_rename;

    status = ntfs_mft_write(mnt, old_parent->mft_no, old_parent_record);
    if (status < 0) goto unlock_rename;
    if (!same_parent) {
        status = ntfs_mft_write(mnt, new_parent->mft_no, new_parent_record);
        if (status < 0) goto unlock_rename;
    }

    namespace_committed = 1;
    status              = ntfs_index_reclaim_commit(mnt);
unlock_rename:
    if (!namespace_committed) ntfs_index_reclaim_abort(mnt);
    if (transaction_started) status = ntfs_transaction_finish(mnt, &transaction, status);
    spin_unlock(&mnt->write_lock);

    /* Publish the in-memory namespace only after the complete disk transaction is durable. */
    if (status == EOK) {
        free(child->name);
        child->name          = new_name;
        child->name_length   = new_length;
        child->parent_mft_no = new_parent->mft_no;
        new_name             = NULL;
    }
out:
    free(new_name);
    free(child_record);
    free(new_parent_record);
    free(old_parent_record);
    return status;
}

/* Count free clusters by scanning the $Bitmap stream. */
static int ntfs_vfs_statfs(vfs_node_t node, vfs_statfs_info_t *info)
{
    ntfs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mnt || !info) return -EINVAL;

    ntfs_mount_t *mnt   = h->mnt;
    uint64_t      total = (uint64_t)mnt->nr_clusters;
    uint64_t      free  = 0;
    uint64_t      bytes = (total + 7) / 8;
    if (bytes > mnt->bitmap_data_size) bytes = mnt->bitmap_data_size;

    uint8_t buf[512];
    for (uint64_t off = 0; off < bytes;) {
        size_t chunk = sizeof(buf);
        if (chunk > bytes - off) chunk = (size_t)(bytes - off);
        if (!mnt->bitmap_runlist || ntfs_read_by_runlist(mnt, mnt->bitmap_runlist, (int)mnt->bitmap_runlist_size, off, buf, chunk, mnt->bitmap_data_size) != (int64_t)chunk) break;
        for (size_t i = 0; i < chunk; i++) {
            uint64_t base = (off + i) * 8;
            for (int bit = 0; bit < 8 && base + (uint64_t)bit < total; bit++)
                if (!(buf[i] & (1U << bit))) free++;
        }
        off += chunk;
    }

    info->block_size   = mnt->cluster_size;
    info->total_blocks = total;
    info->free_blocks  = free;
    info->total_files  = 0;
    info->free_files   = 0;
    (void)ntfs_mft_count_records(mnt, &info->total_files, &info->free_files);
    return info->block_size ? EOK : -EINVAL;
}

/* Hash a pathname component with the mounted volume's $UpCase table. */
static uint64_t ntfs_vfs_name_hash(vfs_node_t parent, const char *name)
{
    ntfs_handle_t *h = parent ? parent->handle : NULL;
    return ntfs_utf8_hash(h ? h->mnt : NULL, name);
}

/* Compare pathname components with the mounted volume's $UpCase table. */
static int ntfs_vfs_name_compare(vfs_node_t parent, const char *a, const char *b)
{
    ntfs_handle_t *h = parent ? parent->handle : NULL;
    return ntfs_utf8_compare(h ? h->mnt : NULL, a, b);
}

static struct vfs_callback ntfs_cb = {
    .mount         = ntfs_vfs_mount,
    .mount_options = ntfs_vfs_mount_options,
    .unmount       = ntfs_vfs_unmount,
    .open          = ntfs_vfs_open,
    .close         = vfs_stub_close,
    .read          = ntfs_vfs_read,
    .write         = ntfs_vfs_write,
    .resize        = ntfs_vfs_resize,
    .readlink      = ntfs_vfs_readlink,
    .mkdir         = ntfs_vfs_mkdir,
    .mkfile        = ntfs_vfs_mkfile,
    .link          = ntfs_vfs_link,
    .symlink       = ntfs_vfs_symlink,
    .stat          = ntfs_vfs_stat,
    .ioctl         = vfs_stub_ioctl_notty,
    .free          = ntfs_vfs_free,
    .del           = ntfs_vfs_delete,
    .rename        = ntfs_vfs_rename,
    .statfs        = ntfs_vfs_statfs,
    .setattr       = ntfs_vfs_setattr,
    .chmod         = ntfs_vfs_chmod,
    .name_hash     = ntfs_vfs_name_hash,
    .name_compare  = ntfs_vfs_name_compare,
    .getxattr      = ntfs_vfs_getxattr,
    .listxattr     = ntfs_vfs_listxattr,
    .setxattr      = ntfs_vfs_setxattr,
    .removexattr   = ntfs_vfs_removexattr,
    .getflags      = ntfs_vfs_getflags,
    .setflags      = ntfs_vfs_setflags,
};

/* Register the ntfs filesystem with the VFS layer. */
int ntfs_vfs_regist(void)
{
    int id = vfs_regist_fs_flags("ntfs", &ntfs_cb, VFS_FS_CASEFOLD);
    if (id & ERRNO_MASK) {
        plogk("ntfs: Failed to register filesystem (%d)\n", id);
        return -EINVAL;
    }
    plogk("ntfs: Filesystem registered (fsid=%d)\n", id);
    return 0;
}

#endif
