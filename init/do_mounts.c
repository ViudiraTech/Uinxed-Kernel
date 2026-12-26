/*
 *
 *      do_mounts.c
 *      Root filesystem mount selection
 *
 *      2026/12/24 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <boot/limine_module.h>
#include <fs/core/vfs.h>
#include <fs/cpio/cpio.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <init/do_mounts.h>
#include <kernel/cmdline/cmdline.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>

/* Compare an identifier prefix ignoring ASCII case. */
static bool prefix_nocase_equal(const char *candidate, const char *wanted, size_t length)
{
    if (!candidate || !wanted || !length) return false;
    for (size_t i = 0; i < length; i++) {
        char a = candidate[i];
        char b = wanted[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (!a || a != b) return false;
    }
    return true;
}

/* Parse a full decimal unsigned value. */
static int parse_decimal_uint(const char *text, size_t length, uint32_t *value)
{
    uint64_t result = 0;

    if (!text || !length || !value) return -EINVAL;
    for (size_t i = 0; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') return -EINVAL;
        result = (result * 10) + (uint64_t)(text[i] - '0');
        if (result > UINT32_MAX) return -EINVAL;
    }

    *value = (uint32_t)result;
    return EOK;
}

/* Parse a signed decimal partition offset. */
static int parse_partnroff(const char *text, int *offset)
{
    bool     negative = false;
    uint32_t value    = 0;
    int      status;

    if (!text || !text[0] || !offset) return -EINVAL;
    if (*text == '+' || *text == '-') {
        negative = *text == '-';
        text++;
    }
    status = parse_decimal_uint(text, strlen(text), &value);

    if (status != EOK || value > 0x7fffffffU) return -EINVAL;
    *offset = negative ? -(int)value : (int)value;

    return EOK;
}

/* Find a partition by PARTUUID, including an optional PARTNROFF suffix. */
static int find_partuuid_device(const char *wanted, devtmpfs_block_info_t *out)
{
    devtmpfs_block_info_t disk;
    int                   offset = 0;

    if (!wanted || !wanted[0]) return -EINVAL;
    const char *slash       = strchr(wanted, '/');
    size_t      compare_len = slash ? (size_t)(slash - wanted) : strlen(wanted);
    if (!compare_len) return -EINVAL;
    if (slash) {
        if (strncmp(slash + 1, "PARTNROFF=", 10) != 0) return -EINVAL;
        if (parse_partnroff(slash + 1 + 10, &offset) != EOK) return -EINVAL;
    }
    for (size_t index = 0; devtmpfs_block_snapshot(index, &disk) == EOK; index++) {
        if (disk.partition) {
            blockdev_release(&disk.device);
            continue;
        }
        partition_table_t table;
        if (partition_scan(&disk.device, &table) == EOK) {
            for (size_t part = 0; part < table.count; part++) {
                const partition_info_t *info = &table.partitions[part];
                char                    uuid[PARTITION_UUID_STRING_SIZE];
                if (partition_format_uuid(&table, info, uuid, sizeof(uuid)) != EOK || !prefix_nocase_equal(uuid, wanted, compare_len)) continue;
                int64_t target = (int64_t)info->number + offset;
                if (offset && (target <= 0 || target > UINT32_MAX || !partition_find(&table, (uint32_t)target))) {
                    partition_table_destroy(&table);
                    blockdev_release(&disk.device);
                    return -ENODEV;
                }
                dev_t rdev = disk.rdev + (uint32_t)target;
                partition_table_destroy(&table);
                blockdev_release(&disk.device);
                return devtmpfs_find_block_by_dev(rdev, out);
            }
            partition_table_destroy(&table);
        }
        blockdev_release(&disk.device);
    }
    return -ENODEV;
}

/* Find a GPT partition by PARTLABEL. */
static int find_partlabel_device(const char *wanted, devtmpfs_block_info_t *out)
{
    devtmpfs_block_info_t disk;

    if (!wanted || !wanted[0]) return -ENODEV;
    for (size_t index = 0; devtmpfs_block_snapshot(index, &disk) == EOK; index++) {
        if (disk.partition) {
            blockdev_release(&disk.device);
            continue;
        }
        partition_table_t table;
        if (partition_scan(&disk.device, &table) == EOK) {
            if (table.type == PARTITION_TABLE_GPT) {
                for (size_t part = 0; part < table.count; part++) {
                    const partition_info_t *info = &table.partitions[part];
                    if (!info->name[0] || !streq(info->name, wanted)) continue;
                    dev_t rdev = disk.rdev + info->number;
                    partition_table_destroy(&table);
                    blockdev_release(&disk.device);
                    return devtmpfs_find_block_by_dev(rdev, out);
                }
            }
            partition_table_destroy(&table);
        }
        blockdev_release(&disk.device);
    }
    return -ENODEV;
}

/* Parse a decimal major:minor or hexadecimal device number. */
static int resolve_devnum(const char *spec, devtmpfs_block_info_t *out)
{
    const char *first  = strchr(spec, ':');
    const char *second = first ? strchr(first + 1, ':') : NULL;

    if (first) {
        uint32_t major, minor, extra;
        if (parse_decimal_uint(spec, (size_t)(first - spec), &major) != EOK) return -EINVAL;
        if (second) {
            if (parse_decimal_uint(first + 1, (size_t)(second - first - 1), &minor) != EOK) return -EINVAL;
            if (parse_decimal_uint(second + 1, strlen(second + 1), &extra) != EOK) return -EINVAL;
        } else if (parse_decimal_uint(first + 1, strlen(first + 1), &minor) != EOK) {
            return -EINVAL;
        }
        if (major > 0xfffU || minor > 0xfffffU) return -EINVAL;
        return devtmpfs_find_block_by_dev(MKDEV(major, minor), out);
    }

    const char *cursor = spec;
    if (cursor[0] == '0' && (cursor[1] == 'x' || cursor[1] == 'X')) cursor += 2;
    if (!cursor[0]) return -EINVAL;

    uint64_t encoded = 0;
    for (; *cursor; cursor++) {
        unsigned digit;
        if (*cursor >= '0' && *cursor <= '9')
            digit = (unsigned)(*cursor - '0');
        else if (*cursor >= 'a' && *cursor <= 'f')
            digit = (unsigned)(*cursor - 'a' + 10);
        else if (*cursor >= 'A' && *cursor <= 'F')
            digit = (unsigned)(*cursor - 'A' + 10);
        else
            return -EINVAL;
        if (encoded > (UINT32_MAX >> 4)) return -EINVAL;
        encoded = (encoded << 4) | digit;
    }

    uint32_t value = (uint32_t)encoded;
    uint32_t major = (value & 0xfff00U) >> 8;
    uint32_t minor = (value & 0xffU) | ((value >> 12) & 0xfff00U);
    return devtmpfs_find_block_by_dev(MKDEV(major, minor), out);
}

/* Parse a root= value into a published block device. */
static int resolve_root_device(const char *spec, devtmpfs_block_info_t *out)
{
    if (!spec || !spec[0]) return -EINVAL;
    if (!strncmp(spec, "PARTUUID=", 9)) return find_partuuid_device(spec + 9, out);
    if (!strncmp(spec, "PARTLABEL=", 10)) return find_partlabel_device(spec + 10, out);
    if (!strncmp(spec, "/dev/", 5)) {
        const char *name = spec + 5;
        if (!name[0] || strchr(name, '/')) return -EINVAL;
        return devtmpfs_find_block_by_path(spec, out);
    }
    return resolve_devnum(spec, out);
}

/* Mount the root device selected by the root= command line option. */
static void mount_root_device(void)
{
    char        root_opt[256];
    const char *root = cmdline_get_option("root", root_opt, sizeof(root_opt));
    const char *spec = root ? root : "";

    devtmpfs_block_info_t info;
    if (resolve_root_device(spec, &info) != EOK) panic("VFS: Unable to mount root fs on \"%s\" or unknown-block(%u,%u)", spec, 0U, 0U);

    uint32_t major  = MAJOR(info.rdev);
    uint32_t minor  = MINOR(info.rdev);
    int      status = vfs_mount_auto(info.path, get_rootdir(), 0, NULL);

    blockdev_release(&info.device);
    if (status != EOK) panic("VFS: Unable to mount root fs on \"%s\" or unknown-block(%u,%u)", spec, major, minor);

    plogk("vfs: Mounted root filesystem from %s.\n", info.path);
}

/* Mount the boot root filesystem from initramfs or root=. */
void mount_root_filesystem(void)
{
    if (get_lmodule("initramfs")) {
        if (vfs_mount(NULL, get_rootdir(), "tmpfs", 0, NULL) != EOK) panic("VFS: Unable to mount tmpfs on the root directory.");
        init_cpio();
        plogk("vfs: Mounted root filesystem from initramfs.\n");
        return;
    }
    mount_root_device();
}
