/*
 *
 *      fatfs_vfs.c
 *      FatFs bridge for VFS
 *
 *      2026/5/18 By Rainy101112
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/block/ata/pata/ide.h>
#include <drivers/block/core/blockdev.h>
#include <fs/core/vfs.h>
#include <fs/core/vfs_stub.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <fs/fatfs/fatfs_disk.h>
#include <fs/fatfs/ffdiskio.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <process/process.h>

#if CONFIG_FAT_FS

typedef struct fatfs_mount_opts {
        uint32_t uid;
        uint32_t gid;
        uint16_t fmask;
        uint16_t dmask;
        int      quiet;
} fatfs_mount_opts_t;

typedef struct fatfs_mount {
        FATFS              fs;
        char               drive[4];
        uint8_t            bound_drive; // FF_VOLUMES for a caller-supplied volume
        fatfs_mount_opts_t opts;
} fatfs_mount_t;

typedef struct fatfs_handle {
        fatfs_mount_t *mount;
        FIL            file;
        DIR            dir;
        FILINFO        info;
        char          *path;
        int            is_dir;
        int            opened;
        BYTE           open_mode;
        int            owns_mount;
} fatfs_handle_t;

static int fatfs_vfs_id = 0;

/* Decode one UTF-8 scalar; invalid bytes become non-character tokens. */
static uint32_t fatfs_utf8_next(const char **cursor)
{
    const uint8_t *start = (const uint8_t *)*cursor;
    uint8_t        first = *start;
    const uint8_t *p;
    uint32_t       cp, cont;

    if (!first) return 0;
    p = start + 1;
    if (first < 0x80) {
        *cursor = (const char *)p;
        return first;
    }
    if ((first & 0xE0) == 0xC0) {
        cp   = first & 0x1F;
        cont = 1;
        if (cp < 2) goto invalid;
    } else if ((first & 0xF0) == 0xE0) {
        cp   = first & 0x0F;
        cont = 2;
    } else if ((first & 0xF8) == 0xF0) {
        cp   = first & 0x07;
        cont = 3;
    } else {
        goto invalid;
    }
    for (uint32_t i = 0; i < cont; i++) {
        uint8_t byte = *p;
        if (!byte || (byte & 0xC0) != 0x80) goto invalid;
        p++;
        cp = (cp << 6) | (byte & 0x3F);
    }
    if ((cont == 2 && cp < 0x800) || (cont == 3 && cp < 0x10000) || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) goto invalid;

    *cursor = (const char *)p;
    return cp;
invalid:
    *cursor = (const char *)(start + 1);
    return 0x110000U + first;
}

/* Fold a name with FatFs Unicode upcase rules and a stable FNV hash. */
static uint64_t fatfs_vfs_name_hash(vfs_node_t parent, const char *name)
{
    uint64_t hash = 1469598103934665603ULL;
    (void)parent;

    if (!name) return hash;
    const char *cursor = name;
    for (;;) {
        uint32_t cp = fatfs_utf8_next(&cursor);
        if (!cp) break;
        cp = ff_wtoupper(cp);
        hash ^= cp;
        hash *= 1099511628211ULL;
    }
    return hash;
}

/* Compare two names with FatFs Unicode upcase rules. */
static int fatfs_vfs_name_compare(vfs_node_t parent, const char *a, const char *b)
{
    (void)parent;

    if (!a || !b) {
        if (a == b) return 0;
        const char *name = a ? a : b;
        if (!*name) return 0;
        return a ? 1 : -1;
    }
    const char *left  = a;
    const char *right = b;
    for (;;) {
        uint32_t ca = ff_wtoupper(fatfs_utf8_next(&left));
        uint32_t cb = ff_wtoupper(fatfs_utf8_next(&right));
        if (ca != cb || !ca) return (int)ca - (int)cb;
    }
}

/* Map a FatFs result code to a kernel errno. */
static int fatfs_result_to_errno(FRESULT res)
{
    switch (res) {
        case FR_OK :
            return EOK;
        case FR_NO_FILE :
        case FR_NO_PATH :
            return -ENOENT;
        case FR_INVALID_NAME :
        case FR_INVALID_PARAMETER :
            return -EINVAL;
        case FR_EXIST :
            return -EEXIST;
        case FR_DENIED :
            return -EACCES;
        case FR_NOT_READY :
            return -ENODEV;
        case FR_WRITE_PROTECTED :
            return -EROFS;
        case FR_LOCKED :
            return -EBUSY;
        case FR_TOO_MANY_OPEN_FILES :
            return -EMFILE;
        case FR_NOT_ENOUGH_CORE :
            return -ENOMEM;
        default :
            return -EIO;
    }
}

/* f_mount registers the volume even when its initial filesystem probe fails. */
static void fatfs_mount_destroy(fatfs_mount_t *mount)
{
    f_unmount(mount->drive);
    if (mount->bound_drive < FF_VOLUMES) {
        fatfs_unbind_device(mount->bound_drive);
        fatfs_assign_volume(mount->bound_drive, 0, 0);
    }
    free(mount);
}

/* Close any open FatFs object and free the handle. */
static void fatfs_handle_destroy(fatfs_handle_t *handle)
{
    if (!handle) return;

    if (handle->opened) {
        if (handle->is_dir) {
            f_closedir(&handle->dir);
        } else {
            f_close(&handle->file);
        }
        handle->opened = 0;
    }

    free(handle->path);
    if (handle->owns_mount && handle->mount) fatfs_mount_destroy(handle->mount);
    free(handle);
}

/* Join a parent path and a component into a FatFs path. */
static char *fatfs_join_path(const char *base, const char *name)
{
    size_t base_len;
    size_t name_len;
    char  *path;

    if (!base || !name) return 0;

    base_len = strlen(base);
    name_len = strlen(name);
    path     = malloc(base_len + name_len + 2);
    if (!path) return 0;

    memcpy(path, base, base_len);
    if (base_len > 0 && path[base_len - 1] == '/') base_len--;
    path[base_len++] = '/';

    memcpy(path + base_len, name, name_len);
    path[base_len + name_len] = '\0';
    return path;
}

/* Query FatFs stat data for a path into the handle. */
static int fatfs_fill_info(fatfs_handle_t *handle, const char *path)
{
    FRESULT res;

    memset(&handle->info, 0, sizeof(handle->info));
    res = f_stat(path, &handle->info);
    return fatfs_result_to_errno(res);
}

