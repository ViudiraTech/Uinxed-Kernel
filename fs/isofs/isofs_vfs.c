/*
 *
 *      isofs_vfs.c
 *      ISO 9660 filesystem VFS integration
 *
 *      2026/7/23 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/block/core/blockdev.h>
#include <fs/core/vfs.h>
#include <fs/core/vfs_stub.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <fs/isofs/isofs.h>
#include <fs/isofs/rock.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>

#if CONFIG_ISO9660_FS

static int isofs_fs_id = 0;

/* Parse an unsigned option value with the given base. */
static int isofs_parse_value(const char *p, const char *end, unsigned base, uint32_t *out)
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

/* Parse Linux ISO9660 mount options. */
static int isofs_parse_options(const char *data, isofs_mount_t *mnt)
{
    if (!mnt) return -EINVAL;
    mnt->rock_ridge       = 1;
    mnt->hide             = 0;
    mnt->showassoc        = 0;
    mnt->cruft            = 0;
    mnt->uid              = 0;
    mnt->gid              = 0;
    mnt->fmode            = 0555;
    mnt->dmode            = 0555;
    mnt->uid_set          = 0;
    mnt->gid_set          = 0;
    mnt->fmode_set        = 0;
    mnt->dmode_set        = 0;
    mnt->overriderockperm = 0;

    while (data && *data) {
        const char *p   = data;
        const char *end = strchr(p, ',');
        data            = end ? end + 1 : NULL;
        if (!end) end = p + strlen(p);
        if (p == end) continue;

        const char *eq = memchr(p, '=', end - p);
        if (!eq) {
            size_t len = (size_t)(end - p);
            if (len == 6 && !strncmp(p, "norock", 6))
                mnt->rock_ridge = 0;
            else if (len == 4 && !strncmp(p, "rock", 4))
                mnt->rock_ridge = 1;
            else if (len == 4 && !strncmp(p, "hide", 4))
                mnt->hide = 1;
            else if (len == 6 && !strncmp(p, "unhide", 6))
                mnt->hide = 0;
            else if (len == 9 && !strncmp(p, "showassoc", 9))
                mnt->showassoc = 1;
            else if (len == 5 && !strncmp(p, "cruft", 5))
                mnt->cruft = 1;
            else if (len == 16 && !strncmp(p, "overriderockperm", 16))
                mnt->overriderockperm = 1;
            else if ((len == 2 && (!strncmp(p, "ro", 2) || !strncmp(p, "rw", 2))) || (len == 7 && !strncmp(p, "nojoliet", 7)) || (len == 4 && !strncmp(p, "utf8", 4))
                     || (len == 10 && !strncmp(p, "nocompress", 10)))
                continue;
            else
                return -EINVAL;
            continue;
        }

        size_t   len   = (size_t)(eq - p);
        uint32_t value = 0;
        if (len == 3 && !strncmp(p, "uid", 3)) {
            if (isofs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            mnt->uid     = value;
            mnt->uid_set = 1;
        } else if (len == 3 && !strncmp(p, "gid", 3)) {
            if (isofs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            mnt->gid     = value;
            mnt->gid_set = 1;
        } else if (len == 4 && !strncmp(p, "mode", 4)) {
            if (isofs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            mnt->fmode     = (uint16_t)value;
            mnt->fmode_set = 1;
        } else if (len == 5 && !strncmp(p, "dmode", 5)) {
            if (isofs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            mnt->dmode     = (uint16_t)value;
            mnt->dmode_set = 1;
        } else if ((len == 9 && !strncmp(p, "iocharset", 9)) || (len == 3 && !strncmp(p, "map", 3)) || (len == 5 && !strncmp(p, "check", 5)) || (len == 4 && !strncmp(p, "conv", 4))
                   || (len == 7 && !strncmp(p, "session", 7)) || (len == 8 && !strncmp(p, "sbsector", 8)) || (len == 5 && !strncmp(p, "block", 5))) {
            continue;
        } else {
            return -EINVAL;
        }
    }
    return EOK;
}

/* Apply PX or mount-option permissions and ownership to a node. */
static void isofs_apply_attrs(vfs_node_t node, isofs_handle_t *h)
{
    if (!node || !h || !h->mount) return;
    isofs_mount_t *mnt    = h->mount;
    int            has_px = h->has_px && mnt->rock_ridge;
    uint16_t       mode;

    if (h->is_dir) {
        mode = mnt->dmode_set ? mnt->dmode : 0555;
    } else if (h->is_symlink) {
        mode = 0777;
    } else {
        mode = mnt->fmode_set ? mnt->fmode : 0555;
    }
    if (has_px) {
        mode = (uint16_t)(h->px_mode & 07777U);
        if (mnt->overriderockperm) {
            if (h->is_dir && mnt->dmode_set)
                mode = mnt->dmode;
            else if (!h->is_dir && !h->is_symlink && mnt->fmode_set)
                mode = mnt->fmode;
        }
    }
    uint32_t uid = has_px ? h->px_uid : 0;
    uint32_t gid = has_px ? h->px_gid : 0;
    if (mnt->uid_set) uid = mnt->uid;
    if (mnt->gid_set) gid = mnt->gid;

    node->mode        = mode;
    node->permissions = mode;
    node->owner       = uid;
    node->group       = gid;
    if (has_px && h->px_nlink)
        node->nlink = h->px_nlink;
    else if (!has_px)
        node->nlink = 1;
}

/* Reapply mount-derived permissions to a cached subtree. */
static void isofs_reapply_attrs(vfs_node_t node)
{
    if (!node) return;
    isofs_handle_t *h = node->handle;
    if (h) isofs_apply_attrs(node, h);
    for (clist_t link = node->child; link; link = link->next) isofs_reapply_attrs(link->data);
}

/* Read a block from the volume, clamped to the mount block size. */
static int isofs_read_block(isofs_mount_t *mnt, uint32_t block, void *buf, uint32_t size)
{
    uint64_t offset = (uint64_t)block * mnt->block_size;
    uint32_t rsize  = size > mnt->block_size ? mnt->block_size : size;
    int      status = blockdev_read_bytes(&mnt->device, offset, buf, rsize);
    if (status != EOK) plogk("isofs: Drive %u: block %u read failed: %d\n", mnt->device.drive, block, status);
    return status;
}

/* wrapper matching rr_read_block signature for Rock Ridge */
static int isofs_rr_read_block(void *ctx, uint32_t block, void *buf, uint32_t size)
{
    return isofs_read_block((isofs_mount_t *)ctx, block, buf, size);
}

/* Read an arbitrary byte range from the volume. */
static int isofs_read_bytes(isofs_mount_t *mnt, uint64_t offset, void *buf, uint32_t size)
{
    int status = blockdev_read_bytes(&mnt->device, offset, buf, size);
    if (status != EOK) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("isofs: Drive %u: read failed at byte %llu (size %u): %d\n", mnt->device.drive, offset, size, status);
    }
    return status;
}

/* Convert a directory-record date to a Unix timestamp. */
static uint64_t iso_date_from_de(const uint8_t *d, int high_sierra)
{
    return isofs_date_to_unix(d, high_sierra ? ISO_DATE_HIGH_SIERRA : 0);
}

/* Free a mount structure. */
static void isofs_mount_destroy(isofs_mount_t *mnt)
{
    if (!mnt) return;
    if (mnt->owns_device) blockdev_release(&mnt->device);
    free(mnt);
}

/* Free a handle, releasing the mount when it is the last owner. */
static void isofs_handle_destroy(isofs_handle_t *h)
{
    if (!h) return;
    free(h->raw_de_buf);
    if (h->owns_mount && h->mount) isofs_mount_destroy(h->mount);
    free(h);
}

/* Find a child record by name, returning a copy of the record. */
static iso_directory_record_t *isofs_lookup_record(isofs_mount_t *mnt, uint32_t dir_block, uint64_t dir_size, const char *name, uint32_t *out_block, uint32_t *out_offset)
{
    uint8_t *buf;
    uint32_t block_size = mnt->block_size;
    uint64_t pos        = 0;
    if (!mnt || block_size == 0 || (block_size & (block_size - 1)) != 0 || block_size > 4096) return NULL;

    buf = malloc(block_size);
    if (!buf) return NULL;

    uint8_t cross_buf[512];

    while (pos < dir_size) {
        uint32_t blk = dir_block + (uint32_t)(pos / block_size);
        uint32_t off = (uint32_t)(pos % block_size);

        if (isofs_read_block(mnt, blk, buf, block_size) != EOK) {
            free(buf);
            return NULL;
        }

        iso_directory_record_t *de     = (iso_directory_record_t *)(buf + off);
        uint8_t                 de_len = de->length;

        if (de_len == 0) {
            pos = (pos + block_size) & ~(uint64_t)(block_size - 1);
            continue;
        }

        uint32_t total = sizeof(iso_directory_record_t) + de->name_len[0];

        /* handle record crossing a block boundary */
        if (off + de_len > block_size) {
            uint32_t frag1 = block_size - off;
            memcpy(cross_buf, de, frag1);
            if (isofs_read_block(mnt, blk + 1, buf, block_size) != EOK) {
                free(buf);
                return NULL;
            }
            memcpy(cross_buf + frag1, buf, de_len - frag1);
            de     = (iso_directory_record_t *)cross_buf;
            de_len = de->length;
            total  = sizeof(iso_directory_record_t) + de->name_len[0];
        }

        if (de_len < total) {
            pos += de_len;
            continue;
        }

        /* multi-extent entries are skipped in find */
        if (de->flags[0] & 0x80) {
            pos += de_len;
            continue;
        }

        /* check name */
        int   name_len = de->name_len[0];
        char  rr_name[256];
        int   match = 0;
        char *dpnt  = de->name;
        int   dlen  = name_len;

        /* skip . and .. */
        if (name_len == 1 && de->name[0] <= 1) {
            pos += de_len;
            continue;
        }

        if (mnt->rock_ridge) {
            int rr_len = isofs_rr_filename(de, rr_name, sizeof(rr_name), mnt);
            if (rr_len > 0) {
                dpnt = rr_name;
                dlen = rr_len;
            }
        } else {
            char xbuf[256];
            dlen = isofs_rr_translate_name(de, xbuf, sizeof(xbuf));
            dpnt = xbuf;
            memcpy(rr_name, xbuf, dlen + 1);
        }

        if (!(de->flags[0] & 1) || !mnt->hide) {
            if (dlen > 0 && (int)strlen(name) == dlen && !memcmp(dpnt, name, (size_t)dlen)) match = 1;
        }

        if (match) {
            if (out_block) *out_block = blk;
            if (out_offset) *out_offset = off;
            iso_directory_record_t *ret = malloc(de_len);
            if (ret) memcpy(ret, de, de_len);
            free(buf);
            return ret;
        }

        pos += de_len;
    }

    free(buf);
    return NULL;
}

/* Materialize a directory's records as VFS child nodes. */
static int isofs_load_directory(vfs_node_t node)
{
    isofs_handle_t *h = node ? node->handle : NULL;

    if (!node || !h || !h->is_dir || !h->mount) return -EINVAL;
    if (node->visited) return EOK;

    isofs_mount_t *mnt        = h->mount;
    uint32_t       block_size = mnt->block_size;
    uint32_t       dir_block  = h->first_extent;
    uint64_t       pos        = 0;
    if (block_size == 0 || (block_size & (block_size - 1)) != 0 || block_size > 4096) return -EINVAL;

    uint8_t *buf = malloc(block_size);
    if (!buf) return -ENOMEM;

    /* temporary buffer for records that cross block boundaries */
    uint8_t cross_buf[512];

    while (pos < h->size) {
        uint32_t blk = dir_block + (uint32_t)(pos / block_size);
        uint32_t off = (uint32_t)(pos % block_size);

        if (isofs_read_block(mnt, blk, buf, block_size) != EOK) break;

        iso_directory_record_t *de     = (iso_directory_record_t *)(buf + off);
        uint8_t                 de_len = de->length;

        if (de_len == 0) {
            pos = (pos + block_size) & ~(uint64_t)(block_size - 1);
            continue;
        }

        uint32_t total = sizeof(iso_directory_record_t) + de->name_len[0];

        /* handle record crossing a block boundary */
        if (off + de_len > block_size) {
            uint32_t frag1 = block_size - off;
            memcpy(cross_buf, de, frag1);
            if (isofs_read_block(mnt, blk + 1, buf, block_size) != EOK) break;
            memcpy(cross_buf + frag1, buf, de_len - frag1);
            de     = (iso_directory_record_t *)cross_buf;
            de_len = de->length;
            total  = sizeof(iso_directory_record_t) + de->name_len[0];
        }

        if (de_len < total) {
            pos += de_len;
            continue;
        }

        /* skip multi-extent continuation entries */
        if (de->flags[0] & 0x80) {
            pos += de_len;
            continue;
        }

        /* skip . and .. */
        if (de->name_len[0] == 1 && de->name[0] <= 1) {
            pos += de_len;
            continue;
        }

        /* Hide hidden / associated files if requested */
        if (mnt->hide && (de->flags[0] & 1)) {
            pos += de_len;
            continue;
        }
        if (!mnt->showassoc && (de->flags[0] & 4)) {
            pos += de_len;
            continue;
        }

        /* determine the visible name */
        char name_buf[256];
        int  dlen;
        int  is_dir = (de->flags[0] & 2) != 0;

        if (mnt->rock_ridge) {
            dlen = isofs_rr_filename(de, name_buf, sizeof(name_buf), mnt);
            if (dlen <= 0) dlen = isofs_rr_translate_name(de, name_buf, sizeof(name_buf));
        } else {
            dlen = isofs_rr_translate_name(de, name_buf, sizeof(name_buf));
        }

        if (dlen == 0) {
            pos += de_len;
            continue;
        }
        name_buf[dlen] = '\0';

        /* skip duplicates */
        if (vfs_do_search(node, name_buf)) {
            pos += de_len;
            continue;
        }

        /* allocate VFS node */
        vfs_node_t      child = vfs_node_alloc(node, name_buf);
        isofs_handle_t *ch    = calloc(1, sizeof(isofs_handle_t));

        if (!child || !ch) {
            free(ch);
            if (child) {
                node->child = clist_delete(node->child, child);
                vfs_free(child);
            }
            pos += de_len;
            continue;
        }

        ch->mount         = mnt;
        ch->is_dir        = is_dir;
        ch->first_extent  = isonum_733(de->extent) + isonum_711(&de->ext_attr_length);
        ch->size          = isonum_733(de->size);
        ch->extent_block  = blk;
        ch->extent_offset = off;
        ch->raw_de_buf    = malloc(de_len);
        if (ch->raw_de_buf) {
            memcpy(ch->raw_de_buf, de, de_len);
        } else {
            plogk("isofs: raw_de malloc %u failed for %s\n", de_len, child->name);
        }
        ch->raw_de = (iso_directory_record_t *)ch->raw_de_buf;

        /* parse Rock Ridge if available */
        if (mnt->rock_ridge && ch->raw_de) isofs_rr_parse_inode(ch->raw_de, ch, mnt);

        if (mnt->cruft) ch->size &= 0x00ffffff;

        child->handle = ch;
        if (is_dir) {
            child->type = file_dir;
        } else if (ch->is_symlink) {
            child->type = file_symlink;
        } else {
            child->type = file_none;
        }
        isofs_apply_attrs(child, ch);
        child->size  = ch->size;
        child->blksz = mnt->block_size;
        child->inode = ((uint64_t)blk << 32) | off;

        /* timestamps */
        uint64_t ts       = iso_date_from_de(de->date, mnt->high_sierra);
        child->createtime = ts;
        child->readtime   = ts;
        child->writetime  = ts;

        pos += de_len;
    }

    free(buf);
    node->visited = 1;
    return EOK;
}

/* Read a symlink target, delegating to the Rock Ridge parser. */
static int isofs_read_symlink(isofs_handle_t *h, char *buf, size_t bufsize)
{
    if (!h || !h->is_symlink || !h->raw_de || !h->mount) return -EINVAL;
    return isofs_rr_symlink(h->raw_de, h->mount, buf, (int)bufsize);
}

/* Mount an ISO 9660 volume, parsing its volume and root descriptors. */
static int isofs_vfs_mount_impl(const char *src, vfs_node_t node, const char *options, int remount)
{
    int             status;
    isofs_mount_t  *mnt;
    isofs_handle_t *root_h;

    if (remount) {
        if (!node || !node->handle) return -EINVAL;
        isofs_handle_t *h = node->handle;
        if (!h->mount) return -EINVAL;
        status = isofs_parse_options(options, h->mount);
        if (status != EOK) return status;
        isofs_reapply_attrs(node);
        return EOK;
    }
    if (!src || !node) return -EINVAL;

    mnt = calloc(1, sizeof(isofs_mount_t));
    if (!mnt) return -ENOMEM;

    status = isofs_parse_options(options, mnt);
    if (status != EOK) {
        free(mnt);
        return status;
    }
    mnt->rock_offset = -1;

    status = devtmpfs_open_block_device(src, &mnt->device);
    if (status == -ENOENT) status = blockdev_open_name(src, &mnt->device);
    if (status != EOK) {
        plogk("isofs: %s: block device open failed (%d)\n", src ? src : "?", status);
        free(mnt);
        return status;
    }
    mnt->owns_device   = 1;
    mnt->rr_read_block = isofs_rr_read_block;
    mnt->rr_read_ctx   = mnt;

    /* Determine block size from ATAPI device */
    mnt->block_size = mnt->device.sector_size;
    if (mnt->block_size < 2048) mnt->block_size = 2048;
    if (mnt->block_size > 4096) mnt->block_size = 2048;

    switch (mnt->block_size) {
        case 512 :
            mnt->block_bits = 9;
            break;
        case 1024 :
            mnt->block_bits = 10;
            break;
        case 2048 :
            mnt->block_bits = 11;
            break;
        case 4096 :
            mnt->block_bits = 12;
            break;
        default :
            mnt->block_bits = 11;
            mnt->block_size = 2048;
            break;
    }

    /* Read volume descriptors starting at LBA 16 */
    uint8_t                   vd_buf[2048];
    iso_primary_descriptor_t *pri      = NULL;
    iso_primary_descriptor_t *pri_copy = NULL;
    int                       found    = 0;

    for (uint32_t blk = 16; blk < 100; blk++) {
        if (isofs_read_block(mnt, blk, vd_buf, sizeof(vd_buf)) != EOK) {
            isofs_mount_destroy(mnt);
            free(pri_copy);
            return -EIO;
        }

        iso_volume_descriptor_t *vd = (iso_volume_descriptor_t *)vd_buf;

        if (strncmp(vd->id, ISO_STANDARD_ID, 5) == 0) {
            if (vd->type == ISO_VD_END) break;
            if (vd->type == ISO_VD_PRIMARY) {
                if (!pri_copy) {
                    pri_copy = malloc(sizeof(iso_primary_descriptor_t));
                    if (!pri_copy) {
                        isofs_mount_destroy(mnt);
                        return -ENOMEM;
                    }
                    memcpy(pri_copy, vd_buf, sizeof(iso_primary_descriptor_t));
                    pri   = pri_copy;
                    found = 1;
                }
            }
        }
    }

    if (!found || !pri) {
        isofs_mount_destroy(mnt);
        free(pri_copy);
        return -EINVAL;
    }

    /* Extract metadata from primary descriptor */
    mnt->vol_space_size  = isonum_733(pri->volume_space_size);
    uint32_t logical_blk = isonum_723(pri->logical_block_size);

    if (logical_blk < mnt->block_size) {
        isofs_mount_destroy(mnt);
        free(pri_copy);
        return -EINVAL;
    }

    /* Use logical block size from the descriptor */
    if (logical_blk != mnt->block_size) {
        mnt->block_size = logical_blk;
        switch (mnt->block_size) {
            case 512 :
                mnt->block_bits = 9;
                break;
            case 1024 :
                mnt->block_bits = 10;
                break;
            case 2048 :
                mnt->block_bits = 11;
                break;
            case 4096 :
                mnt->block_bits = 12;
                break;
            default :
                isofs_mount_destroy(mnt);
                free(pri_copy);
                return -EINVAL;
        }
    }

    /* Read root directory record */
    iso_directory_record_t *root_de = (iso_directory_record_t *)pri->root_directory_record;

    mnt->first_data_zone = isonum_733(root_de->extent) + isonum_711(&root_de->ext_attr_length);
    mnt->high_sierra     = 0;

    /* Build root handle */
    root_h = calloc(1, sizeof(isofs_handle_t));
    if (!root_h) {
        isofs_mount_destroy(mnt);
        free(pri_copy);
        return -ENOMEM;
    }

    root_h->mount        = mnt;
    root_h->owns_mount   = 1;
    root_h->is_dir       = 1;
    root_h->first_extent = mnt->first_data_zone;
    root_h->size         = isonum_733(root_de->size);
    root_h->raw_de_buf   = malloc(sizeof(pri->root_directory_record));
    if (root_h->raw_de_buf) memcpy(root_h->raw_de_buf, root_de, sizeof(pri->root_directory_record));
    root_h->raw_de = (iso_directory_record_t *)root_h->raw_de_buf;

    /* Root directory record timestamp, saved before freeing the PVD copy. */
    uint64_t root_ts = iso_date_from_de(root_de->date, 0);

    /* Free the PVD copy. */
    free(pri_copy);
    pri_copy = NULL;

    /* Prefer the root directory's "." record, which carries Rock Ridge entries. */
    if (mnt->rock_ridge) {
        uint8_t *root_block = malloc(mnt->block_size);
        if (root_block) {
            if (isofs_read_block(mnt, mnt->first_data_zone, root_block, mnt->block_size) == EOK) {
                iso_directory_record_t *dot     = (iso_directory_record_t *)root_block;
                uint32_t                dot_len = dot->length;
                uint32_t                dot_min = (uint32_t)sizeof(iso_directory_record_t) + dot->name_len[0];
                if (dot_len >= dot_min && dot_len <= mnt->block_size && dot->name_len[0] == 1 && dot->name[0] == 0) {
                    uint8_t *copy = malloc(dot_len);
                    if (copy) {
                        memcpy(copy, dot, dot_len);
                        free(root_h->raw_de_buf);
                        root_h->raw_de_buf = copy;
                        root_h->raw_de     = (iso_directory_record_t *)copy;
                        root_ts            = iso_date_from_de(dot->date, mnt->high_sierra);
                    }
                }
            }
            free(root_block);
        }
    }

    /* Parse Rock Ridge for root */
    if (mnt->rock_ridge && root_h->raw_de) isofs_rr_parse_inode(root_h->raw_de, root_h, mnt);

    /* Fill VFS node */
    node->handle     = root_h;
    node->type       = file_dir;
    node->size       = root_h->size;
    node->blksz      = mnt->block_size;
    node->createtime = root_ts;
    node->readtime   = root_ts;
    node->writetime  = root_ts;
    isofs_apply_attrs(node, root_h);

    /* Load root directory entries */
    if (isofs_load_directory(node) != EOK) {
        isofs_handle_destroy(root_h);
        node->handle = NULL;
        return -EIO;
    }
    return EOK;
}

/* Unmount and destroy the isofs handle. */
static void isofs_vfs_unmount(void *root)
{
    isofs_handle_destroy(root);
}

/* Bind a child VFS node to its directory record. */
static void isofs_vfs_open(void *parent, const char *name, vfs_node_t node)
{
    if (!parent || !node || !node->parent || node->handle) return;

    isofs_handle_t *p = node->parent->handle;
    if (!p || !p->mount || !p->is_dir) return;

    /* search the parent directory for this child's record */
    iso_directory_record_t *de = isofs_lookup_record(p->mount, p->first_extent, p->size, name, NULL, NULL);
    if (!de) return;

    isofs_handle_t *h = calloc(1, sizeof(isofs_handle_t));
    if (!h) {
        free(de);
        return;
    }

    h->mount        = p->mount;
    h->is_dir       = (de->flags[0] & 2) != 0;
    h->first_extent = isonum_733(de->extent) + isonum_711(&de->ext_attr_length);
    h->size         = isonum_733(de->size);
    h->raw_de_buf   = (uint8_t *)de;
    h->raw_de       = de;

    if (p->mount->rock_ridge) isofs_rr_parse_inode(de, h, p->mount);
    if (p->mount->cruft) h->size &= 0x00ffffff;

    node->handle = h;
    if (h->is_dir) {
        node->type = file_dir;
    } else if (h->is_symlink) {
        node->type = file_symlink;
    } else {
        node->type = file_none;
    }
    isofs_apply_attrs(node, h);
    node->size  = h->size;
    node->blksz = p->mount->block_size;

    uint64_t ts      = iso_date_from_de(de->date, p->mount->high_sierra);
    node->createtime = ts;
    node->readtime   = ts;
    node->writetime  = ts;

    if (h->is_dir) isofs_load_directory(node);
}

/* Read file data from the extent backing the record. */
static size_t isofs_vfs_read(void *file, void *addr, size_t offset, size_t size)
{
    isofs_handle_t *h = file;

    if (!h || !addr || !h->mount || h->is_dir || h->is_symlink) return 0;
    if (offset >= h->size) return 0;

    isofs_mount_t *mnt   = h->mount;
    uint32_t       bsz   = mnt->block_size;
    uint64_t       start = ((uint64_t)h->first_extent * bsz) + offset;
    uint32_t       len   = (uint32_t)((offset + size > h->size) ? (h->size - offset) : size);

    if (isofs_read_bytes(mnt, start, addr, len) != EOK) return 0;
    return len;
}

/* Read a symlink target through the handle's record. */
static size_t isofs_vfs_readlink(vfs_node_t node, void *addr, size_t offset, size_t size)
{
    isofs_handle_t *h = node ? node->handle : NULL;
    char            buf[4096];
    int             len;

    if (!h || !h->is_symlink || offset > 0) return 0;
    len = isofs_read_symlink(h, buf, sizeof(buf));
    if (len <= 0) return 0;

    size_t copy = (size_t)len < size ? (size_t)len : size;
    memcpy(addr, buf, copy);
    return copy;
}

/* Load a directory's children on first stat. */
static int isofs_vfs_stat(void *file, vfs_node_t node)
{
    isofs_handle_t *h = file;

    if (!h || !node) return -EINVAL;
    isofs_apply_attrs(node, h);
    if (h->is_dir && !node->visited) return isofs_load_directory(node);
    return EOK;
}

/* Read-only ISO 9660 volumes report no mutable file flags. */
static int isofs_vfs_getflags(vfs_node_t node, uint32_t *flags)
{
    (void)node;
    if (!flags) return -EINVAL;
    *flags = 0;
    return EOK;
}

/* ISO 9660 file flags cannot be changed. */
static int isofs_vfs_setflags(vfs_node_t node, uint32_t flags)
{
    (void)node;
    (void)flags;
    return -EROFS;
}

/* Duplicate a VFS node with its metadata. */
static vfs_node_t isofs_vfs_dup(vfs_node_t node)
{
    vfs_node_t copy;

    if (!node) return NULL;

    copy = vfs_node_alloc(node->parent, node->name);
    if (!copy) return NULL;

    copy->type        = node->type;
    copy->size        = node->size;
    copy->realsize    = node->realsize;
    copy->blksz       = node->blksz;
    copy->permissions = node->permissions;
    copy->owner       = node->owner;
    copy->group       = node->group;
    copy->nlink       = node->nlink;
    if (node->linkname) {
        copy->linkname = strdup(node->linkname);
        if (!copy->linkname) plogk("isofs: linkname strdup failed.\n");
    } else
        copy->linkname = NULL;
    copy->createtime = node->createtime;
    copy->readtime   = node->readtime;
    copy->writetime  = node->writetime;
    return copy;
}

/* Free a handle and its record copy. */
static int isofs_vfs_free(void *handle)
{
    isofs_handle_t *h = handle;
    if (!h) return EOK;
    free(h->raw_de_buf);
    h->raw_de_buf = NULL;
    h->raw_de     = NULL;
    if (h->owns_mount && h->mount) isofs_mount_destroy(h->mount);
    free(h);
    return EOK;
}

/* Report the ISO volume size; optical media is always full and read-only. */
static int isofs_vfs_statfs(vfs_node_t node, vfs_statfs_info_t *info)
{
    isofs_handle_t *h = node ? node->handle : NULL;
    if (!h || !h->mount || !info) return -EINVAL;

    info->block_size   = h->mount->block_size;
    info->total_blocks = h->mount->vol_space_size;
    info->free_blocks  = 0;
    info->total_files  = 0;
    info->free_files   = 0;
    return EOK;
}

/* Mount an ISO 9660 volume with default options. */
static int isofs_vfs_mount(const char *src, vfs_node_t node)
{
    return isofs_vfs_mount_impl(src, node, NULL, 0);
}

/* Parse ISO 9660 mount options and remount the volume. */
static int isofs_vfs_mount_options(vfs_node_t node, const char *src, const char *options, bool remount)
{
    return isofs_vfs_mount_impl(src, node, options, remount);
}

static struct vfs_callback isofs_callbacks = {
    .mount         = isofs_vfs_mount,
    .mount_options = isofs_vfs_mount_options,
    .unmount       = isofs_vfs_unmount,
    .open          = isofs_vfs_open,
    .close         = vfs_stub_close,
    .read          = isofs_vfs_read,
    .write         = vfs_stub_write,
    .readlink      = isofs_vfs_readlink,
    .mkdir         = vfs_stub_mk_readonly,
    .mkfile        = vfs_stub_mk_readonly,
    .link          = vfs_stub_mk_readonly,
    .symlink       = vfs_stub_mk_readonly,
    .stat          = isofs_vfs_stat,
    .ioctl         = vfs_stub_ioctl_notty,
    .dup           = isofs_vfs_dup,
    .poll          = vfs_poll_all,
    .free          = isofs_vfs_free,
    .del           = vfs_stub_del_readonly,
    .rename        = vfs_stub_rename_readonly,
    .statfs        = isofs_vfs_statfs,
    .getflags      = isofs_vfs_getflags,
    .setflags      = isofs_vfs_setflags,
};

/* Register the isofs filesystem with the VFS layer. */
void isofs_regist(void)
{
    isofs_fs_id = vfs_regist_fs_flags("isofs", &isofs_callbacks, VFS_FS_READONLY);
    if (!(isofs_fs_id & ERRNO_MASK)) plogk("isofs: Filesystem registered (fsid=%d)\n", isofs_fs_id);
    if (isofs_fs_id & ERRNO_MASK) {
        plogk("isofs: Register error (%d)\n", isofs_fs_id);
        return;
    }
}

#endif
