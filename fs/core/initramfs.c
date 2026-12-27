/*
 *
 *      initramfs.c
 *      Initramfs archive unpacking
 *
 *      2025/11/2 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <boot/limine_module.h>
#include <fs/core/initramfs.h>
#include <fs/core/vfs.h>
#include <fs/tmpfs/tmpfs.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/cpio.h>
#include <libs/util/gzip.h>
#include <mem/heap.h>

/* Detect a gzip-compressed initramfs module. */
static bool initramfs_is_gzip(const uint8_t *data, size_t size)
{
    return data && size >= 2 && data[0] == 0x1F && data[1] == 0x8B;
}

/* Check the raw newc archive magic before handing the buffer to the parser. */
static bool initramfs_is_newc(const uint8_t *data, size_t size)
{
    return data && size >= INITRAMFS_NEWC_MAGIC_SIZE && (!memcmp(data, CPIO_NEWC_MAGIC, INITRAMFS_NEWC_MAGIC_SIZE) || !memcmp(data, CPIO_NEWC_CRC_MAGIC, INITRAMFS_NEWC_MAGIC_SIZE));
}

/* Reject absolute paths, empty components and traversal before touching VFS. */
static bool initramfs_make_path(const cpio_newc_entry_t *entry, char path[CPIO_NAME_MAX + 2])
{
    const char *name   = entry->name;
    size_t      length = entry->name_length;

    if (!name || !length || length > CPIO_NAME_MAX) return false;
    while (length >= 2 && name[0] == '.' && name[1] == '/') {
        name += 2;
        length -= 2;
    }
    if (!length || name[0] == '/' || length > CPIO_NAME_MAX) return false;
    if (length == 1 && name[0] == '.') {
        memcpy(path, "/.", 3);
        return true;
    }

    size_t component_start = 0;
    for (size_t i = 0; i <= length; i++) {
        if (i != length && name[i] != '/') continue;
        size_t component_length = i - component_start;
        if (!component_length || (component_length == 1 && name[component_start] == '.') || (component_length == 2 && name[component_start] == '.' && name[component_start + 1] == '.')) return false;
        component_start = i + 1;
    }

    path[0] = '/';
    memcpy(path + 1, name, length);
    path[length + 1] = '\0';
    return true;
}

/* Create every intermediate directory of a path. */
static int initramfs_ensure_parents(char *path)
{
    for (char *slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash     = '\0';
        int status = vfs_mkdir_mode(path, 0755);
        *slash     = '/';
        if (status != EOK && status != -EEXIST) return status;
    }
    return EOK;
}

/* Apply archive mode, ownership and timestamp to a VFS node. */
static void initramfs_set_metadata(vfs_node_t node, const cpio_newc_entry_t *entry)
{
    node->mode = node->permissions = (uint16_t)(entry->mode & 07777);
    node->owner                    = entry->uid;
    node->group                    = entry->gid;
    node->birthtime                = 0;
    node->birthtime_ns             = 0;
    node->birthtime_valid          = false;
    node->createtime = node->readtime = node->writetime = entry->mtime;
}