/* Convert a FAT date/time pair to Unix seconds. */
static int64_t fatfs_timestamp_to_unix(uint16_t date, uint16_t time)
{
    static const uint16_t month_days[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    int                   year           = 1980 + ((date >> 9) & 0x7f);
    int                   month          = (date >> 5) & 0x0f;
    int                   day            = date & 0x1f;
    int                   hour           = (time >> 11) & 0x1f;
    int                   minute         = (time >> 5) & 0x3f;
    int                   second         = (time & 0x1f) * 2;
    int64_t               days           = 0;

    if (!date || month < 1 || month > 12 || day < 1 || day > 31) return 0;
    for (int y = 1970; y < year; y++) days += (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0)) ? 366 : 365;
    days += month_days[month - 1];
    if (month > 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) days++;
    days += day - 1;
    return (((((days * 24) + hour) * 60) + minute) * 60) + second;
}

/* Convert Unix seconds/nanoseconds to a FAT date/time pair. */
static void fatfs_unix_to_timestamp(int64_t stamp, int32_t nanoseconds, int exfat, uint16_t *date, uint16_t *time, uint8_t *time10)
{
    static const uint8_t month_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

    int64_t days = stamp / 86400;
    int64_t rem  = stamp % 86400;
    int     year = 1970;
    if (stamp < 315532800) {
        days = 0;
        rem  = 0;
        year = 1980;
    } else {
        while (year < 2107) {
            int leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
            int dy   = 365 + leap;
            if (days < dy) break;
            days -= dy;
            year++;
        }
        if (year >= 2107) {
            year = 2107;
            days = 364;
            rem  = 86398;
        }
    }

    int leap  = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    int month = 0;
    for (; month < 11; month++) {
        int mlen = month_days[month] + (month == 1 && leap);
        if (days < mlen) break;
        days -= mlen;
    }
    if (days >= month_days[month] + (month == 1 && leap)) days = month_days[month] + (month == 1 && leap) - 1;

    int day    = (int)days + 1;
    int hour   = (int)(rem / 3600);
    int minute = (int)((rem % 3600) / 60);
    int second = (int)(rem % 60);

    *date = (uint16_t)(((year - 1980) << 9) | ((month + 1) << 5) | day);
    if (exfat) {
        int t10 = ((second & 1) * 100) + (nanoseconds / 10000000);
        if (t10 > 199) t10 = 199;
        *time   = (uint16_t)((hour << 11) | (minute << 5) | ((second & ~1) / 2));
        *time10 = (uint8_t)t10;
    } else {
        *time   = (uint16_t)((hour << 11) | (minute << 5) | (second / 2));
        *time10 = 0;
    }
}

/* Apply timestamps from FILINFO to a VFS node. */
static void fatfs_apply_times(vfs_node_t node, fatfs_handle_t *handle)
{
    int     exfat    = handle->mount && handle->mount->fs.fs_type == FS_EXFAT;
    int64_t mtime    = fatfs_timestamp_to_unix(handle->info.fdate, handle->info.ftime);
    int32_t mtime_ns = 0;
    if (exfat) {
        mtime += handle->info.ftime10 / 100;
        mtime_ns = (int32_t)(handle->info.ftime10 % 100) * 10000000;
    }
    if (mtime > 0) {
        node->writetime    = mtime;
        node->writetime_ns = mtime_ns;
    }

    int64_t atime = fatfs_timestamp_to_unix(handle->info.adate, exfat ? handle->info.atime : 0);
    if (atime <= 0) atime = mtime;
    if (atime > 0) {
        node->readtime    = atime;
        node->readtime_ns = 0;
    }
}

/* Derive Linux-style ownership and mode from mount options and FAT attributes. */
static void fatfs_apply_attrs(vfs_node_t node, fatfs_handle_t *handle)
{
    fatfs_mount_t *mount = handle ? handle->mount : NULL;
    if (!node || !mount) return;

    int      is_dir = (node->type & file_dir) || (handle->info.fattrib & AM_DIR);
    uint16_t mask   = is_dir ? mount->opts.dmask : mount->opts.fmask;
    uint16_t mode   = (uint16_t)(0777U & ~mask);
    if (handle->info.fattrib & AM_RDO) mode &= (uint16_t)~0222U;

    node->mode        = mode;
    node->permissions = mode;
    node->owner       = mount->opts.uid;
    node->group       = mount->opts.gid;
}

/* Copy the handle's stat data into a VFS node. */
static void fatfs_apply_info(vfs_node_t node, fatfs_handle_t *handle, int load_times)
{
    node->size     = handle->is_dir ? 0 : handle->info.fsize;
    node->realsize = node->size;
    node->type     = (handle->info.fattrib & AM_DIR) ? file_dir : file_none;
    fatfs_apply_attrs(node, handle);

    int64_t birth         = handle->info.crdate ? fatfs_timestamp_to_unix(handle->info.crdate, handle->info.crtime) : 0;
    node->birthtime_valid = birth > 0;
    node->birthtime       = birth > 0 ? birth : 0;
    node->birthtime_ns    = 0;
    if (load_times) fatfs_apply_times(node, handle);
}

/* Re-query the node's stat data and refresh its VFS fields. */
static int fatfs_refresh_node(vfs_node_t node)
{
    fatfs_handle_t *handle = node ? node->handle : 0;

    if (!node || !handle || !handle->path) return -EINVAL;
    if (fatfs_fill_info(handle, handle->path) != EOK) return -EIO;
    handle->is_dir = (handle->info.fattrib & AM_DIR) != 0;
    fatfs_apply_info(node, handle, 0);
    return EOK;
}

/* Open the FatFs file object with the given access mode. */
static int fatfs_prepare_file_handle(fatfs_handle_t *handle, BYTE mode)
{
    FRESULT res;

    if (!handle || handle->is_dir) return -EINVAL;
    if (handle->opened) {
        if (handle->open_mode == mode) return EOK;
        f_close(&handle->file);
        handle->opened = 0;
    }

    res = f_open(&handle->file, handle->path, mode);
    if (res != FR_OK) return fatfs_result_to_errno(res);

    handle->opened    = 1;
    handle->open_mode = mode;
    return EOK;
}

