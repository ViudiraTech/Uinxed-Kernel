/*
 *
 *      ntfs_jnl.c
 *      New Technology File System - write-ahead transaction log in $LogFile
 *
 *      2026/12/20 MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/ntfs/ntfs.h>
#include <fs/ntfs/ntfs_index.h>
#include <fs/ntfs/ntfs_jnl.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/byteorder.h>
#include <mem/heap.h>

#if CONFIG_NTFS_FS

/* UTF-16LE names stored in the LFS client and open attribute records. */
static const uint8_t ntfs_jnl_client_name[] = {'N', 0, 'T', 0, 'F', 0, 'S', 0};
static const uint8_t ntfs_jnl_index_name[]  = {'$', 0, 'I', 0, '3', 0, '0', 0};

/* Translate a VCN to an LCN, rejecting holes and arithmetic overflow. */
static int64_t ntfs_jnl_map_cluster(uint64_t cluster, int n, const int64_t *v, const int64_t *l, const int64_t *r)
{
    for (int i = 0; i < n; i++) {
        if (cluster < (uint64_t)v[i] || cluster >= (uint64_t)(v[i] + r[i])) continue;
        uint64_t delta = cluster - v[i];
        if (l[i] < 0 || delta > (UINT64_MAX >> 1) - (uint64_t)l[i]) return -1;
        return l[i] + (int64_t)delta;
    }
    return -1;
}

/* Check whether a target cluster belongs to $LogFile itself. */
static int ntfs_jnl_in_log(const ntfs_journal_t *j, uint64_t lcn)
{
    for (int i = 0; i < j->runs; i++)
        if (lcn >= (uint64_t)j->lcn[i] && lcn < (uint64_t)(j->lcn[i] + j->run[i])) return 1;
    return 0;
}

/* Identify the unnamed $DATA stream of $MFT. */
static int ntfs_jnl_is_mft(const ntfs_jnl_stream_t *s)
{
    return !(s->ref & NTFS_JNL_REF_MASK) && s->type == AT_DATA;
}

/* Return the number of bytes of $MFT covered by $MFTMirr. */
static uint64_t ntfs_jnl_mirror_size(const ntfs_mount_t *m)
{
    return m->cluster_size > 4 * m->mft_size ? m->cluster_size : 4 * m->mft_size;
}

/* Convert a stream slot to its byte offset in the open attribute table. */
static uint16_t ntfs_jnl_attr_id(unsigned slot)
{
    return 24 + (slot * NTFS_JNL_OAT_ENTRY_SIZE);
}

/* Decode the eight-byte units in an LSN into a byte offset in $LogFile. */
static uint32_t ntfs_jnl_lsn_offset(const ntfs_journal_t *j, uint64_t lsn)
{
    return (uint32_t)((lsn & ((1ULL << j->bits) - 1)) << 3);
}

/* Check that the LSN leaves room for a complete header in the record area. */
static int ntfs_jnl_valid_lsn(const ntfs_journal_t *j, uint64_t lsn, uint32_t first)
{
    uint32_t off = ntfs_jnl_lsn_offset(j, lsn);
    return off >= first && off < j->size && off % NTFS_LFS_PAGE_SIZE >= NTFS_LFS_DATA_OFFSET && off % NTFS_LFS_PAGE_SIZE <= NTFS_LFS_PAGE_SIZE - NTFS_LFS_HEADER_SIZE;
}

/* Transfer a log page across cluster and run boundaries without re-entering fs_txn. */
static int ntfs_jnl_page_io(ntfs_journal_t *j, uint32_t pos, int write)
{
    ntfs_mount_t *m = j->mnt;
    if (pos > j->size - NTFS_LFS_PAGE_SIZE || pos % NTFS_LFS_PAGE_SIZE) return -EIO;
    for (uint32_t done = 0; done < NTFS_LFS_PAGE_SIZE;) {
        uint32_t off = (pos + done) & m->cluster_mask;
        int64_t  lcn = ntfs_jnl_map_cluster((pos + done) >> m->cluster_bits, j->runs, j->vcn, j->lcn, j->run);
        if (lcn <= 0 || lcn >= m->nr_clusters) return -EIO;
        uint64_t disk = ((uint64_t)lcn << m->cluster_bits) + off;
        uint32_t n    = m->cluster_size - off;
        if (n > NTFS_LFS_PAGE_SIZE - done) n = NTFS_LFS_PAGE_SIZE - done;
        int ret = write ? blockdev_write_bytes(&m->dev, disk, j->page + done, n) : blockdev_read_bytes(&m->dev, disk, j->page + done, n);
        if (ret) return ret;
        done += n;
    }
    return 0;
}

/* Apply update sequence protection before writing a restart or record page. */
static int ntfs_jnl_write_page(ntfs_journal_t *j, uint32_t pos, uint16_t usa)
{
    store_le16(j->page + 4, usa);
    store_le16(j->page + 6, 9);
    if (j->state.usn >= 0xfffe) j->state.usn = 0;
    store_le16(j->page + usa, j->state.usn++);
    if (ntfs_record_pack(j->mnt, j->page, NTFS_LFS_PAGE_SIZE)) return -EIO;
    return ntfs_jnl_page_io(j, pos, 1);
}

/* Verify the RCRD signature and restore the protected sector trailers. */
static int ntfs_jnl_read_record_page(ntfs_journal_t *j, uint32_t pos)
{
    int ret = ntfs_jnl_page_io(j, pos, 0);
    if (ret) return ret;
    if (memcmp(j->page, "RCRD", 4) != 0 || load_le16(j->page + 4) != 40 || ntfs_record_unpack(j->mnt, j->page, NTFS_LFS_PAGE_SIZE)) return -EIO;
    return 0;
}

/* Read a preimage or replay an update across its mapped clusters. */
static int ntfs_jnl_update_io(ntfs_journal_t *j, ntfs_jnl_update_t *u, uint8_t *data, int write)
{
    ntfs_mount_t *m    = j->mnt;
    uint32_t      done = 0, off = u->offset & m->cluster_mask;
    for (unsigned i = 0; i < u->count; i++) {
        uint64_t disk = (u->lcn[i] << m->cluster_bits) + off;
        uint32_t n    = m->cluster_size - off;
        if (n > u->size - done) n = u->size - done;
        int ret = write ? blockdev_write_bytes(&m->dev, disk, data + done, n) : blockdev_read_bytes(&m->dev, disk, data + done, n);
        if (ret) return ret;
        done += n;
        off = 0;
    }
    return done == u->size ? 0 : -EIO;
}

