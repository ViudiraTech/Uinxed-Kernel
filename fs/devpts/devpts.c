/*
 *
 *      devpts.c
 *      UNIX98 pseudoterminal filesystem.
 *
 *      2026/12/19 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/core/inotify.h>
#include <fs/devpts/devpts.h>
#include <kernel/debug/printk.h>
#include <kernel/kdev_t.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <process/process.h>

static const tmpfs_device_ops_t *const pty_ops = DEVPTS_PTY_OPS;
static int                             devpts_id;
static spinlock_t                      devpts_lock;
static uint32_t                        active_pairs;
static uint32_t                        next_device = 256;

/* Parse a single unsigned option, rejecting invalid digits and overflow. */
static int devpts_number(const char *p, const char *end, unsigned int base, uint32_t *out)
{
    uint32_t value = 0;
    if (p == end) return -EINVAL;
    while (p < end) {
        unsigned int digit = *p++ - '0';
        if (digit >= base || value > (UINT32_MAX - digit) / base) return -EINVAL;
        value = value * base + digit;
    }
    *out = value;
    return EOK;
}

/* Apply comma-separated mount options to the devpts defaults. */
static int devpts_parse(const char *data, devpts_options_t *opts)
{
    *opts = (devpts_options_t) {.uid = UINT32_MAX, .gid = UINT32_MAX, .mode = 0600, .max = CONFIG_UNIX98_PTY_MAX};
    while (data && *data) {
        const char *p   = data;
        const char *end = strchr(p, ',');
        data            = end ? end + 1 : NULL;
        if (!end) end = p + strlen(p);
        if (p == end || (end - p == 11 && !strncmp(p, "newinstance", 11))) continue;

        const char *eq = memchr(p, '=', end - p);
        if (!eq) return -EINVAL;
        size_t   len      = eq - p;
        bool     mode     = len == 4 && !strncmp(p, "mode", len);
        bool     ptmxmode = len == 8 && !strncmp(p, "ptmxmode", len);
        uint32_t value;

        if (devpts_number(eq + 1, end, mode || ptmxmode ? 8 : 10, &value)) return -EINVAL;
        if (mode)
            opts->mode = value & 07777;
        else if (ptmxmode)
            opts->ptmxmode = value & 07777;
        else if (len == 3 && !strncmp(p, "uid", len) && value != UINT32_MAX)
            opts->uid = value;
        else if (len == 3 && !strncmp(p, "gid", len) && value != UINT32_MAX)
            opts->gid = value;
        else if (len == 3 && !strncmp(p, "max", len) && value <= CONFIG_UNIX98_PTY_MAX)
            opts->max = value;
        else
            return -EINVAL;
    }
    return EOK;
}

/* Format a snapshot of the mount options for procfs. */
static void devpts_show_options(vfs_node_t root, char *buf, size_t size)
{
    devpts_instance_t *instance = root->handle;
    spin_lock(&devpts_lock);
    devpts_options_t opts = instance->options;
    spin_unlock(&devpts_lock);
    size_t n = 0;

    if (opts.uid != UINT32_MAX) n += snprintf(buf, size, ",uid=%u", opts.uid);
    if (opts.gid != UINT32_MAX && n < size) n += snprintf(buf + n, size - n, ",gid=%u", opts.gid);
    if (n < size) n += snprintf(buf + n, size - n, ",mode=%o,ptmxmode=%o", opts.mode, opts.ptmxmode);
    if (opts.max != CONFIG_UNIX98_PTY_MAX && n < size) snprintf(buf + n, size - n, ",max=%u", opts.max);
}

/* Only the filesystem publishes children. No user pathname is used for allocation. */
static int devpts_publish(vfs_node_t root, const char *name, void *pair, dev_t rdev, const devpts_options_t *opts, vfs_node_t *out)
{
    devpts_entry_t *entry = calloc(1, sizeof(*entry));
    if (!entry) return -ENOMEM;

    entry->pair = pair;
    int        status;
    vfs_node_t node = vfs_reserve_child(root, name, &status);
    if (!node) {
        free(entry);
        return status;
    }

    process_t *proc = process_current();
    node->root      = root;
    node->handle    = entry;
    node->type      = file_stream | (pair ? file_pts : file_ptmx);
    node->flags |= VFS_NODE_NOCACHE | VFS_NODE_DELETE_SYNC;
    node->mode = node->permissions = pair ? opts->mode : opts->ptmxmode;
    node->owner                    = pair && opts->uid != UINT32_MAX ? opts->uid : (proc ? proc->fsuid : 0);
    node->group                    = pair && opts->gid != UINT32_MAX ? opts->gid : (proc ? proc->fsgid : 0);
    node->inode                    = pair ? MINOR(rdev) + 3 : 2;
    node->rdev                     = rdev;
    node->blksz                    = 1024;
    *out                           = node;

    if (pair) vfs_node_retain(node);
    vfs_publish_child(node);

    if (pair) inotify_notify_create(root, node);
    return EOK;
}