/* Attach a new FatFs handle to a VFS node using its parent's mount. */
static int fatfs_attach_new_node(vfs_node_t node)
{
    fatfs_handle_t *parent;
    fatfs_handle_t *handle;

    if (!node || !node->parent || node->handle) return -EINVAL;

    parent = node->parent->handle;
    if (!parent || !parent->mount) return -EINVAL;

    handle = calloc(1, sizeof(fatfs_handle_t));
    if (!handle) return -ENOMEM;

    handle->mount  = parent->mount;
    handle->path   = fatfs_join_path(parent->path, node->name);
    handle->opened = 0;
    if (!handle->path) {
        free(handle);
        return -ENOMEM;
    }

    node->handle = handle;
    return EOK;
}

/* Reject names FatFs would truncate or normalize to a different entry. */
static bool fatfs_valid_name(const char *name)
{
    if (!name || !*name) return false;
    const char *p = name;
    for (; *p; p++)
        if ((unsigned char)*p < 0x20 || strchr("\"*/:<>?\\|", *p)) return false;
    return p[-1] != ' ' && p[-1] != '.';
}

/* Create a directory or file through FatFs and bind it to the node. */
static int fatfs_create_path(vfs_node_t node, BYTE mode, int is_dir)
{
    fatfs_handle_t *handle = node ? node->handle : 0;
    FRESULT         res;

    if (!node || !fatfs_valid_name(node->name)) return -EINVAL;
    if (!handle) {
        if (fatfs_attach_new_node(node) != EOK) return -EINVAL;
        handle = node->handle;
    }
    if (!handle->path) return -EINVAL;

    if (is_dir) {
        res = f_mkdir(handle->path);
        if (res != FR_OK) return fatfs_result_to_errno(res);
        res = f_opendir(&handle->dir, handle->path);
        if (res != FR_OK) return fatfs_result_to_errno(res);
        handle->is_dir    = 1;
        handle->opened    = 1;
        handle->open_mode = 0;
    } else {
        res = f_open(&handle->file, handle->path, mode);
        if (res != FR_OK) return fatfs_result_to_errno(res);
        handle->is_dir    = 0;
        handle->opened    = 1;
        handle->open_mode = mode;
    }

    if (fatfs_fill_info(handle, handle->path) != EOK) return -EIO;
    fatfs_apply_info(node, handle, 1);
    if (node->parent) node->parent->visited = 1;
    if (node->type & file_dir) node->visited = 1;
    return EOK;
}

/* Materialize a directory's entries as VFS child nodes. */
static int fatfs_load_directory(vfs_node_t node)
{
    fatfs_handle_t *handle = node ? node->handle : 0;
    DIR             dir;
    FILINFO         info;
    FRESULT         res;

    if (!node || !handle || !handle->is_dir) return -EINVAL;
    if (node->visited) return EOK;

    res = f_opendir(&dir, handle->path);
    if (res != FR_OK) return fatfs_result_to_errno(res);

    while (1) {
        fatfs_handle_t *child_handle;
        vfs_node_t      child;

        memset(&info, 0, sizeof(info));
        res = f_readdir(&dir, &info);
        if (res != FR_OK) {
            f_closedir(&dir);
            return fatfs_result_to_errno(res);
        }
        if (!info.fname[0]) break;
        if (!strcmp(info.fname, ".") || !strcmp(info.fname, "..")) continue;

        child = vfs_do_search(node, info.fname);
        if (child) continue;

        child_handle = calloc(1, sizeof(fatfs_handle_t));
        if (!child_handle) {
            f_closedir(&dir);
            return -ENOMEM;
        }

        child_handle->mount  = handle->mount;
        child_handle->info   = info;
        child_handle->is_dir = (info.fattrib & AM_DIR) != 0;
        child_handle->opened = 0;

        child = vfs_node_alloc(node, info.fname);
        if (!child) {
            free(child_handle);
            f_closedir(&dir);
            return -ENOMEM;
        }

        child_handle->path = fatfs_join_path(handle->path, info.fname);
        if (!child_handle->path) {
            node->child = clist_delete(node->child, child);
            free(child_handle);
            vfs_free(child);
            f_closedir(&dir);
            return -ENOMEM;
        }

        child->handle = child_handle;
        fatfs_apply_info(child, child_handle, 1);
    }

    f_closedir(&dir);
    node->visited = 1;
    return EOK;
}

/* Verify FAT[0] on mount; FatFs validates cluster chains lazily. */
static int fatfs_validate_volume(FATFS *fs)
{
    BYTE    *buffer;
    uint8_t  raw[4];
    DWORD    entry0;
    uint32_t media;
    uint32_t size;
    uint32_t ssize;

    if (!fs || !fs->fsize || fs->n_fatent < 3) return -EINVAL;
    ssize = fs->ssize;

    if (ssize < 512 || ssize > FF_MAX_SS) return -EINVAL;
    buffer = malloc(ssize);

    if (!buffer) return -ENOMEM;
    if (disk_read(fs->pdrv, buffer, fs->volbase, 1) != RES_OK) {
        free(buffer);
        return -EIO;
    }
    media = buffer[21];

    if (disk_read(fs->pdrv, buffer, fs->fatbase, 1) != RES_OK) {
        free(buffer);
        return -EIO;
    }
    size = (fs->fs_type == FS_FAT12 || fs->fs_type == FS_FAT16) ? 2 : 4;
    memcpy(raw, buffer, size);
    free(buffer);

    if (fs->fs_type == FS_FAT12) {
        entry0 = (DWORD)(raw[0] | ((DWORD)raw[1] << 8)) & 0x0FFF;
        return entry0 == (0xF00U | media) ? EOK : -EINVAL;
    }
    if (fs->fs_type == FS_FAT16) {
        entry0 = (DWORD)(raw[0] | ((DWORD)raw[1] << 8));
        return entry0 == (0xFF00U | media) ? EOK : -EINVAL;
    }
    if (fs->fs_type == FS_FAT32) {
        entry0 = (raw[0] | ((DWORD)raw[1] << 8) | ((DWORD)raw[2] << 16) | ((DWORD)raw[3] << 24)) & 0x0FFFFFFF;
        return entry0 == (0x0FFFFF00U | media) ? EOK : -EINVAL;
    }
    if (fs->fs_type == FS_EXFAT) {
        entry0 = raw[0] | ((DWORD)raw[1] << 8) | ((DWORD)raw[2] << 16) | ((DWORD)raw[3] << 24);
        return entry0 == 0xFFFFFFF8U ? EOK : -EINVAL;
    }
    return -EINVAL;
}