/* Validate one RSTR page and decode its NTFS client entry. */
static int ntfs_jnl_parse_restart(ntfs_journal_t *j, ntfs_jnl_restart_t *s)
{
    uint8_t *p = j->page;
    if (memcmp(p, "RSTR", 4) != 0 || load_le16(p + 4) < 30 || ntfs_record_unpack(j->mnt, p, NTFS_LFS_PAGE_SIZE)) return -EINVAL;

    uint32_t ro = load_le16(p + 24);
    s->usn      = load_le16(p + load_le16(p + 4));
    if (load_le32(p + 16) != NTFS_LFS_PAGE_SIZE || load_le32(p + 20) != NTFS_LFS_PAGE_SIZE || (ro & 7) || ro < load_le16(p + 4) + 18U || ro > NTFS_LFS_PAGE_SIZE - 48 || load_le16(p + 28) != 1
        || load_le16(p + 26) != 1)
        return -EINVAL;

    uint8_t *a  = p + ro;
    uint32_t co = load_le16(a + 22), len = load_le16(a + 20);
    if (len > NTFS_LFS_PAGE_SIZE - ro || co < 48 || (co & 7) || co + 160 > len || load_le16(a + 8) != 1 || load_le16(a + 10) != 0xffff || load_le16(a + 12) != 0 || load_le32(a + 16) != 64 - j->bits
        || load_le64(a + 24) != j->size || load_le16(a + 36) != NTFS_LFS_HEADER_SIZE || load_le16(a + 38) != NTFS_LFS_DATA_OFFSET)
        return -EINVAL;

    uint8_t *c = a + co;
    if (load_le32(c + 16) != 0xffffffffU || load_le32(c + 28) != 8 || memcmp(c + 32, ntfs_jnl_client_name, 8) != 0) return -EINVAL;

    s->current  = load_le64(a);
    s->flags    = load_le16(a + 14);
    s->revision = load_le32(a + 40);
    s->client   = load_le16(c + 20);
    s->oldest   = load_le64(c);
    s->restart  = load_le64(c + 8);

    uint32_t first = 4 * NTFS_LFS_PAGE_SIZE;
    if ((s->flags & ~3U) || !ntfs_jnl_valid_lsn(j, s->current, first) || !ntfs_jnl_valid_lsn(j, s->restart, first) || s->oldest > s->restart || s->restart > s->current || !load_le32(a + 32)
        || load_le32(a + 32) > j->size)
        return -EINVAL;
    return 0;
}

/* Find the clean checkpoint by LSN in its regular page or either Windows tail copy. */
static int ntfs_jnl_check_clean_restart(ntfs_journal_t *j)
{
    uint32_t at     = ntfs_jnl_lsn_offset(j, j->state.restart);
    uint32_t within = at % NTFS_LFS_PAGE_SIZE, target = at - within;
    for (uint32_t slot = 1; slot < j->first / NTFS_LFS_PAGE_SIZE; slot++) {
        int ret = ntfs_jnl_page_io(j, slot == 1 ? target : slot * NTFS_LFS_PAGE_SIZE, 0);
        if (ret) return ret;
        if (memcmp(j->page, "RCRD", 4) != 0 || load_le16(j->page + 4) != 40 || ntfs_record_unpack(j->mnt, j->page, NTFS_LFS_PAGE_SIZE)) continue;
        if (slot > 1) {
            uint64_t dest = load_le64(j->page + 8);
            if (dest != target) continue;
        }

        uint8_t *h = j->page + within;
        if (load_le64(h) != j->state.restart || load_le32(h + 32) != NTFS_LFS_RESTART || load_le32(h + 28) != j->state.client || load_le32(h + 24) < 64) continue;
        if (slot == 2) j->next_tail = 3;
        return 0;
    }
    return -EOPNOTSUPP;
}

/* Select the newest valid restart copy or verify that the entire log is erased. */
static int ntfs_jnl_select_restart(ntfs_journal_t *j)
{
    ntfs_jnl_restart_t copies[2] = {0};
    int                blank = 1, selected = -1;
    for (int i = 0; i < 2; i++) {
        int ret = ntfs_jnl_page_io(j, i * NTFS_LFS_PAGE_SIZE, 0);
        if (ret) return ret;

        /* A legacy UX header may coexist with a stale Windows copy. */
        if (!i && memcmp(j->page, "UXNTFSJ1", 8) == 0) return -EOPNOTSUPP;
        if (memcmp(j->page, "CHKD", 4) == 0) return -EOPNOTSUPP;

        /* Preserve LFS 2.0 Fast Startup state even on volumes without hiberfil.sys. */
        if (memcmp(j->page, "RSTR", 4) == 0 && (load_le16(j->page + 28) != 1 || load_le16(j->page + 26) != 1)) return -EOPNOTSUPP;
        for (unsigned k = 0; k < NTFS_LFS_PAGE_SIZE; k++)
            if (j->page[k] != 0xff) {
                blank = 0;
                break;
            }
        if (ntfs_jnl_parse_restart(j, &copies[i])) continue;
        if (selected < 0 || copies[i].current > copies[selected].current || (copies[i].current == copies[selected].current && (int32_t)(copies[i].revision - copies[selected].revision) > 0))
            selected = i;
    }
    if (selected < 0) {
        /* Only a stream filled entirely with FF is safe to initialize. */
        if (!blank) return -EOPNOTSUPP;
        for (uint32_t off = 2 * NTFS_LFS_PAGE_SIZE; off < j->size; off += NTFS_LFS_PAGE_SIZE) {
            int ret = ntfs_jnl_page_io(j, off, 0);
            if (ret) return ret;
            for (unsigned k = 0; k < NTFS_LFS_PAGE_SIZE; k++)
                if (j->page[k] != 0xff) return -EOPNOTSUPP;
        }
        j->state.flags = NTFS_LFS_CLEAN;
    } else {
        j->preferred = selected;
        j->state     = copies[selected];
    }
    j->first = 4 * NTFS_LFS_PAGE_SIZE;
    if (j->size < j->first + (48 * NTFS_LFS_PAGE_SIZE)) return -EOPNOTSUPP;
    j->next_tail = 2;
    if (j->state.current && (j->state.flags & NTFS_LFS_CLEAN)) return ntfs_jnl_check_clean_restart(j);
    return 0;
}

/* Load the runlist of the fully initialized, unnamed $LogFile data stream. */
static int ntfs_jnl_open_stream(ntfs_journal_t *j, uint8_t *rec)
{
    ntfs_mount_t *m = j->mnt;
    for (uint32_t at = load_le16(rec + 20); at + 24 <= m->mft_size;) {
        uint8_t *a   = rec + at;
        uint32_t len = load_le32(a + 4);
        if (load_le32(a) == AT_END || len < 24 || len > m->mft_size - at || load_le32(a) == AT_ATTRIBUTE_LIST) break;
        if (load_le32(a) == AT_DATA && !a[9]) {
            if (len < 64 || a[8] != 1 || load_le16(a + 12) || load_le64(a + 16)) break;
            uint32_t mp    = load_le16(a + 32);
            uint64_t bytes = load_le64(a + 48);
            if (mp < 64 || mp >= len || bytes < 52ULL * NTFS_LFS_PAGE_SIZE || bytes > 0x80000000ULL || bytes % NTFS_LFS_PAGE_SIZE || bytes > load_le64(a + 40) || bytes != load_le64(a + 56)) break;
            j->runs = ntfs_runlist_parse(a + mp, len - mp, j->vcn, j->lcn, j->run, NTFS_JNL_MAX_RUNS);
            if (j->runs <= 0) break;
            for (int i = 0; i < j->runs; i++) {
                if (j->lcn[i] <= 0 || j->run[i] > m->nr_clusters - j->lcn[i]) return -EIO;
                for (int k = 0; k < i; k++)
                    if (j->lcn[i] < j->lcn[k] + j->run[k] && j->lcn[k] < j->lcn[i] + j->run[i]) return -EIO;
            }
            int last = j->runs - 1;
            if ((uint64_t)(j->vcn[last] + j->run[last]) != ((bytes + m->cluster_mask) >> m->cluster_bits)) break;
            j->size = bytes;
            j->bits = 0;
            for (uint64_t v = bytes >> 3; v; v >>= 1) j->bits++;
            return ntfs_jnl_select_restart(j);
        }
        at += len;
    }
    return -EOPNOTSUPP;
}