/* Create an instance and its ptmx node, or update the options on remount. */
static int devpts_mount(vfs_node_t root, const char *data, bool remount)
{
    devpts_options_t opts;
    int              status = devpts_parse(data, &opts);

    if (status) return status;
    if (remount) {
        devpts_instance_t *instance = root->handle;
        spin_lock(&devpts_lock);
        instance->options    = opts;
        instance->ptmx->mode = instance->ptmx->permissions = opts.ptmxmode;
        spin_unlock(&devpts_lock);
        return EOK;
    }

    /* The VFS has no mount stacking. Never expose or discard existing entries. */
    if (root->child) return -EBUSY;
    devpts_instance_t *instance = calloc(1, sizeof(*instance));

    if (!instance) return -ENOMEM;
    instance->options        = opts;
    instance->root           = root;
    instance->covered_handle = root->handle;
    instance->covered_dev    = root->dev;
    instance->covered_mode   = root->mode;
    instance->covered_owner  = root->owner;
    instance->covered_group  = root->group;
    instance->covered_inode  = root->inode;
    root->dev                = MKDEV(0, __atomic_fetch_add(&next_device, 1, __ATOMIC_RELAXED));
    status                   = devpts_publish(root, "ptmx", NULL, MKDEV(PTMX_MAJOR, PTMX_MINOR), &opts, &instance->ptmx);

    if (status) {
        root->dev = instance->covered_dev;
        free(instance);
        return status;
    }
    root->handle = instance;
    root->inode  = 1;
    root->owner = root->group = 0;
    root->mode = root->permissions = 0755;

    return EOK;
}

/* Restore the covered directory before freeing the mount instance. */
static void devpts_unmount(void *handle)
{
    devpts_instance_t *instance = handle;
    vfs_node_t         root     = instance->root;
    root->handle                = instance->covered_handle;
    root->dev                   = instance->covered_dev;
    root->owner                 = instance->covered_owner;
    root->group                 = instance->covered_group;
    root->inode                 = instance->covered_inode;
    root->flags &= ~(MOUNT_FLAG_RDONLY | MOUNT_FLAG_NOSUID | MOUNT_FLAG_NODEV | MOUNT_FLAG_NOEXEC);
    root->mode = root->permissions = instance->covered_mode;
    free(instance);
}

/* A legacy 5:2 node uses its sibling "pts". A local ptmx uses its own mount. */
int devpts_alloc_index(vfs_node_t ptmx, vfs_node_t *out)
{
    vfs_node_t root = ptmx->fsid == devpts_id ? vfs_node_retain(ptmx->parent) : vfs_open_sibling(ptmx, "pts");
    if (!root) return -ENODEV;
    if (root->fsid != devpts_id || !root->is_mount || !root->handle) {
        vfs_close(root);
        return -ENODEV;
    }

    devpts_instance_t *instance = root->handle;
    spin_lock(&devpts_lock);
    if (active_pairs < CONFIG_UNIX98_PTY_MAX) {
        for (unsigned int i = 0; i < instance->options.max; i++) {
            uint64_t mask = 1ULL << (i % 64);
            if (instance->ids[i / 64] & mask) continue;
            instance->ids[i / 64] |= mask;
            active_pairs++;
            spin_unlock(&devpts_lock);
            *out = root;
            return (int)i;
        }
    }
    spin_unlock(&devpts_lock);
    vfs_close(root);

    return -ENOSPC;
}

/* Release the PTY number and drop the mount reference held by the pair. */
void devpts_release_index(vfs_node_t root, unsigned int index)
{
    devpts_instance_t *instance = root->handle;
    spin_lock(&devpts_lock);
    instance->ids[index / 64] &= ~(1ULL << (index % 64));
    active_pairs--;
    spin_unlock(&devpts_lock);
    vfs_close(root);
}