/* Parse an unsigned option value with the given base. */
static int fatfs_parse_value(const char *p, const char *end, unsigned base, uint32_t *out)
{
    uint32_t value = 0;

    if (p == end) return -EINVAL;
    while (p < end) {
        unsigned digit;
        if (*p < '0' || *p > '9') return -EINVAL;
        digit = (unsigned)(*p++ - '0');
        if (digit >= base || value > (UINT32_MAX - digit) / base) return -EINVAL;
        value = (value * base) + digit;
    }
    *out = value;
    return EOK;
}

/* Initialize FAT defaults from the mounting process, as Linux does. */
static void fatfs_default_options(fatfs_mount_opts_t *opts)
{
    process_t *proc = process_current();
    opts->uid       = proc ? proc->uid : 0;
    opts->gid       = proc ? proc->gid : 0;
    opts->fmask     = proc ? (uint16_t)(proc->umask & 0777U) : 0;
    opts->dmask     = opts->fmask;
    opts->quiet     = 0;
}

/* Parse Linux FAT mount options. */
static int fatfs_parse_options(const char *data, fatfs_mount_opts_t *opts)
{
    if (!opts) return -EINVAL;
    fatfs_default_options(opts);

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
            if (fatfs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            opts->uid = value;
        } else if (len == 3 && !strncmp(p, "gid", 3)) {
            if (fatfs_parse_value(eq + 1, end, 10, &value) != EOK) return -EINVAL;
            opts->gid = value;
        } else if (len == 5 && !strncmp(p, "umask", 5)) {
            if (fatfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->fmask = (uint16_t)value;
            opts->dmask = (uint16_t)value;
        } else if (len == 5 && !strncmp(p, "fmask", 5)) {
            if (fatfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->fmask = (uint16_t)value;
        } else if (len == 5 && !strncmp(p, "dmask", 5)) {
            if (fatfs_parse_value(eq + 1, end, 8, &value) != EOK || value > 0777) return -EINVAL;
            opts->dmask = (uint16_t)value;
        } else {
            return -EINVAL;
        }
    }
    return EOK;
}

/* Validate a chmod request with FAT readonly semantics. */
static int fatfs_vfs_chmod(vfs_node_t node, uint16_t mode)
{
    fatfs_handle_t *handle = node ? node->handle : NULL;

    if (!node || !handle || !handle->mount || !handle->path) return -EINVAL;
    fatfs_mount_opts_t *opts   = &handle->mount->opts;
    int                 is_dir = (node->type & file_dir) || (handle->info.fattrib & AM_DIR);
    uint16_t            mask   = is_dir ? opts->dmask : opts->fmask;
    uint16_t            base   = (uint16_t)(0777U & ~mask);
    uint16_t            perm   = (uint16_t)(mode & ~mask & 0777U);

    if ((mode & (uint16_t)~0777U) || (perm & 0555U) != (base & 0555U)) return opts->quiet ? EOK : -EPERM;
    uint16_t allowed_write = (uint16_t)(base & 0222U);
    uint16_t write_bits    = (uint16_t)(perm & 0222U);

    if (!allowed_write) {
        if (write_bits) return opts->quiet ? EOK : -EPERM;
        return EOK;
    }
    if (write_bits && write_bits != allowed_write) return opts->quiet ? EOK : -EPERM;

    int readonly = write_bits == 0;
    if (((handle->info.fattrib & AM_RDO) != 0) != readonly) {
        FRESULT res = f_chmod(handle->path, readonly ? AM_RDO : 0, AM_RDO);
        if (res != FR_OK) return fatfs_result_to_errno(res);
        if (readonly) {
            handle->info.fattrib |= AM_RDO;
        } else {
            handle->info.fattrib &= (uint8_t)~AM_RDO;
        }
    }
    return EOK;
}

/* Read DOS attribute flags for FS_IOC_GETFLAGS. */
static int fatfs_vfs_getflags(vfs_node_t node, uint32_t *flags)
{
    fatfs_handle_t *handle = node ? node->handle : NULL;
    if (!node || !handle || !handle->mount || !handle->path || !flags) return -EINVAL;
    int status = fatfs_fill_info(handle, handle->path);
    if (status != EOK) return status;
    *flags = (handle->info.fattrib & AM_RDO) ? FS_IMMUTABLE_FL : 0;
    return EOK;
}

/* Change DOS attribute flags for FS_IOC_SETFLAGS (read-only bit only). */
static int fatfs_vfs_setflags(vfs_node_t node, uint32_t flags)
{
    fatfs_handle_t *handle = node ? node->handle : NULL;
    if (!node || !handle || !handle->mount || !handle->path) return -EINVAL;
    if (flags & ~(FS_SYNC_FL | FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL | FS_NOATIME_FL)) return -EOPNOTSUPP;

    int status = fatfs_fill_info(handle, handle->path);
    if (status != EOK) return status;
    int readonly = (flags & FS_IMMUTABLE_FL) != 0;
    if (((handle->info.fattrib & AM_RDO) != 0) != readonly) {
        FRESULT res = f_chmod(handle->path, readonly ? AM_RDO : 0, AM_RDO);
        if (res != FR_OK) return fatfs_result_to_errno(res);
        if (readonly) {
            handle->info.fattrib |= AM_RDO;
        } else {
            handle->info.fattrib &= (uint8_t)~AM_RDO;
        }
        fatfs_apply_attrs(node, handle);
    }
    return EOK;
}

/* Reapply mount-derived attributes to a cached subtree. */
static void fatfs_reapply_attrs(vfs_node_t node)
{
    if (!node || !node->handle) return;
    fatfs_handle_t *handle = node->handle;
    if (handle->mount) fatfs_apply_attrs(node, handle);
    for (clist_t link = node->child; link; link = link->next) fatfs_reapply_attrs(link->data);
}

/* Mount a FatFs volume, binding a block device or volume specifier. */
static int fatfs_vfs_mount_impl(const char *src, vfs_node_t node, const char *options, int remount)
{
    fatfs_mount_t     *mount;
    fatfs_handle_t    *handle;
    FRESULT            res;
    fatfs_mount_opts_t opts;

    if (remount) {
        if (!node || !node->handle) return -EINVAL;
        int status = fatfs_parse_options(options, &opts);
        if (status != EOK) return status;
        handle = node->handle;
        if (!handle->mount) return -EINVAL;
        handle->mount->opts = opts;
        fatfs_reapply_attrs(node);
        return EOK;
    }
    if (!src || !node) return -EINVAL;
    int status = fatfs_parse_options(options, &opts);

    if (status != EOK) return status;
    char              vol_str[4]      = {0};
    bool              device_retained = false;
    uint8_t           pdrv            = FF_VOLUMES;
    blockdev_device_t bdev;

    if (strlen(src) == 2 && src[1] == ':') {
        memcpy(vol_str, src, 3);
    } else {
        int open_status = devtmpfs_open_block_device(src, &bdev);
        if (open_status == EOK) {
            device_retained = true;
        } else if (open_status == -ENOENT) {
            if (blockdev_open_name(src, &bdev) != EOK) return -ENODEV;
        } else {
            return -ENODEV;
        }
        for (pdrv = 0; pdrv < FF_VOLUMES; pdrv++) {
            int exists = 0;
            for (int v = 0; v < FF_VOLUMES; v++) {
                if (VolToPart[v].pd == pdrv) {
                    exists = 1;
                    break;
                }
            }
            if (!exists) break;
        }
        if (pdrv >= FF_VOLUMES) {
            if (device_retained) blockdev_release(&bdev);
            return -ENOSPC;
        }

        vol_str[0] = (char)('0' + pdrv);
        vol_str[1] = ':';
        vol_str[2] = '\0';
    }

    mount = calloc(1, sizeof(fatfs_mount_t));
    if (!mount) {
        if (device_retained) blockdev_release(&bdev);
        return -ENOMEM;
    }
    mount->opts        = opts;
    mount->bound_drive = pdrv;
    if (pdrv < FF_VOLUMES) {
        fatfs_bind_device(pdrv, &bdev);
        if (device_retained) blockdev_release(&bdev);
        fatfs_assign_volume(pdrv, pdrv, 0);
    }
    memcpy(mount->drive, vol_str, 4);

    res = f_mount(&mount->fs, mount->drive, 1);
    if (res != FR_OK) {
        fatfs_mount_destroy(mount);
        return fatfs_result_to_errno(res);
    }
    status = fatfs_validate_volume(&mount->fs);
    if (status != EOK) {
        fatfs_mount_destroy(mount);
        return status;
    }

    handle = calloc(1, sizeof(fatfs_handle_t));
    if (!handle) {
        fatfs_mount_destroy(mount);
        return -ENOMEM;
    }

    handle->mount      = mount;
    handle->owns_mount = 1;
    handle->is_dir     = 1;
    handle->path       = strdup(mount->drive);
    if (!handle->path) {
        fatfs_handle_destroy(handle);
        return -ENOMEM;
    }

    res = f_opendir(&handle->dir, mount->drive);
    if (res != FR_OK) {
        fatfs_handle_destroy(handle);
        return fatfs_result_to_errno(res);
    }

    handle->opened = 1;
    node->handle   = handle;
    node->type     = file_dir;
    node->blksz    = (uint64_t)handle->mount->fs.ssize * handle->mount->fs.csize;
    node->visited  = 0;
    if (!node->blksz) node->blksz = handle->mount->fs.ssize;
    fatfs_apply_attrs(node, handle);

    status = fatfs_load_directory(node);
    if (status != EOK) {
        vfs_discard_mount_children(node);
        fatfs_handle_destroy(handle);
        node->handle = NULL;
        return status;
    }

    return EOK;
}

/* Mount a FatFs volume with default options. */
static int fatfs_vfs_mount(const char *src, vfs_node_t node)
{
    return fatfs_vfs_mount_impl(src, node, NULL, 0);
}

/* Parse FatFs mount options and remount the volume. */
static int fatfs_vfs_mount_options(vfs_node_t node, const char *src, const char *options, bool remount)
{
    return fatfs_vfs_mount_impl(src, node, options, remount);
}

/* Unmount and destroy the FatFs handle. */
static void fatfs_vfs_unmount(void *root)
{
    fatfs_handle_destroy(root);
}

/* Open a child node's FatFs file or directory object. */
static int fatfs_open_child(vfs_node_t node)
{
    fatfs_handle_t *parent = node->parent ? node->parent->handle : 0;
    fatfs_handle_t *handle;
    char           *fullpath;
    FRESULT         res;
    int             status;

    if (!parent || !parent->mount) return -EINVAL;

    fullpath = fatfs_join_path(parent->path, node->name);
    if (!fullpath) return -ENOMEM;

    handle = calloc(1, sizeof(fatfs_handle_t));
    if (!handle) {
        free(fullpath);
        return -ENOMEM;
    }

    handle->mount = parent->mount;
    handle->path  = fullpath;
    status        = fatfs_fill_info(handle, fullpath);
    if (status != EOK) {
        free(handle->path);
        free(handle);
        return status;
    }

    handle->is_dir = (handle->info.fattrib & AM_DIR) != 0;
    if (handle->is_dir) {
        res = f_opendir(&handle->dir, fullpath);
    } else {
        res = f_open(&handle->file, fullpath, FA_READ | FA_OPEN_EXISTING);
    }

    if (res != FR_OK) {
        free(handle->path);
        free(handle);
        return fatfs_result_to_errno(res);
    }

    handle->opened    = 1;
    handle->open_mode = handle->is_dir ? 0 : (FA_READ | FA_OPEN_EXISTING);
    node->handle      = handle;
    fatfs_apply_info(node, handle, 1);
    return EOK;
}

/* Open a child node's FatFs object. */
static void fatfs_vfs_open(void *parent, const char *name, vfs_node_t node)
{
    (void)parent;
    (void)name;

    if (!node || !node->parent) return;
    if (fatfs_open_child(node) != EOK) return;
    if (node->type & file_dir) fatfs_load_directory(node);
}

/* Close the open FatFs object. */
static void fatfs_vfs_close(void *current)
{
    fatfs_handle_t *handle = current;

    if (!handle) return;
    if (!handle->opened) return;
    if (handle->is_dir) {
        f_closedir(&handle->dir);
    } else {
        f_close(&handle->file);
    }
    handle->opened = 0;
}

/* Read from a FatFs file at the given offset. */
static size_t fatfs_vfs_read(void *file, void *addr, size_t offset, size_t size)
{
    fatfs_handle_t *handle     = file;
    UINT            read_count = 0;
    FRESULT         res;

    if (!handle || !addr || handle->is_dir) return 0;
    if (!handle->opened || handle->open_mode != (FA_READ | FA_OPEN_EXISTING)) {
        if (fatfs_prepare_file_handle(handle, FA_READ | FA_OPEN_EXISTING) != EOK) {
            plogk("fatfs: %s: open for read failed.\n", handle->path);
            return 0;
        }
    }

    res = f_lseek(&handle->file, offset);
    if (res != FR_OK) {
        plogk("fatfs: %s: seek failed: %d\n", handle->path, res);
        return 0;
    }

    res = f_read(&handle->file, addr, size, &read_count);
    if (res != FR_OK) {
        plogk("fatfs: %s: read failed: %d\n", handle->path, res);
        return 0;
    }
    return read_count;
}

/* Return the number of free clusters, refreshing stale cached counts. */
static int fatfs_free_clusters(fatfs_handle_t *handle, DWORD *free_clusters)
{
    FATFS *fs        = &handle->mount->fs;
    DWORD  clusters  = fs->n_fatent > 2 ? fs->n_fatent - 2 : 0;
    DWORD  free_clst = fs->free_clst;

    if (free_clst > clusters) {
        FATFS  *vol = NULL;
        FRESULT res = f_getfree(handle->mount->drive, &free_clst, &vol);
        if (res != FR_OK) return fatfs_result_to_errno(res);
    }
    *free_clusters = free_clst;
    return EOK;
}

/* Write to a FatFs file at the given offset, syncing afterwards. */
static size_t fatfs_vfs_write(void *file, const void *addr, size_t offset, size_t size)
{
    fatfs_handle_t *handle  = file;
    UINT            written = 0;
    FRESULT         res;
    int             status;

    if (!handle || !addr || handle->is_dir) return 0;
    status = fatfs_prepare_file_handle(handle, FA_WRITE | FA_OPEN_EXISTING);
    if (status != EOK) {
        plogk("fatfs: %s: prepare for write failed.\n", handle->path);
        return (size_t)(int64_t)status;
    }

    FSIZE_t current_size = f_size(&handle->file);
    if ((uint64_t)offset > (uint64_t)current_size) {
        uint64_t delta        = (uint64_t)offset - (uint64_t)current_size;
        uint64_t cluster_size = (uint64_t)handle->mount->fs.ssize * handle->mount->fs.csize;
        DWORD    free_clst    = 0;
        status                = fatfs_free_clusters(handle, &free_clst);
        if (status != EOK) return (size_t)(int64_t)status;
        if (!cluster_size || (delta + cluster_size - 1) / cluster_size > free_clst) return (size_t)(int64_t)-ENOSPC;
    }
    if (f_tell(&handle->file) != (FSIZE_t)offset) {
        res = f_lseek(&handle->file, (FSIZE_t)offset);
        if (res != FR_OK) {
            plogk("fatfs: %s: seek failed: %d\n", handle->path, res);
            return (size_t)(int64_t)fatfs_result_to_errno(res);
        }
        if (f_tell(&handle->file) != (FSIZE_t)offset) return (size_t)(int64_t)-ENOSPC;
    }

    res = f_write(&handle->file, addr, size, &written);
    if (res != FR_OK) {
        if (res != FR_DENIED) plogk("fatfs: %s: write failed: %d\n", handle->path, res);
        return (size_t)(int64_t)fatfs_result_to_errno(res);
    }

    FRESULT sync_res = f_sync(&handle->file);
    if (sync_res != FR_OK) {
        plogk("fatfs: %s: sync failed: %d.\n", handle->path, sync_res);
        return (size_t)(int64_t)fatfs_result_to_errno(sync_res);
    }

    handle->info.fsize = f_size(&handle->file);
    handle->open_mode  = FA_WRITE | FA_OPEN_EXISTING;
    if (written != (UINT)size) return (size_t)(int64_t)-ENOSPC;
    return written;
}

/* Truncate a FatFs file to the given size. */
static int fatfs_vfs_resize(void *file, uint64_t size)
{
    fatfs_handle_t *handle = file;
    if (!handle || handle->is_dir || size > (FSIZE_t)-1) return -EINVAL;

    int status = fatfs_prepare_file_handle(handle, FA_WRITE | FA_OPEN_EXISTING);
    if (status != EOK) return status;

    FSIZE_t old_size = f_size(&handle->file);
    if (size > (uint64_t)old_size) {
        uint64_t delta        = size - (uint64_t)old_size;
        uint64_t cluster_size = (uint64_t)handle->mount->fs.ssize * handle->mount->fs.csize;
        DWORD    free_clst    = 0;
        status                = fatfs_free_clusters(handle, &free_clst);
        if (status != EOK) return status;
        if (!cluster_size || (delta + cluster_size - 1) / cluster_size > free_clst) return -ENOSPC;
    }

    FRESULT result = FR_OK;
    if (size > (uint64_t)old_size) {
        /* Newly exposed bytes beyond the old end of file must read back as zero. */
        BYTE     zeros[256];
        UINT     chunk;
        UINT     written;
        uint64_t remaining = size - (uint64_t)old_size;
        memset(zeros, 0, sizeof(zeros));
        result = f_lseek(&handle->file, (FSIZE_t)old_size);
        while (result == FR_OK && remaining) {
            chunk  = remaining > sizeof(zeros) ? (UINT)sizeof(zeros) : (UINT)remaining;
            result = f_write(&handle->file, zeros, chunk, &written);
            if (result == FR_OK && written != chunk) result = FR_DENIED;
            if (result == FR_OK) remaining -= chunk;
        }
        if (result == FR_OK && f_tell(&handle->file) != (FSIZE_t)size) result = FR_DENIED;
        if (result != FR_OK) {
            /* Roll the file back to its original length on failure. */
            (void)f_lseek(&handle->file, (FSIZE_t)old_size);
            (void)f_truncate(&handle->file);
        }
    } else {
        result = f_lseek(&handle->file, (FSIZE_t)size);
        if (result == FR_OK && f_tell(&handle->file) != (FSIZE_t)size) result = FR_DENIED;
        if (result == FR_OK) result = f_truncate(&handle->file);
    }
    if (result == FR_OK) result = f_sync(&handle->file);
    if (result != FR_OK) return result == FR_DENIED ? -ENOSPC : fatfs_result_to_errno(result);
    handle->info.fsize = (FSIZE_t)size;
    return EOK;
}

/* Flush the open FatFs file to disk. */
static int fatfs_vfs_sync(void *file, int data_only)
{
    (void)data_only;
    fatfs_handle_t *handle = file;
    if (!handle || handle->is_dir) return -EINVAL;
    if (!handle->opened) return EOK;
    return fatfs_result_to_errno(f_sync(&handle->file));
}

/* FatFs has no symlinks; return nothing. */
static size_t fatfs_vfs_readlink(vfs_node_t node, void *addr, size_t offset, size_t size)
{
    (void)node;
    (void)addr;
    (void)offset;
    (void)size;
    return 0;
}

/* Create a directory through FatFs. */
static int fatfs_vfs_mkdir(void *parent, const char *name, vfs_node_t node)
{
    fatfs_handle_t *dir = parent;

    if (!dir || !node || !name) return -EINVAL;
    node->type = file_dir;
    return fatfs_create_path(node, 0, 1);
}

/* Create a regular file through FatFs. */
static int fatfs_vfs_mkfile(void *parent, const char *name, vfs_node_t node)
{
    fatfs_handle_t *dir = parent;

    if (!dir || !node || !name) return -EINVAL;
    node->type = file_none;
    return fatfs_create_path(node, FA_CREATE_NEW | FA_WRITE, 0);
}

/* Reject hard-link and symlink creation. */
static int fatfs_vfs_no_link(void *parent, const char *name, vfs_node_t node)
{
    (void)parent;
    (void)name;
    (void)node;
    return -EPERM;
}

/* Refresh a node's stat data and load directories on demand. */
static int fatfs_vfs_stat(void *file, vfs_node_t node)
{
    fatfs_handle_t *handle = file;

    if (!handle || !node) return -EINVAL;
    if (fatfs_refresh_node(node) != EOK) return -EIO;
    if (node->type & file_dir) return fatfs_load_directory(node);
    return EOK;
}

/* Duplicate a VFS node sharing its parent's mount. */
static vfs_node_t fatfs_vfs_dup(vfs_node_t node)
{
    vfs_node_t copy;

    if (!node) return 0;
    copy = vfs_node_alloc(node->parent, node->name);
    if (!copy) return 0;

    copy->type     = node->type;
    copy->size     = node->size;
    copy->realsize = node->realsize;
    copy->blksz    = node->blksz;
    if (node->linkname) {
        copy->linkname = strdup(node->linkname);
        if (!copy->linkname) plogk("fatfs: linkname strdup failed.\n");
    } else
        copy->linkname = 0;
    copy->owner           = node->owner;
    copy->group           = node->group;
    copy->permissions     = node->permissions;
    copy->birthtime       = node->birthtime;
    copy->birthtime_ns    = node->birthtime_ns;
    copy->birthtime_valid = node->birthtime_valid;
    return copy;
}

/* Close and free the FatFs handle. */
static int fatfs_vfs_free(void *handle)
{
    fatfs_handle_destroy(handle);
    return EOK;
}

/* Unlink a FatFs file. */
static int fatfs_vfs_delete(void *parent, vfs_node_t node)
{
    fatfs_handle_t *handle = node ? node->handle : 0;
    FRESULT         res;

    if (!parent || !node || !handle || !handle->path) return -EINVAL;
    res = f_unlink(handle->path);
    if (res != FR_OK) return fatfs_result_to_errno(res);

    /* VFS detaches the victim after this callback returns. */
    return EOK;
}

/* Close the open FIL/DIR on a handle. */
static FRESULT fatfs_close_object(fatfs_handle_t *handle)
{
    FRESULT res;

    if (!handle || !handle->opened) return FR_OK;
    res = handle->is_dir ? f_closedir(&handle->dir) : f_close(&handle->file);
    if (res == FR_OK) {
        handle->opened    = 0;
        handle->open_mode = 0;
    }
    return res;
}

/* Rebase cached descendant paths after a directory move. */
static void fatfs_rebase_child_paths(vfs_node_t dir, const char *old_prefix, const char *new_prefix)
{
    size_t old_len;
    size_t new_len;

    if (!dir || !old_prefix || !new_prefix) return;
    old_len = strlen(old_prefix);
    new_len = strlen(new_prefix);

    for (clist_t link = dir->child; link; link = link->next) {
        vfs_node_t      child = link->data;
        fatfs_handle_t *child_handle;

        if (!child) continue;
        child_handle = child->handle;
        if (child_handle && child_handle->path && strncmp(child_handle->path, old_prefix, old_len) == 0 && child_handle->path[old_len] == '/') {
            const char *suffix     = child_handle->path + old_len;
            size_t      suffix_len = strlen(suffix);
            char       *path       = malloc(new_len + suffix_len + 1);
            if (path) {
                memcpy(path, new_prefix, new_len);
                memcpy(path + new_len, suffix, suffix_len + 1);
                free(child_handle->path);
                child_handle->path = path;
            }
        }
        if (child->type & file_dir) fatfs_rebase_child_paths(child, old_prefix, new_prefix);
    }
}

/* Check whether a directory is empty. */
static int fatfs_directory_is_empty(const char *path)
{
    DIR     dir;
    FILINFO info;
    FRESULT res;

    res = f_opendir(&dir, path);
    if (res != FR_OK) return fatfs_result_to_errno(res);
    for (;;) {
        memset(&info, 0, sizeof(info));
        res = f_readdir(&dir, &info);
        if (res != FR_OK) {
            f_closedir(&dir);
            return fatfs_result_to_errno(res);
        }
        if (!info.fname[0]) {
            f_closedir(&dir);
            return 1;
        }
        if (!strcmp(info.fname, ".") || !strcmp(info.fname, "..")) continue;
        f_closedir(&dir);
        return 0;
    }
}

/* FatFs can move within a volume, but cannot replace a target. */
static int fatfs_vfs_rename(const vfs_rename_context_t *context)
{
    fatfs_handle_t *handle;
    fatfs_handle_t *new_parent;
    fatfs_handle_t *target_handle;
    char           *old_path;
    char           *new_path;
    FRESULT         res;

    if (!context || !context->source || !context->new_parent || !context->new_name) return -EINVAL;
    if (!fatfs_valid_name(context->new_name)) return -EINVAL;
    handle     = context->source->handle;
    new_parent = context->new_parent->handle;
    if (!handle || !handle->path || !new_parent || !new_parent->path || handle->mount != new_parent->mount) return -EXDEV;

    new_path = fatfs_join_path(new_parent->path, context->new_name);
    if (!new_path) return -ENOMEM;

    /* Close the open object before moving its path. */
    res = fatfs_close_object(handle);
    if (res != FR_OK) {
        free(new_path);
        return fatfs_result_to_errno(res);
    }

    /* FatFs cannot replace an existing entry; remove the validated target first. */
    if (context->target) {
        int target_is_dir;
        target_handle = context->target->handle;
        if (!target_handle || !target_handle->path || target_handle->mount != handle->mount) {
            free(new_path);
            return -EXDEV;
        }
        target_is_dir = target_handle->is_dir || (context->target->type & file_dir);
        res           = fatfs_close_object(target_handle);
        if (res == FR_OK && target_is_dir) {
            int empty = fatfs_directory_is_empty(target_handle->path);

            if (empty <= 0) {
                free(new_path);
                return empty < 0 ? empty : -ENOTEMPTY;
            }
        }
        if (res == FR_OK) res = f_unlink(target_handle->path);
        if (res != FR_OK) {
            free(new_path);
            return fatfs_result_to_errno(res);
        }
    }

    res = f_rename(handle->path, new_path);
    if (res != FR_OK) {
        free(new_path);
        return fatfs_result_to_errno(res);
    }

    /* Rebase cached descendants to the new directory path. */
    old_path     = handle->path;
    handle->path = new_path;
    if (handle->is_dir || (context->source->type & file_dir)) fatfs_rebase_child_paths(context->source, old_path, new_path);
    free(old_path);
    return EOK;
}

/* Persist VFS timestamps to the directory entry through FatFs. */
static int fatfs_vfs_setattr(vfs_node_t node)
{
    fatfs_handle_t *handle = node ? node->handle : NULL;
    if (!node || !handle || !handle->mount || !handle->path) return -EINVAL;
    fatfs_mount_opts_t *opts = &handle->mount->opts;
    if (!opts->quiet && (node->owner != opts->uid || node->group != opts->gid)) return -EPERM;

    int     exfat = handle->mount->fs.fs_type == FS_EXFAT;
    FILINFO fno;
    memset(&fno, 0, sizeof(fno));
    fatfs_unix_to_timestamp(node->writetime, node->writetime_ns, exfat, &fno.fdate, &fno.ftime, &fno.ftime10);
    uint16_t atime;
    uint8_t  atime10;
    fatfs_unix_to_timestamp(node->readtime, node->readtime_ns, exfat, &fno.adate, &atime, &atime10);
    fno.atime = exfat ? atime : 0;

    FRESULT res = f_utime(handle->path, &fno);
    if (res != FR_OK) return fatfs_result_to_errno(res);
    handle->info.fdate   = fno.fdate;
    handle->info.ftime   = fno.ftime;
    handle->info.ftime10 = fno.ftime10;
    handle->info.adate   = fno.adate;
    handle->info.atime   = fno.atime;
    fatfs_apply_attrs(node, handle);
    return EOK;
}

/* Report volume capacity and free clusters in cluster-sized units. */
static int fatfs_vfs_statfs(vfs_node_t node, vfs_statfs_info_t *info)
{
    fatfs_handle_t *handle = node ? node->handle : NULL;
    if (!handle || !handle->mount || !info) return -EINVAL;

    FATFS  *fs = NULL;
    DWORD   free_clst;
    FRESULT res = f_getfree(handle->mount->drive, &free_clst, &fs);
    if (res != FR_OK) return fatfs_result_to_errno(res);
    if (fs != &handle->mount->fs || fs->n_fatent < 2 || free_clst > fs->n_fatent - 2) return -EIO;

    info->magic        = fs->fs_type == FS_EXFAT ? EXFAT_SUPER_MAGIC : MSDOS_SUPER_MAGIC;
    info->block_size   = (uint64_t)fs->ssize * fs->csize;
    info->total_blocks = fs->n_fatent - 2;
    info->free_blocks  = free_clst;
    info->total_files  = 0;
    info->free_files   = 0;
    return info->block_size ? EOK : -EINVAL;
}

static struct vfs_callback fatfs_vfs_callbacks = {
    .mount         = fatfs_vfs_mount,
    .mount_options = fatfs_vfs_mount_options,
    .chmod         = fatfs_vfs_chmod,
    .unmount       = fatfs_vfs_unmount,
    .open          = fatfs_vfs_open,
    .close         = fatfs_vfs_close,
    .read          = fatfs_vfs_read,
    .write         = fatfs_vfs_write,
    .readlink      = fatfs_vfs_readlink,
    .mkdir         = fatfs_vfs_mkdir,
    .mkfile        = fatfs_vfs_mkfile,
    .link          = fatfs_vfs_no_link,
    .symlink       = fatfs_vfs_no_link,
    .stat          = fatfs_vfs_stat,
    .ioctl         = vfs_stub_ioctl_notty,
    .dup           = fatfs_vfs_dup,
    .poll          = vfs_poll_all,
    .free          = fatfs_vfs_free,
    .del           = fatfs_vfs_delete,
    .rename        = fatfs_vfs_rename,
    .resize        = fatfs_vfs_resize,
    .sync          = fatfs_vfs_sync,
    .statfs        = fatfs_vfs_statfs,
    .setattr       = fatfs_vfs_setattr,
    .name_hash     = fatfs_vfs_name_hash,
    .name_compare  = fatfs_vfs_name_compare,
    .getflags      = fatfs_vfs_getflags,
    .setflags      = fatfs_vfs_setflags,
};

/* Register the fatfs filesystem with the VFS layer. */
void fatfs_vfs_regist(void)
{
    f_setcp(936); // Default active code page (GBK) for SFN
    fatfs_vfs_id = vfs_regist_fs_flags("fatfs", &fatfs_vfs_callbacks, VFS_FS_CASEFOLD);
    if (fatfs_vfs_id & ERRNO_MASK) plogk("fatfs: Register error (%d)\n", fatfs_vfs_id);
    if (!(fatfs_vfs_id & ERRNO_MASK)) plogk("fatfs: Filesystem registered (fsid=%d)\n", fatfs_vfs_id);
}

/* Mount a FatFs volume at a VFS path. */
int fatfs_vfs_mount_volume(const char *src, const char *path)
{
    vfs_node_t node;
    int        status;

    if (!src || !path) return -EINVAL;

    status = vfs_mkdir(path);
    if (status != EOK) return status;

    node = vfs_open(path);
    if (!node) return -ENOENT;
    if (node->is_mount) {
        vfs_close(node);
        return EOK;
    }

    status = vfs_mount(src, node, "fatfs", 0, NULL);
    vfs_close(node);
    return status;
}

#endif