/* Check volume geometry and flags before opening the journal for recovery. */
int ntfs_jnl_open(ntfs_mount_t *m, ntfs_journal_t **out)
{
    uint16_t flags;
    if (!m || !out) return -EINVAL;

    *out = NULL;
    if (m->dev.read_only || m->sector_size != 512 || m->dev.sector_size != 512 || m->mft_size < 1024 || m->mft_size > NTFS_LFS_PAGE_SIZE || m->indx_size > NTFS_LFS_PAGE_SIZE || m->cluster_size < 512
        || m->nr_clusters <= 0 || (uint64_t)m->nr_clusters > m->dev.sector_count / (m->cluster_size / 512) || ntfs_get_volume_flags(m, &flags) || (flags & ~0x80U))
        return -EROFS;

    ntfs_journal_t *j   = calloc(1, sizeof(*j));
    uint8_t        *rec = malloc(m->mft_size);
    int             ret = -ENOMEM;

    if (!j || !rec) goto out;
    j->mnt = m;
    ret    = -EIO;
    if (ntfs_mft_read(m, 0, rec) || load_le32(rec) != MFT_MAGIC) goto out;
    j->mft_ref = (uint64_t)load_le16(rec + 16) << 48;
    if (ntfs_mft_read(m, 6, rec) || load_le32(rec) != MFT_MAGIC) goto out;
    j->bitmap_ref = 6 | ((uint64_t)load_le16(rec + 16) << 48);
    if (ntfs_mft_read(m, 2, rec) || load_le32(rec) != MFT_MAGIC || !(load_le16(rec + 22) & 1)) goto out;
    ret = ntfs_jnl_open_stream(j, rec);
out:
    free(rec);
    if (ret)
        free(j);
    else
        *out = j;
    return ret;
}

/* Free the pending updates and reset the open attribute table. */
static void ntfs_jnl_clear_updates(ntfs_journal_t *j)
{
    while (j->head) {
        ntfs_jnl_update_t *u = j->head;
        j->head              = u->next;
        free(u);
    }
    j->tail         = NULL;
    j->nstreams     = 0;
    j->update_count = 0;
}

/* Discard in-memory transaction state and release the journal. */
void ntfs_jnl_close(ntfs_journal_t *j)
{
    if (j) ntfs_jnl_clear_updates(j);
    free(j);
}

/* Map a logical metadata change and retain the original bytes needed for undo. */
int ntfs_jnl_stage(ntfs_journal_t *j, uint64_t ref, uint32_t type, uint64_t offset, const uint8_t *data, size_t size, int count, const int64_t *vcn, const int64_t *lcn, const int64_t *run)
{
    ntfs_mount_t *m = j->mnt;
    if (!size || size > NTFS_LFS_PAGE_SIZE || offset > UINT64_MAX - size) return -EINVAL;
    if (!ref)
        ref = j->mft_ref;
    else if (ref == 6)
        ref = j->bitmap_ref;

    unsigned slot = 0;
    while (slot < j->nstreams && (j->streams[slot].ref != ref || j->streams[slot].type != type)) slot++;
    if (slot == NTFS_JNL_MAX_ATTRS) return -ENOSPC;
    if (slot == j->nstreams) j->streams[j->nstreams++] = (ntfs_jnl_stream_t) {ref, type};

    uint32_t nc = ((offset & m->cluster_mask) + size + m->cluster_mask) >> m->cluster_bits;
    if (nc > NTFS_JNL_MAX_LCNS) return -EOPNOTSUPP;
    int file = ntfs_jnl_is_mft(&j->streams[slot]), index = type == AT_INDEX_ALLOCATION;
    int deallocate = file && size >= 24 && !(load_le16(data + 22) & 1);

    /* Full FILE and INDX replacements are redo-only. Deallocation needs the old FILE image for undo. */
    int                before_image = deallocate || (!file && !index);
    ntfs_jnl_update_t *u            = calloc(1, sizeof(*u) + ((before_image ? 2 : 1) * size));

    if (!u) return -ENOMEM;
    u->size   = size;
    u->offset = offset;
    u->count  = nc;
    u->stream = slot;
    for (unsigned i = 0; i < nc; i++) {
        int64_t target = ntfs_jnl_map_cluster((offset >> m->cluster_bits) + i, count, vcn, lcn, run);
        if (target <= 0 || target >= m->nr_clusters || ntfs_jnl_in_log(j, target)) goto bad;
        u->lcn[i] = target;
    }

    memcpy(u->data, data, size);
    if (file || index) {
        if (size != (file ? m->mft_size : m->indx_size) || load_le32(data) != (index ? INDX_MAGIC : MFT_MAGIC) || ntfs_record_unpack(m, u->data, size)) goto bad;
    }
    if (before_image) {
        uint8_t *before = u->data + size;
        if (ntfs_jnl_update_io(j, u, before, 0)) goto bad;
        if (deallocate && (load_le32(before) != MFT_MAGIC || ntfs_record_unpack(m, before, size))) goto bad;
        u->undo = size;
    }

    /* Coalesce repeated writes to the same range, retaining the disk preimage. */
    for (ntfs_jnl_update_t *old = j->head; old; old = old->next) {
        if (old->stream == slot && old->offset == offset && old->size == size && memcmp(old->lcn, u->lcn, nc * sizeof(u->lcn[0])) == 0) {
            if (old->undo != u->undo) goto bad;
            memcpy(old->data, u->data, size);
            free(u);
            return 0;
        }
    }
    if (j->update_count >= NTFS_JNL_MAX_UPDATES) {
        free(u);
        return -ENOSPC;
    }
    j->update_count++;
    if (j->tail)
        j->tail->next = u;
    else
        j->head = u;
    j->tail = u;
    return 0;
bad:
    free(u);
    return -EIO;
}