/* Publish the numbered slave with the ownership and mode selected for this mount. */
int devpts_create_slave(vfs_node_t root, unsigned int index, void *pair, vfs_node_t *out)
{
    devpts_instance_t *instance = root->handle;
    spin_lock(&devpts_lock);
    devpts_options_t opts = instance->options;
    spin_unlock(&devpts_lock);
    char name[16];
    snprintf(name, sizeof(name), "%u", index);
    return devpts_publish(root, name, pair, MKDEV(PTS_MAJOR, index), &opts, out);
}

/* Return the associated PTY pair under the lifetime lock, or NULL after master close. */
void *devpts_get_pair(vfs_node_t slave)
{
    return ((devpts_entry_t *)slave->handle)->pair;
}

/* Clear the pair under the lifetime lock so new slave opens fail during teardown. */
void devpts_clear_pair(vfs_node_t slave)
{
    ((devpts_entry_t *)slave->handle)->pair = NULL;
}

/* Free the per-node entry after the last VFS reference is dropped. */
static int devpts_free(void *handle)
{
    free(handle);
    return EOK;
}

/* Reject userspace attempts to create files, directories or links in devpts. */
static int devpts_deny_create(void *parent, const char *name, vfs_node_t node)
{
    (void)parent;
    (void)name;
    (void)node;
    return -EPERM;
}

/* Keep userspace from removing ptmx or a live slave node. */
static int devpts_deny_delete(void *parent, vfs_node_t node)
{
    (void)parent;
    (void)node;
    return -EPERM;
}

/* Both ends use the PTY driver. Only the legacy multiplexer lives in devtmpfs. */
static int devpts_open(vfs_node_t node, uint64_t flags, void **data)
{
    if (node->type & file_dir) return EOK;
    if (node->root->flags & MOUNT_FLAG_NODEV) return -EACCES;
    return pty_ops->open(node, flags, data);
}

/* Read from the PTY endpoint associated with this open file. */
static int64_t devpts_read(vfs_node_t node, void *data, uint64_t flags, void *buf, size_t offset, size_t size)
{
    return pty_ops->file_read(node, data, flags, buf, offset, size);
}

/* Pass output to the PTY driver for delivery to the peer. */
static int64_t devpts_write(vfs_node_t node, void *data, uint64_t flags, const void *buf, size_t offset, size_t size)
{
    return pty_ops->file_write(node, data, flags, buf, offset, size);
}

/* Forward terminal control requests to the PTY driver. */
static int devpts_ioctl(vfs_node_t node, void *data, uint64_t flags, size_t request, void *arg)
{
    return pty_ops->file_ioctl(node, data, flags, request, arg);
}

/* Query the PTY endpoint for the requested readiness events. */
static int devpts_poll(vfs_node_t node, void *data, uint64_t flags, size_t events)
{
    return pty_ops->file_poll(node, data, flags, events);
}

/* Return the PTY endpoint notification source for poll and epoll. */
static vfs_poll_source_t *devpts_poll_source(vfs_node_t node, void *data)
{
    return pty_ops->file_poll_source(node, data);
}

/* Register devpts only when a PTY driver is available. */
void devpts_regist(void)
{
    if (!pty_ops) return;

    struct vfs_callback callbacks = {
        .mount_options    = devpts_mount,
        .show_options     = devpts_show_options,
        .unmount          = devpts_unmount,
        .free             = devpts_free,
        .mkdir            = devpts_deny_create,
        .mkfile           = devpts_deny_create,
        .link             = devpts_deny_create,
        .symlink          = devpts_deny_create,
        .delete           = devpts_deny_delete,
        .file_open        = devpts_open,
        .file_release     = pty_ops->release,
        .file_read        = devpts_read,
        .file_write       = devpts_write,
        .file_poll        = devpts_poll,
        .file_poll_source = devpts_poll_source,
        .file_ioctl       = devpts_ioctl,
    };

    devpts_id = vfs_regist_fs_flags("devpts", &callbacks, VFS_FS_NODEV);
    if (devpts_id & ERRNO_MASK) plogk("devpts: Register error (%d)\n", devpts_id);
    if (!(devpts_id & ERRNO_MASK)) plogk("devpts: Filesystem registered (fsid=%d)\n", devpts_id);
}