/* Install one archive entry (dir, symlink or regular file) into the VFS. */
static int initramfs_install_entry(const cpio_newc_entry_t *entry, char *path, bool zero_copy)
{
    uint32_t file_type = entry->mode & CPIO_MODE_IFMT;
    int      status    = initramfs_ensure_parents(path);

    if (status != EOK) return status;
    if (file_type == CPIO_MODE_IFDIR) {
        status = vfs_mkdir_mode(path, (uint16_t)(entry->mode & 07777));
        if (status != EOK && status != -EEXIST) return status;
        vfs_node_t node = vfs_open(path);
        if (!node) return -ENOENT;
        if (!(node->type & file_dir)) {
            vfs_close(node);
            return -ENOTDIR;
        }
        initramfs_set_metadata(node, entry);
        vfs_close(node);
        return EOK;
    }
    if (file_type == CPIO_MODE_IFLNK) {
        if (memchr(entry->data, '\0', entry->data_size)) return -EINVAL;
        char *target = malloc(entry->data_size + 1);
        if (!target) return -ENOMEM;
        if (entry->data_size) memcpy(target, entry->data, entry->data_size);
        target[entry->data_size] = '\0';
        status                   = vfs_symlink(path, target);
        free(target);
        if (status != EOK && status != -EEXIST) return status;
        vfs_node_t node = vfs_open_nofollow(path);
        if (!node) return -ENOENT;
        initramfs_set_metadata(node, entry);
        vfs_close(node);
        return EOK;
    }

    if (file_type != CPIO_MODE_IFREG) return -EOPNOTSUPP;
    status = vfs_mkfile_mode(path, (uint16_t)(entry->mode & 07777));
    if (status != EOK && status != -EEXIST) return status;

    vfs_node_t node = vfs_open(path);
    if (!node) return -ENOENT;
    if ((node->type & (file_dir | file_symlink | file_block)) || !(node->handle)) {
        vfs_close(node);
        return -EINVAL;
    }
    if (zero_copy) {
        status = tmpfs_adopt_file_data(node, entry->data, entry->data_size);
    } else {
        status = tmpfs_resize(node->handle, 0);
        if (status == EOK && entry->data_size) {
            int64_t written = vfs_write(node, entry->data, 0, entry->data_size);
            if (written < 0) {
                status = (int)written;
            } else if ((size_t)written == entry->data_size) {
                status = EOK;
            } else {
                status = -EIO;
            }
        }
    }
    if (status == EOK) initramfs_set_metadata(node, entry);
    vfs_close(node);
    return status;
}

/* Extract the initramfs module into the VFS as the root filesystem. */
int initramfs_unpack(void)
{
    lmodule_t *module = get_lmodule("initramfs");
    if (!module) return -ENOENT;

    vfs_node_t root = get_rootdir();
    if (!root->is_mount) {
        int mount_status = vfs_mount(NULL, root, "tmpfs", 0, NULL);
        if (mount_status != EOK) {
            plogk("initramfs: Cannot mount tmpfs on the root directory: %d\n", mount_status);
            return mount_status;
        }
    }

    const uint8_t *archive        = module->data;
    size_t         archive_size   = module->size;
    uint8_t       *decompressed   = NULL;
    bool           was_compressed = false;
    int            status         = EOK;

    if (initramfs_is_gzip(archive, archive_size)) {
        status = gzip_decompress(module->data, module->size, &decompressed, &archive_size);
        if (status != EOK) {
            plogk("initramfs: Gzip decompression failed: %d\n", status);
            return status;
        }
        archive        = decompressed;
        was_compressed = true;
    }
    if (!initramfs_is_newc(archive, archive_size)) {
        plogk("initramfs: Unsupported or malformed archive.\n");
        if (decompressed) free(decompressed);
        return -EBADMSG;
    }

    cpio_newc_reader_t reader;
    cpio_newc_reader_init(&reader, archive, archive_size);

    size_t entries = 0;
    bool   trailer = false;
    int    failure = EOK;
    while (!trailer) {
        cpio_newc_entry_t entry;
        status = cpio_newc_next(&reader, &entry);
        if (status == CPIO_NEWC_END) {
            trailer = true;
            break;
        }
        if (status != EOK) {
            failure = status;
            break;
        }

        char path[CPIO_NAME_MAX + 2];
        if (!initramfs_make_path(&entry, path)) {
            failure = -EINVAL;
            break;
        }
        if (!strcmp(path, "/TRAILER!!!")) {
            trailer = true;
            break;
        }
        if (!strcmp(path, "/.")) continue;

        status = initramfs_install_entry(&entry, path, !was_compressed);
        if (status == -EOPNOTSUPP) {
            plogk("initramfs: Skipping unsupported entry %s (mode %o)\n", path, entry.mode);
            continue;
        }
        if (status != EOK) {
            plogk("initramfs: Cannot install %s: %d\n", path, status);
            failure = status;
            break;
        }
        entries++;
    }

    if (decompressed) free(decompressed);
    if (failure != EOK || !trailer) {
        if (failure == EOK) failure = -EBADMSG;
        plogk("initramfs: Archive rejected after %zu entries: %d%s\n", entries, failure, trailer ? "" : " (missing trailer)");
        return failure;
    }
    return EOK;
}