/* Require each writeback sector to overlap a staged update or its $MFTMirr copy. */
static int ntfs_jnl_check_home(void *ctx, uint32_t id, uint64_t sector, const void *data, uint32_t flags)
{
    ntfs_journal_t *j    = ctx;
    ntfs_mount_t   *m    = j->mnt;
    uint64_t        disk = sector * 512;
    (void)id;
    (void)data;
    (void)flags;

    if (ntfs_jnl_in_log(j, disk >> m->cluster_bits)) return -EIO;
    for (ntfs_jnl_update_t *u = j->head; u; u = u->next) {
        if (ntfs_jnl_is_mft(&j->streams[u->stream]) && u->offset < ntfs_jnl_mirror_size(m) && m->mftmirr_lcn > 0) {
            uint64_t mirror = ((uint64_t)m->mftmirr_lcn << m->cluster_bits) + u->offset;
            if (disk >= mirror && disk - mirror < u->size) return 0;
        }
        uint32_t from = u->offset & m->cluster_mask;
        for (unsigned k = 0; k < u->count; k++) {
            if (u->lcn[k] != (disk >> m->cluster_bits)) continue;
            uint64_t pos = ((uint64_t)k * m->cluster_size) + (disk & m->cluster_mask);
            if (pos + 512 > from && pos < from + u->size) return 0;
        }
    }
    return -EIO;
}

/* Set the page LSN in the first sector of a staged FILE or INDX record. */
static int ntfs_jnl_stamp_home(ntfs_journal_t *j, uint64_t disk)
{
    for (fs_txn_buffer_t *b = j->mnt->active_transaction->buffers; b; b = b->next) {
        if (b->home_block == disk / 512) {
            store_le64(b->data + 8, j->last);
            return 0;
        }
    }
    return -EIO;
}

/* Include page-end padding when the next record header would straddle two pages. */
static uint32_t ntfs_jnl_account_record(uint32_t used, uint32_t size)
{
    uint32_t capacity = NTFS_LFS_PAGE_SIZE - NTFS_LFS_DATA_OFFSET;
    if (used % capacity > capacity - NTFS_LFS_HEADER_SIZE) used += capacity - (used % capacity);
    return used + NTFS_LFS_HEADER_SIZE + ntfs_align8(size);
}

/* Count the pages needed for the checkpoint, open attributes, updates and terminator. */
static uint32_t ntfs_jnl_transaction_pages(const ntfs_journal_t *j)
{
    uint32_t used = ntfs_jnl_account_record(0, NTFS_JNL_RESTART_SIZE);
    for (unsigned i = 0; i < j->nstreams; i++) used = ntfs_jnl_account_record(used, j->streams[i].type == AT_INDEX_ALLOCATION ? 88 : 80);
    for (ntfs_jnl_update_t *u = j->head; u; u = u->next) {
        used = ntfs_jnl_account_record(used, 32 + (u->count * 8) + ntfs_align8(u->size) + (ntfs_jnl_is_mft(&j->streams[u->stream]) ? 0 : ntfs_align8(u->undo)));
        if (used > 0xffffU * (NTFS_LFS_PAGE_SIZE - NTFS_LFS_DATA_OFFSET)) return 0;
    }
    used = ntfs_jnl_account_record(used, NTFS_JNL_FORGET_SIZE);
    return (used + NTFS_LFS_PAGE_SIZE - NTFS_LFS_DATA_OFFSET - 1) / (NTFS_LFS_PAGE_SIZE - NTFS_LFS_DATA_OFFSET);
}

/* Initialize the next RCRD header and reserve space for its update sequence array. */
static void ntfs_jnl_start_page(ntfs_journal_t *j)
{
    memset(j->page, 0, NTFS_LFS_PAGE_SIZE);
    memcpy(j->page, "RCRD", 4);
    store_le16(j->page + 20, j->page_count);
    store_le16(j->page + 22, ++j->page_index);
    j->used = NTFS_LFS_DATA_OFFSET;
}

/* Start after the last complete record and reserve space for the next checkpoint. */
static void ntfs_jnl_start_batch(ntfs_journal_t *j, uint32_t count)
{
    uint64_t cur    = j->state.current;
    uint32_t offset = ntfs_jnl_lsn_offset(j, cur);
    j->sequence     = cur ? cur >> j->bits : 1;
    j->pos          = cur ? ((offset / NTFS_LFS_PAGE_SIZE) + 1) * NTFS_LFS_PAGE_SIZE : j->first;

    /* The active LSN points to the ForgetTransaction header. Preserve its continuation until the clean restart is durable. */
    if (!(j->state.flags & NTFS_LFS_CLEAN) && j->pos - offset < NTFS_LFS_HEADER_SIZE + NTFS_JNL_FORGET_SIZE) j->pos += NTFS_LFS_PAGE_SIZE;
    if (j->pos >= j->size) {
        j->pos = j->first + (j->pos - j->size);
        j->sequence++;
    }
    j->pages_left = ((j->size - j->first) / NTFS_LFS_PAGE_SIZE) - 2;
    j->previous   = 0;
    j->page_index = 0;
    j->page_count = count;
    ntfs_jnl_start_page(j);
}

/* Write the packed page, mirror the last page to a tail slot and advance the ring. */
static int ntfs_jnl_finish_page(ntfs_journal_t *j)
{
    if (!j->pages_left) return -ENOSPC;
    j->pages_left--;

    /* Erased padding keeps checkpoint slack from resembling a zero-length record. */
    if (j->last_len == NTFS_JNL_RESTART_SIZE) memset(j->page + j->used, 0xff, NTFS_LFS_PAGE_SIZE - j->used);
    int ret = ntfs_jnl_write_page(j, j->pos, 40);
    if (ret) return ret;

    /* LFS 1.1 tail copies store the destination byte offset in place of LastLsn. */
    if (j->page_index == j->page_count) {
        store_le64(j->page + 8, j->pos);
        ret          = ntfs_jnl_page_io(j, j->next_tail * NTFS_LFS_PAGE_SIZE, 1);
        j->next_tail = j->next_tail == 2 ? 3 : 2;
        if (ret) return ret;
    }
    j->pos += NTFS_LFS_PAGE_SIZE;
    if (j->pos == j->size) {
        j->pos = j->first;
        if (j->sequence == (UINT64_MAX >> j->bits)) return -EOVERFLOW;
        j->sequence++;
    }
    ntfs_jnl_start_page(j);
    return 0;
}

/* Keep each LFS header on one page and split the client data across pages as needed. */
static int ntfs_jnl_append_record(ntfs_journal_t *j, uint32_t kind, uint8_t *data, uint32_t len, uint16_t flags)
{
    if (j->used > NTFS_LFS_PAGE_SIZE - NTFS_LFS_HEADER_SIZE) {
        int ret = ntfs_jnl_finish_page(j);
        if (ret) return ret;
    }
    if (j->sequence > (UINT64_MAX >> j->bits)) return -EOVERFLOW;

    j->last     = (j->sequence << j->bits) | ((j->pos + j->used) >> 3);
    j->last_len = len;
    uint8_t *h  = j->page + j->used;
    store_le64(h, j->last);

    if (kind == NTFS_LFS_RECORD) {
        store_le64(h + 8, j->previous);
        if (load_le16(data) != NTFS_JNL_FORGET) store_le64(h + 16, j->previous);
        store_le32(h + 36, NTFS_JNL_TX_ID);
        j->previous = j->last;
    } else {
        j->state.restart = j->last;
        store_le64(data + 8, j->last);
    }

    store_le32(h + 24, len);
    store_le16(h + 28, j->state.client);
    store_le32(h + 32, kind);
    j->used += NTFS_LFS_HEADER_SIZE;
    if (len > NTFS_LFS_PAGE_SIZE - j->used) flags |= NTFS_LFS_MULTI;

    store_le16(h + 40, flags);
    while (len) {
        store_le64(j->page + 8, j->last);
        uint32_t n = NTFS_LFS_PAGE_SIZE - j->used;
        if (n > len) n = len;
        memcpy(j->page + j->used, data, n);
        j->used += n;
        data += n;
        len -= n;
        if (len) {
            int ret = ntfs_jnl_finish_page(j);
            if (ret) return ret;
        }
    }
    j->used = ntfs_align8(j->used);

    /* LastEndLsn and NextRecordOffset describe only records that end on this page. */
    store_le32(j->page + 16, load_le32(j->page + 16) | 1);
    store_le16(j->page + 24, j->used);
    store_le64(j->page + 32, j->last);
    return 0;
}

/* Emit an empty NTFS checkpoint with the volume cluster size. */
static int ntfs_jnl_write_restart(ntfs_journal_t *j)
{
    uint8_t data[NTFS_JNL_RESTART_SIZE] = {0};
    store_le32(data, 1); /* 64-bit NTFS restart area, empty checkpoint tables */
    store_le32(data + 80, j->mnt->cluster_size);
    store_le32(data + 88, j->mnt->cluster_size);
    return ntfs_jnl_append_record(j, NTFS_LFS_RESTART, data, sizeof(data), 0);
}

/* Describe a metadata stream and include the $I30 name for index allocations. */
static int ntfs_jnl_write_open_attribute(ntfs_journal_t *j, unsigned slot)
{
    const ntfs_jnl_stream_t *s        = &j->streams[slot];
    uint8_t                  data[88] = {0}, *entry = data + 40;
    int                      index = s->type == AT_INDEX_ALLOCATION;

    store_le16(data, NTFS_JNL_OPEN_ATTRIBUTE);
    store_le16(data + 4, 40);
    store_le16(data + 6, NTFS_JNL_OAT_ENTRY_SIZE);
    store_le16(data + 8, 80);
    store_le16(data + 10, index ? 8 : 0);
    store_le16(data + 12, ntfs_jnl_attr_id(slot));

    if (index)
        store_le16(data + 22, j->mnt->indx_size / 512);
    else if (ntfs_jnl_is_mft(s))
        store_le16(data + 22, j->mnt->mft_size / 512);
    store_le64(data + 32, UINT64_MAX);
    store_le32(entry, 0xffffffffU);

    if (index) store_le32(entry + 4, j->mnt->indx_size);
    store_le32(entry + 8, s->type);
    store_le64(entry + 16, s->ref);
    store_le64(entry + 24, j->last);

    if (index) memcpy(data + 80, ntfs_jnl_index_name, 8);
    return ntfs_jnl_append_record(j, NTFS_LFS_RECORD, data, index ? 88 : 80, index ? 0 : NTFS_LFS_NO_UNDO);
}

/* Encode the target mapping and redo or undo data, then stamp the staged page LSN. */
static int ntfs_jnl_write_update(ntfs_journal_t *j, ntfs_jnl_update_t *u)
{
    ntfs_mount_t            *m    = j->mnt;
    const ntfs_jnl_stream_t *s    = &j->streams[u->stream];
    int                      file = ntfs_jnl_is_mft(s), index = s->type == AT_INDEX_ALLOCATION;
    int                      deallocate = file && u->undo;
    uint16_t                 op         = file ? NTFS_JNL_INITIALIZE_FILE : NTFS_JNL_UPDATE_NONRESIDENT;
    uint32_t                 size       = deallocate ? 0 : u->size;
    uint32_t                 redo = 32 + (u->count * 8), undo = redo + ntfs_align8(size);
    uint32_t                 bytes = undo + ntfs_align8(u->undo);
    uint8_t                 *p     = calloc(1, bytes);

    if (!p) return -ENOMEM;
    store_le16(p, deallocate ? NTFS_JNL_DEALLOCATE_FILE : op);
    store_le16(p + 2, u->undo ? op : 0);
    store_le16(p + 4, redo);
    store_le16(p + 6, size);
    store_le16(p + 8, undo);
    store_le16(p + 10, u->undo);
    store_le16(p + 12, ntfs_jnl_attr_id(u->stream));
    store_le16(p + 14, u->count);
    store_le16(p + 16, u->offset % 512);
    store_le16(p + 20, (u->offset & m->cluster_mask) / 512);
    store_le16(p + 22, (file || index) ? u->size / 512 : 0);
    store_le64(p + 24, u->offset >> m->cluster_bits);

    for (unsigned i = 0; i < u->count; i++) store_le64(p + 32 + (i * sizeof(u->lcn[0])), u->lcn[i]);
    memcpy(p + redo, u->data, size);
    memcpy(p + undo, u->data + u->size, u->undo);

    uint16_t flags = 0;
    if (deallocate)
        flags = NTFS_LFS_NO_REDO;
    else if (!u->undo)
        flags = NTFS_LFS_NO_UNDO;
    int ret = ntfs_jnl_append_record(j, NTFS_LFS_RECORD, p, bytes, flags);
    free(p);
    if (!ret && (file || index)) {
        ret = ntfs_jnl_stamp_home(j, (u->lcn[0] << m->cluster_bits) + (u->offset & m->cluster_mask));
        if (!ret && file && m->mftmirr_lcn > 0 && u->offset < ntfs_jnl_mirror_size(m)) ret = ntfs_jnl_stamp_home(j, ((uint64_t)m->mftmirr_lcn << m->cluster_bits) + u->offset);
    }
    return ret;
}

/* End the transaction with a ForgetTransaction record and an empty undo chain. */
static int ntfs_jnl_forget_transaction(ntfs_journal_t *j)
{
    uint8_t data[NTFS_JNL_FORGET_SIZE] = {0};
    store_le16(data, NTFS_JNL_FORGET);
    store_le16(data + 2, 1);
    store_le16(data + 4, sizeof(data));
    store_le16(data + 8, sizeof(data));
    store_le64(data + 32, UINT64_MAX);
    return ntfs_jnl_append_record(j, NTFS_LFS_RECORD, data, sizeof(data), NTFS_LFS_NO_REDO);
}

/* Flush each restart copy separately so one valid copy survives an interrupted write. */
static int ntfs_jnl_publish_restart(ntfs_journal_t *j, int clean)
{
    ntfs_jnl_restart_t *s = &j->state;
    s->current            = j->last;
    s->flags              = clean ? NTFS_LFS_CLEAN : 0;
    s->oldest             = s->restart;

    for (unsigned i = 0; i < 2; i++) {
        uint8_t *p = j->page, *a = p + 48, *c = a + 64;
        memset(p, 0, NTFS_LFS_PAGE_SIZE);
        memcpy(p, "RSTR", 4);
        store_le32(p + 16, NTFS_LFS_PAGE_SIZE);
        store_le32(p + 20, NTFS_LFS_PAGE_SIZE);
        store_le16(p + 24, 48);
        store_le16(p + 26, 1);
        store_le16(p + 28, 1);
        store_le64(a, s->current);
        store_le16(a + 8, 1);
        store_le16(a + 10, 0xffff);
        store_le16(a + 14, s->flags);
        store_le32(a + 16, 64 - j->bits);
        store_le16(a + 20, 224);
        store_le16(a + 22, 64);
        store_le64(a + 24, j->size);
        store_le32(a + 32, j->last_len);
        store_le16(a + 36, NTFS_LFS_HEADER_SIZE);
        store_le16(a + 38, NTFS_LFS_DATA_OFFSET);
        store_le32(a + 40, ++s->revision);
        store_le64(c, s->oldest);
        store_le64(c + 8, s->restart);
        store_le32(c + 16, 0xffffffffU);
        store_le16(c + 20, s->client);
        store_le32(c + 28, 8);
        memcpy(c + 32, ntfs_jnl_client_name, 8);

        unsigned target = 1 - j->preferred;
        int      ret    = ntfs_jnl_write_page(j, target * NTFS_LFS_PAGE_SIZE, 30);
        if (!ret) ret = blockdev_flush(&j->mnt->dev);
        if (ret) return ret;
        j->preferred = target;
    }
    return 0;
}

/* Flush an empty checkpoint before marking both restart copies clean. */
static int ntfs_jnl_clean_checkpoint(ntfs_journal_t *j)
{
    ntfs_jnl_start_batch(j, 1);
    int ret = ntfs_jnl_write_restart(j);
    if (!ret) ret = ntfs_jnl_finish_page(j);
    if (!ret) ret = blockdev_flush(&j->mnt->dev);
    if (!ret) ret = ntfs_jnl_publish_restart(j, 1);
    return ret;
}

/* Flush ordered data and the complete log batch before authorizing metadata writeback. */
static int ntfs_jnl_commit(void *ctx, uint32_t id)
{
    ntfs_journal_t *j = ctx;
    (void)id;
    int ret = blockdev_flush(&j->mnt->dev);

    if (ret || !j->head) return ret;
    if (!j->state.current) {
        /* Establish a durable checkpoint before the first transaction on an erased log. */
        ret = ntfs_jnl_clean_checkpoint(j);
        if (ret) return ret;
    }

    ntfs_jnl_start_batch(j, ntfs_jnl_transaction_pages(j));
    if (!j->page_count || j->page_count > NTFS_JNL_MAX_PAGES || j->page_count > j->pages_left) return -ENOSPC;
    ret = ntfs_jnl_write_restart(j);
    for (unsigned i = 0; i < j->nstreams && !ret; i++) ret = ntfs_jnl_write_open_attribute(j, i);
    for (ntfs_jnl_update_t *u = j->head; u && !ret; u = u->next) ret = ntfs_jnl_write_update(j, u);
    if (!ret) ret = ntfs_jnl_forget_transaction(j);
    if (!ret) ret = ntfs_jnl_finish_page(j);
    if (!ret) ret = blockdev_flush(&j->mnt->dev);
    if (!ret) ret = ntfs_jnl_publish_restart(j, 0);
    return ret;
}

/* Publish a clean checkpoint after fs_txn has flushed the home blocks. */
static int ntfs_jnl_checkpoint(void *ctx, uint32_t id)
{
    ntfs_journal_t *j = ctx;
    (void)id;
    if (!j->head) {
        ntfs_jnl_clear_updates(j);
        return 0;
    }
    int ret = ntfs_jnl_clean_checkpoint(j);
    ntfs_jnl_clear_updates(j);
    return ret;
}

/* Discard staged changes while preserving any durable replay point. */
static void ntfs_jnl_abort(void *ctx, uint32_t id, int error)
{
    (void)id;
    (void)error;
    ntfs_jnl_clear_updates(ctx);
}

/* Advance across the log boundary and verify the next page in the same batch. */
static int ntfs_jnl_next_replay_page(ntfs_journal_t *j)
{
    if (j->page_index >= j->page_count) return -EIO;
    j->pos += NTFS_LFS_PAGE_SIZE;
    if (j->pos == j->size) {
        j->pos = j->first;
        j->sequence++;
    }

    int ret = ntfs_jnl_read_record_page(j, j->pos);
    if (ret) return ret;
    if (load_le16(j->page + 20) != j->page_count || load_le16(j->page + 22) != ++j->page_index) return -EIO;
    j->used = NTFS_LFS_DATA_OFFSET;
    return 0;
}

/* Validate an open attribute record and rebuild its stream table entry. */
static int ntfs_jnl_decode_stream(ntfs_journal_t *j, const uint8_t *p, uint32_t len)
{
    if (j->head || j->nstreams == NTFS_JNL_MAX_ATTRS || len < 80 || load_le16(p + 2) || load_le16(p + 12) != ntfs_jnl_attr_id(j->nstreams) || load_le16(p + 4) != 40 || load_le16(p + 6) != 40
        || load_le16(p + 8) != 80 || load_le16(p + 14) || load_le32(p + 40) != 0xffffffffU)
        return -EOPNOTSUPP;

    ntfs_jnl_stream_t s = {load_le64(p + 56), load_le32(p + 48)};
    if (s.type == AT_INDEX_ALLOCATION) {
        if (len != 88 || load_le16(p + 10) != 8 || memcmp(p + 80, ntfs_jnl_index_name, 8) != 0 || load_le32(p + 44) != j->mnt->indx_size) return -EOPNOTSUPP;
    } else {
        if (len != 80 || load_le16(p + 10) || !((s.ref == j->mft_ref && (s.type == AT_BITMAP || s.type == AT_DATA)) || (s.ref == j->bitmap_ref && s.type == AT_DATA))) return -EOPNOTSUPP;
    }
    j->streams[j->nstreams++] = s;
    return 0;
}

/* Decode and queue a supported redo operation without writing to disk. */
static int ntfs_jnl_decode_update(ntfs_journal_t *j, const uint8_t *p, uint32_t len, uint64_t lsn)
{
    ntfs_mount_t *m    = j->mnt;
    unsigned      slot = 0;
    while (slot < j->nstreams && ntfs_jnl_attr_id(slot) != load_le16(p + 12)) slot++;
    if (slot == j->nstreams) return -EIO;

    ntfs_jnl_stream_t *s    = &j->streams[slot];
    int                file = ntfs_jnl_is_mft(s), index = s->type == AT_INDEX_ALLOCATION;
    uint32_t           size = load_le16(p + 6), nc = load_le16(p + 14), redo = load_le16(p + 4), undo = load_le16(p + 8), before = load_le16(p + 10);
    uint32_t           within     = (load_le16(p + 20) * 512U) + load_le16(p + 16);
    uint64_t           vcn        = load_le64(p + 24);
    int                deallocate = file && load_le16(p) == NTFS_JNL_DEALLOCATE_FILE;
    if (!deallocate && (load_le16(p + 2) != (before ? NTFS_JNL_UPDATE_NONRESIDENT : 0) || (file || index ? before != 0 : before != size))) return -EOPNOTSUPP;
    if (deallocate) {
        if (size || before != m->mft_size || load_le16(p + 2) != NTFS_JNL_INITIALIZE_FILE || undo != redo) return -EIO;
        size = before;
        undo += size;
        before = 0;
    }
    if ((!deallocate && load_le16(p) != (file ? NTFS_JNL_INITIALIZE_FILE : NTFS_JNL_UPDATE_NONRESIDENT)) || !size || size > NTFS_LFS_PAGE_SIZE || !nc || nc > NTFS_JNL_MAX_LCNS || redo != 32 + (8 * nc)
        || undo != redo + ntfs_align8(size) || (before && before != size) || undo + ntfs_align8(before) != len || load_le16(p + 18) || load_le16(p + 16) >= 512 || within >= m->cluster_size
        || nc != ((within + size + m->cluster_mask) >> m->cluster_bits) || vcn >= (uint64_t)m->nr_clusters)
        return -EOPNOTSUPP;

    uint64_t offset = (vcn << m->cluster_bits) + within;
    if (file && (size != m->mft_size || offset % size || load_le32(p + redo) != MFT_MAGIC || load_le32(p + redo + 28) != size || load_le32(p + redo + 44) != offset / size)) return -EIO;
    if (index && (size != m->indx_size || offset % size || load_le32(p + redo) != INDX_MAGIC)) return -EIO;

    ntfs_jnl_update_t *u = calloc(1, sizeof(*u) + size + before);
    if (!u) return -ENOMEM;

    u->size   = size;
    u->count  = nc;
    u->offset = offset;
    u->stream = slot;
    memcpy(u->data, p + redo, size);

    if (before) {
        u->undo = before;
        memcpy(u->data + size, p + undo, before);
    }
    if (deallocate) {
        uint16_t seq = load_le16(u->data + 16) + 1;
        store_le16(u->data + 16, seq ? seq : 1);
        store_le16(u->data + 18, 0);
        store_le16(u->data + 22, load_le16(u->data + 22) & ~1U);
    }
    if (file || index) {
        store_le64(u->data + 8, lsn);
        unsigned usa = load_le16(u->data + 4);
        if (usa < (file ? 48U : 40U) || load_le16(u->data + 6) != (size / 512) + 1 || (usa & 1) || usa + (2 * ((size / 512) + 1)) > 510) goto bad;
    }
    for (unsigned i = 0; i < nc; i++) {
        u->lcn[i] = load_le64(p + 32 + (i * sizeof(u->lcn[0])));
        if (!u->lcn[i] || u->lcn[i] >= (uint64_t)m->nr_clusters || ntfs_jnl_in_log(j, u->lcn[i])) goto bad;
    }
    if (j->tail)
        j->tail->next = u;
    else
        j->head = u;
    j->tail = u;
    return 0;
bad:
    free(u);
    return -EIO;
}

/* Follow the record chain from the restart LSN through the final ForgetTransaction. */
static int ntfs_jnl_read_batch(ntfs_journal_t *j, uint8_t *buf)
{
    uint64_t lsn = j->state.restart;
    j->pos       = ntfs_jnl_lsn_offset(j, lsn) - NTFS_LFS_DATA_OFFSET;
    j->sequence  = lsn >> j->bits;
    if (j->state.oldest != lsn || j->pos % NTFS_LFS_PAGE_SIZE || ntfs_jnl_read_record_page(j, j->pos)) return -EOPNOTSUPP;
    j->page_count = load_le16(j->page + 20);
    j->page_index = 1;
    j->used       = NTFS_LFS_DATA_OFFSET;
    if (!j->page_count || j->page_count > NTFS_JNL_MAX_PAGES || j->page_count > ((j->size - j->first) / NTFS_LFS_PAGE_SIZE) - 2 || load_le16(j->page + 22) != 1) return -EOPNOTSUPP;

    for (unsigned records = 0; records < NTFS_JNL_MAX_RECORDS; records++) {
        if (j->used > NTFS_LFS_PAGE_SIZE - NTFS_LFS_HEADER_SIZE && ntfs_jnl_next_replay_page(j)) return -EIO;
        uint8_t *h   = j->page + j->used;
        lsn          = (j->sequence << j->bits) | ((j->pos + j->used) >> 3);
        uint32_t len = load_le32(h + 24);
        if (load_le64(h) != lsn || lsn > j->state.current || load_le64(h + 8) != j->previous || load_le16(h + 28) != j->state.client || load_le16(h + 30)
            || load_le32(h + 32) != (records ? NTFS_LFS_RECORD : NTFS_LFS_RESTART) || load_le32(h + 36) != (records ? NTFS_JNL_TX_ID : 0) || len < 40 || len > 3 * NTFS_LFS_PAGE_SIZE || len % 8)
            return -EOPNOTSUPP;
        uint64_t undo  = load_le64(h + 16);
        uint16_t flags = load_le16(h + 40);
        j->used += NTFS_LFS_HEADER_SIZE;
        if (!!(flags & NTFS_LFS_MULTI) != (len > NTFS_LFS_PAGE_SIZE - j->used)) return -EIO;
        for (uint32_t done = 0; done < len;) {
            uint32_t n = NTFS_LFS_PAGE_SIZE - j->used;
            if (n > len - done) n = len - done;
            memcpy(buf + done, j->page + j->used, n);
            j->used += n;
            done += n;
            if (done < len && (load_le64(j->page + 8) != lsn || ntfs_jnl_next_replay_page(j))) return -EIO;
        }
        if (!records) {
            if (flags || undo || len != NTFS_JNL_RESTART_SIZE || load_le64(buf) != 1 || load_le64(buf + 8) != lsn) return -EOPNOTSUPP;
            for (unsigned i = 16; i < 64; i++)
                if (buf[i]) return -EOPNOTSUPP;
            continue;
        }
        if (lsn == j->state.current) {
            if (!j->head || len != NTFS_JNL_FORGET_SIZE || load_le16(buf) != NTFS_JNL_FORGET || load_le16(buf + 2) != 1 || undo || (flags & ~NTFS_LFS_MULTI) != NTFS_LFS_NO_REDO
                || j->page_index != j->page_count || load_le64(j->page + 8) != lsn || load_le64(j->page + 32) != lsn || load_le16(j->page + 24) != j->used)
                return -EIO;
            return 0;
        }
        uint16_t expected_flags = (load_le16(buf + 6) ? 0 : NTFS_LFS_NO_REDO) | (load_le16(buf + 10) ? 0 : NTFS_LFS_NO_UNDO);
        if (undo != j->previous || (flags & ~NTFS_LFS_MULTI) != expected_flags) return -EOPNOTSUPP;
        int ret = load_le16(buf) == NTFS_JNL_OPEN_ATTRIBUTE ? ntfs_jnl_decode_stream(j, buf, len) : ntfs_jnl_decode_update(j, buf, len, lsn);
        if (ret) return ret;
        j->previous = lsn;
    }
    return -EOPNOTSUPP;
}

/* Require an allocated-to-free transition in $Bitmap for every discarded index cluster. */
static bool ntfs_jnl_index_reclaimed(const ntfs_journal_t *j, const ntfs_jnl_update_t *index)
{
    for (unsigned i = 0; i < index->count; i++) {
        uint64_t byte  = index->lcn[i] / 8;
        uint8_t  mask  = 1U << (index->lcn[i] & 7);
        bool     freed = false;
        for (const ntfs_jnl_update_t *u = j->head; u; u = u->next) {
            const ntfs_jnl_stream_t *s = &j->streams[u->stream];
            if (s->ref != j->bitmap_ref || s->type != AT_DATA || byte < u->offset || byte - u->offset >= u->size) continue;
            uint64_t pos = byte - u->offset;
            if (freed || u->undo != u->size || !(u->data[u->size + pos] & mask) || (u->data[pos] & mask)) return false;
            freed = true;
        }
        if (!freed) return false;
    }
    return true;
}

/* Verify each logged LCN against the owning attribute, including staged runlist changes. */
static int ntfs_jnl_check_mapping(ntfs_journal_t *j, ntfs_jnl_update_t *u, uint8_t *rec)
{
    ntfs_mount_t      *m      = j->mnt;
    ntfs_jnl_stream_t *s      = &j->streams[u->stream];
    uint64_t           number = s->ref & NTFS_JNL_REF_MASK;
    ntfs_jnl_update_t *owner  = j->head;

    while (owner && (!ntfs_jnl_is_mft(&j->streams[owner->stream]) || owner->offset / m->mft_size != number)) owner = owner->next;
    if (owner && !(ntfs_jnl_is_mft(s) && !u->offset))
        memcpy(rec, owner->data, m->mft_size);
    else if (ntfs_mft_read(m, number, rec))
        return -EIO;
    if (load_le32(rec) != MFT_MAGIC || load_le16(rec + 16) != s->ref >> 48) return -EIO;

    /* Older transactions logged the leaf before collapsing the directory into its FILE record. */
    if (owner && s->type == AT_INDEX_ALLOCATION && ntfs_directory_index_is_resident(m, rec)) {
        if (!ntfs_jnl_index_reclaimed(j, u)) return -EIO;
        u->reclaimed = true;
        return 0;
    }
    for (uint32_t at = load_le16(rec + 20); at + 24 <= m->mft_size;) {
        uint8_t *a   = rec + at;
        uint32_t len = load_le32(a + 4);
        if (len < 24 || len > m->mft_size - at || load_le32(a) == AT_END) break;
        if (load_le32(a) == s->type && a[8] == 1 && len >= 64 && !load_le16(a + 12) && !load_le64(a + 16)) {
            if (s->type == AT_INDEX_ALLOCATION) {
                unsigned name = load_le16(a + 10);
                if (a[9] != 4 || name + 8 > len || memcmp(a + name, ntfs_jnl_index_name, 8) != 0) goto next;
            } else if (a[9])
                goto next;
            unsigned mp = load_le16(a + 32);
            if (mp < 64 || mp >= len || u->offset + u->size > load_le64(a + 48)) return -EIO;
            int64_t v[NTFS_JNL_MAX_RUNS], l[NTFS_JNL_MAX_RUNS], r[NTFS_JNL_MAX_RUNS];
            int     n = ntfs_runlist_parse(a + mp, len - mp, v, l, r, NTFS_JNL_MAX_RUNS);
            if (n <= 0) return -EIO;
            for (unsigned k = 0; k < u->count; k++) {
                if (ntfs_jnl_map_cluster((u->offset >> m->cluster_bits) + k, n, v, l, r) != (int64_t)u->lcn[k]) return -EIO;
            }
            return 0;
        }
next:
        at += len;
    }
    return -EOPNOTSUPP;
}

/* Validate every target before replay, flush the updates and reload the MFT mapping. */
static int ntfs_jnl_recover(void *ctx)
{
    ntfs_journal_t *j = ctx;
    ntfs_mount_t   *m = j->mnt;

    if (j->state.flags & NTFS_LFS_CLEAN) return 0;
    uint8_t *buf = malloc((size_t)3 * NTFS_LFS_PAGE_SIZE);

    if (!buf) return -ENOMEM;
    int ret = ntfs_jnl_read_batch(j, buf);

    for (ntfs_jnl_update_t *u = j->head; u && !ret; u = u->next) ret = ntfs_jnl_check_mapping(j, u, buf);
    free(buf);

    if (ret) {
        ntfs_jnl_clear_updates(j);
        return -EOPNOTSUPP;
    }
    for (ntfs_jnl_update_t *u = j->head; u && !ret; u = u->next) {
        if (u->reclaimed) continue;
        const ntfs_jnl_stream_t *s = &j->streams[u->stream];
        if (ntfs_jnl_is_mft(s) || s->type == AT_INDEX_ALLOCATION) ret = ntfs_record_pack(m, u->data, u->size);
        if (!ret) ret = ntfs_jnl_update_io(j, u, u->data, 1);
        if (!ret && ntfs_jnl_is_mft(s) && m->mftmirr_lcn > 0 && u->offset < ntfs_jnl_mirror_size(m))
            ret = blockdev_write_bytes(&m->dev, ((uint64_t)m->mftmirr_lcn << m->cluster_bits) + u->offset, u->data, u->size);
    }
    if (!ret) ret = blockdev_flush(&m->dev);
    if (!ret) ret = ntfs_jnl_checkpoint(j, 0);
    if (!ret) {
        free(m->mft_runlist);
        m->mft_runlist = NULL;
        ret            = ntfs_mft_bootstrap_runlist(m);
    }

    return ret;
}

/* Expose the journal callbacks used by fs_txn. */
const fs_txn_backend_ops_t *ntfs_jnl_backend_ops(void)
{
    static const fs_txn_backend_ops_t ops = {
        .log_block  = ntfs_jnl_check_home,
        .commit     = ntfs_jnl_commit,
        .checkpoint = ntfs_jnl_checkpoint,
        .abort      = ntfs_jnl_abort,
        .recover    = ntfs_jnl_recover,
    };
    return &ops;
}

#endif // CONFIG_NTFS_FS
