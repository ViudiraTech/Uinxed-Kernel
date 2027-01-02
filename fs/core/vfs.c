/*
 *
 *      vfs.c
 *      Virtual file system
 *
 *      2025/11/2 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <fs/core/dcache.h>
#include <fs/core/icache.h>
#include <fs/core/inotify.h>
#include <fs/core/vfs.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/frame.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <mem/pagecache.h>
#include <process/fcntl.h>
#include <process/process.h>
#include <process/uaccess.h>
#include <sync/mutex.h>

/* Largest slice of a userspace buffer moved in one VFS call. */
#define VFS_USER_IO_CHUNK PAGE_4K_SIZE

/* Extended attribute namespaces supported by the VFS. */
enum vfs_xattr_namespace { VFS_XATTR_USER, VFS_XATTR_TRUSTED, VFS_XATTR_SECURITY };

vfs_node_t      rootdir = 0;
static mutex_t  vfs_namespace_lock;
static mutex_t  vfs_rename_serial_lock;
static uint64_t vfs_next_ino      = 1;
static uint64_t vfs_next_mount_id = 1;

struct vfs_callback vfs_empty_callback;
vfs_callback_t      fs_callbacks[256] = {[0] = &vfs_empty_callback};
static const char  *fs_names[256];
static uint32_t     fs_flags[256];
static uint32_t     fs_magics[256];
static int          fs_nextid = 1;

/* Persist metadata changed by the VFS into the filesystem. */
static int vfs_persist_attr(vfs_node_t node)
{
    if (!node || callbackof(node, setattr) == vfs_empty_callback.setattr) return EOK;
    return callbackof(node, setattr)(node);
}

/* Return -EPERM when immutable or append-only flags forbid a change. */
static int vfs_flag_guard(vfs_node_t node, int allow_append)
{
    uint32_t flags = vfs_node_fileflags(node);
    if (flags & FS_IMMUTABLE_FL) return -EPERM;
    if (!allow_append && (flags & FS_APPEND_FL)) return -EPERM;
    return EOK;
}

/* Check immutable/append-only constraints for a data write. */
static int vfs_write_flag_guard(vfs_node_t node, uint64_t file_flags, size_t offset)
{
    uint32_t flags = vfs_node_fileflags(node);
    if (flags & FS_IMMUTABLE_FL) return -EPERM;
    if (flags & FS_APPEND_FL) {
        if (!(file_flags & O_APPEND)) return -EPERM;
        if ((uint64_t)offset != node->size) return -EPERM;
    }
    return EOK;
}

/* Read the current realtime clock into seconds and nanoseconds. */
static void vfs_current_timestamp(int64_t *seconds, int32_t *nanoseconds)
{
    int64_t now_ns = timer_realtime_ns();
    *seconds       = now_ns / TIMER_NSEC_PER_SEC;
    *nanoseconds   = (int32_t)(now_ns % TIMER_NSEC_PER_SEC);
}

/* Update a node's atime. */
static void vfs_touch_access(vfs_node_t node)
{
    if (!node || vfs_mount_is_readonly(node)) return;
    int64_t now;
    int32_t now_ns;
    vfs_current_timestamp(&now, &now_ns);

    if (node->readtime == now) return;
    int64_t old_readtime    = node->readtime;
    int32_t old_readtime_ns = node->readtime_ns;
    node->readtime          = now;
    node->readtime_ns       = now_ns;

    if (vfs_persist_attr(node) != EOK) {
        node->readtime    = old_readtime;
        node->readtime_ns = old_readtime_ns;
    }
    vfs_icache_publish(node);
}

/* Update a node's mtime and ctime. */
static void vfs_touch_modify(vfs_node_t node)
{
    if (!node) return;
    int64_t now    = 0;
    int32_t now_ns = 0;
    vfs_current_timestamp(&now, &now_ns);
    node->writetime     = now;
    node->writetime_ns  = now_ns;
    node->createtime    = now;
    node->createtime_ns = now_ns;
    vfs_icache_publish(node);
}

/* Update a node's ctime. */
static void vfs_touch_change(vfs_node_t node)
{
    if (!node) return;
    int64_t now    = 0;
    int32_t now_ns = 0;
    vfs_current_timestamp(&now, &now_ns);
    node->createtime    = now;
    node->createtime_ns = now_ns;
    vfs_icache_publish(node);
}

/* A successful namespace removal changes the inode's link count immediately. */
static void vfs_inode_drop_link(vfs_node_t node)
{
    if (!node) return;
    if (node->nlink) node->nlink--;
    vfs_icache_publish(node);
}

/*
 * Check file access permissions against the current process.
 * Returns 0 if access is granted, -EACCES otherwise.
 * Kernel-internal calls (no process context) and root (uid==0) bypass checks.
 */
int vfs_access_check_process(vfs_node_t node, uint32_t access_mask, process_t *proc)
{
    if (!node) return -EACCES;
    if (!proc) return 0;
    if (proc->fsuid == 0) {
        if ((access_mask & VFS_ACCESS_X) && !(node->type & file_dir) && !(node->mode & 0111)) return -EACCES;
        return 0;
    }
    if (proc->fsuid == node->owner && (node->mode & (access_mask << 6)) == (access_mask << 6)) return 0;
    if (process_in_group(proc, node->group) && (node->mode & (access_mask << 3)) == (access_mask << 3)) return 0;
    if ((node->mode & access_mask) == access_mask) return 0;
    return -EACCES;
}

/* VFS operation: access check. */
int vfs_access_check(vfs_node_t node, uint32_t access_mask)
{
    return vfs_access_check_process(node, access_mask, process_current());
}

/* Change a node's permission bits on behalf of a specific process. */
int vfs_chmod_process(vfs_node_t node, uint16_t mode, process_t *proc)
{
    if (!node || !proc) return -EINVAL;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    int guard = vfs_flag_guard(node, 0);
    if (guard != EOK) return guard;
    if (proc->fsuid != 0 && proc->fsuid != node->owner) return -EPERM;
    mode &= 07777;
    if (proc->fsuid != 0 && !process_in_group(proc, node->group)) mode &= (uint16_t)~02000;
    if (callbackof(node, chmod) != vfs_empty_callback.chmod) {
        int result = callbackof(node, chmod)(node, mode);
        if (result != EOK) return result;
    }
    uint16_t old_mode        = node->mode;
    uint32_t old_permissions = node->permissions;
    int64_t  old_ctime       = node->createtime;
    node->mode               = mode;
    node->permissions        = mode;
    vfs_touch_change(node);
    int result = vfs_persist_attr(node);
    if (result != EOK) {
        node->mode        = old_mode;
        node->permissions = old_permissions;
        node->createtime  = old_ctime;
        vfs_icache_publish(node);
        return result;
    }
    inotify_notify(node, IN_ATTRIB);
    return EOK;
}

/* Change ownership, treating UINT32_MAX as "leave unchanged" value. */
int vfs_chown_process(vfs_node_t node, uint32_t owner, uint32_t group, process_t *proc)
{
    if (!node || !proc) return -EINVAL;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    int guard = vfs_flag_guard(node, 0);
    if (guard != EOK) return guard;

    bool change_owner = owner != UINT32_MAX;
    bool change_group = group != UINT32_MAX;

    if (proc->fsuid != 0) {
        if (proc->fsuid != node->owner) return -EPERM;
        if (change_owner && owner != node->owner) return -EPERM;
        if (change_group && !process_in_group(proc, group)) return -EPERM;
    }
    uint32_t old_owner       = node->owner;
    uint32_t old_group       = node->group;
    uint16_t old_mode        = node->mode;
    uint32_t old_permissions = node->permissions;
    int64_t  old_ctime       = node->createtime;
    if (change_owner) node->owner = owner;
    if (change_group) node->group = group;
    if ((change_owner || change_group) && !(node->type & file_dir)) {
        node->mode &= (uint16_t)~06000;
        node->permissions = node->mode;
    }
    vfs_touch_change(node);
    int result = vfs_persist_attr(node);
    if (result != EOK) {
        node->owner       = old_owner;
        node->group       = old_group;
        node->mode        = old_mode;
        node->permissions = old_permissions;
        node->createtime  = old_ctime;
        vfs_icache_publish(node);
        return result;
    }
    inotify_notify(node, IN_ATTRIB);
    return EOK;
}

/* Change file timestamps on behalf of a process. */
int vfs_set_times_process(vfs_node_t node, int64_t atime, int32_t atime_ns, int64_t mtime, int32_t mtime_ns, uint32_t flags, process_t *proc)
{
    uint32_t which = flags & (VFS_SET_TIME_ATIME | VFS_SET_TIME_MTIME);
    if (!node || !proc) return -EINVAL;
    if (atime_ns < 0 || atime_ns >= (int32_t)TIMER_NSEC_PER_SEC || mtime_ns < 0 || mtime_ns >= (int32_t)TIMER_NSEC_PER_SEC) return -EINVAL;
    if (!which) return EOK;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    int guard = vfs_flag_guard(node, 0);
    if (guard != EOK) return guard;
    if (proc->fsuid != 0 && proc->fsuid != node->owner) {
        if (flags & VFS_SET_TIME_EXPLICIT) return -EPERM;
        if (vfs_access_check_process(node, VFS_ACCESS_W, proc) != EOK) return -EACCES;
    }

    int64_t old_readtime     = node->readtime;
    int64_t old_writetime    = node->writetime;
    int64_t old_ctime        = node->createtime;
    int32_t old_readtime_ns  = node->readtime_ns;
    int32_t old_writetime_ns = node->writetime_ns;
    int32_t old_ctime_ns     = node->createtime_ns;
    if (which & VFS_SET_TIME_ATIME) {
        node->readtime    = atime;
        node->readtime_ns = atime_ns;
    }
    if (which & VFS_SET_TIME_MTIME) {
        node->writetime    = mtime;
        node->writetime_ns = mtime_ns;
    }

    vfs_touch_change(node);
    int result = vfs_persist_attr(node);
    if (result != EOK) {
        node->readtime      = old_readtime;
        node->writetime     = old_writetime;
        node->createtime    = old_ctime;
        node->readtime_ns   = old_readtime_ns;
        node->writetime_ns  = old_writetime_ns;
        node->createtime_ns = old_ctime_ns;
        vfs_icache_publish(node);
        return result;
    }

    inotify_notify(node, IN_ATTRIB);
    return EOK;
}

/* Classify a full xattr name into its namespace, or -1 when unsupported. */
static int vfs_xattr_classify(const char *name)
{
    if (!name) return -1;
    if (!strncmp(name, "user.", 5) && name[5]) return VFS_XATTR_USER;
    if (!strncmp(name, "trusted.", 8) && name[8]) return VFS_XATTR_TRUSTED;
    if (!strncmp(name, "security.", 9) && name[9]) return VFS_XATTR_SECURITY;
    return -1;
}

/* Whether an xattr name belongs to a namespace the VFS supports. */
bool vfs_xattr_name_supported(const char *name)
{
    return vfs_xattr_classify(name) >= 0;
}

/* Whether the caller has CAP_SYS_ADMIN-equivalent rights. */
static bool vfs_xattr_is_admin(void)
{
    process_t *proc = process_current();
    return proc && proc->fsuid == 0;
}

/* user.* applies to regular files and directories; other namespaces allow any node. */
static bool vfs_xattr_node_supported(vfs_node_t node, int ns)
{
    if (!node) return false;
    if (ns != VFS_XATTR_USER) return true;
    return (node->type & ~(uint16_t)(file_dir | file_none)) == 0;
}

/* Check access rights for one xattr operation. */
static int vfs_xattr_access(vfs_node_t node, int ns, bool write)
{
    if (ns == VFS_XATTR_USER) {
        if (!write) return EOK;
        return vfs_access_check(node, VFS_ACCESS_W) == EOK ? EOK : -EACCES;
    }
    if (ns == VFS_XATTR_TRUSTED) return vfs_xattr_is_admin() ? EOK : -EPERM;
    if (!write || vfs_xattr_is_admin()) return EOK;
    if ((node->type & ~(uint16_t)(file_dir | file_none)) == 0 && vfs_access_check(node, VFS_ACCESS_W) == EOK) return EOK;
    return -EPERM;
}

/* Read an extended attribute from a node. */
int64_t vfs_getxattr(vfs_node_t node, const char *name, void *value, size_t size)
{
    if (!node || !name) return -EINVAL;
    int ns = vfs_xattr_classify(name);
    if (ns < 0 || !vfs_xattr_node_supported(node, ns)) return -EOPNOTSUPP;
    if (callbackof(node, getxattr) == vfs_empty_callback.getxattr) return -EOPNOTSUPP;
    int status = vfs_xattr_access(node, ns, false);
    if (status != EOK) return status;
    return callbackof(node, getxattr)(node, name, value, size);
}

/* List extended attribute names visible to the caller. */
int64_t vfs_listxattr(vfs_node_t node, char *list, size_t size)
{
    if (!node) return -EINVAL;
    if (callbackof(node, listxattr) == vfs_empty_callback.listxattr) return -EOPNOTSUPP;

    int64_t raw_total = callbackof(node, listxattr)(node, NULL, 0);
    if (raw_total <= 0) return raw_total;
    if (raw_total > 65536) return -E2BIG;

    char *raw = malloc((size_t)raw_total);
    if (!raw) return -ENOMEM;

    int64_t got = callbackof(node, listxattr)(node, raw, (size_t)raw_total);
    if (got < 0) {
        free(raw);
        return got;
    }

    int64_t total = 0;
    for (int64_t off = 0; off < got;) {
        const char *entry = raw + off;
        size_t      len   = strlen(entry);
        if (!len || off + (int64_t)len >= got) break;
        int ns = vfs_xattr_classify(entry);
        if (ns >= 0 && vfs_xattr_node_supported(node, ns) && vfs_xattr_access(node, ns, false) == EOK) total += (int64_t)len + 1;
        off += (int64_t)len + 1;
    }
    if (size == 0) {
        free(raw);
        return total;
    }
    if (!list) {
        free(raw);
        return total ? -EFAULT : 0;
    }
    if ((int64_t)size < total) {
        free(raw);
        return -ERANGE;
    }

    char *out = list;
    for (int64_t off = 0; off < got;) {
        const char *entry = raw + off;
        size_t      len   = strlen(entry);
        if (!len || off + (int64_t)len >= got) break;
        int ns = vfs_xattr_classify(entry);
        if (ns >= 0 && vfs_xattr_node_supported(node, ns) && vfs_xattr_access(node, ns, false) == EOK) {
            memcpy(out, entry, len + 1);
            out += len + 1;
        }
        off += (int64_t)len + 1;
    }
    free(raw);
    return total;
}

/* Set an extended attribute on a node. */
int vfs_setxattr(vfs_node_t node, const char *name, const void *value, size_t size, int flags)
{
    if (!node || !name) return -EINVAL;
    int ns = vfs_xattr_classify(name);
    if (ns < 0 || !vfs_xattr_node_supported(node, ns)) return -EOPNOTSUPP;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    if (callbackof(node, setxattr) == vfs_empty_callback.setxattr) return -EOPNOTSUPP;
    int guard = vfs_flag_guard(node, 0);
    if (guard != EOK) return guard;
    int status = vfs_xattr_access(node, ns, true);
    if (status != EOK) return status;
    return callbackof(node, setxattr)(node, name, value, size, flags);
}

/* Remove an extended attribute from a node. */
int vfs_removexattr(vfs_node_t node, const char *name)
{
    if (!node || !name) return -EINVAL;
    int ns = vfs_xattr_classify(name);
    if (ns < 0 || !vfs_xattr_node_supported(node, ns)) return -EOPNOTSUPP;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    if (callbackof(node, removexattr) == vfs_empty_callback.removexattr) return -EOPNOTSUPP;
    int guard = vfs_flag_guard(node, 0);
    if (guard != EOK) return guard;
    int status = vfs_xattr_access(node, ns, true);
    if (status != EOK) return status;
    return callbackof(node, removexattr)(node, name);
}

/* Default callback for filesystem slots with no registered operations */
static int empty_func(void)
{
    return -ENOSYS;
}

/* Tokenize the path string, splitting it by '/' */
static char *pathtok(char **sp)
{
    char *e = *sp;
    while (*e == '/') e++;
    if (*e == '\0') {
        *sp = e;
        return 0;
    }

    char *s = e;
    while (*e != '\0' && *e != '/') e++;

    char *next = e;
    if (*e == '/') next++;
    if (*e != '\0') *e = '\0';

    *sp = next;
    return s;
}

/* Allocate a pagecache frame, reclaiming from the cache when the reserve dips. */
static void *vfs_page_alloc(uint64_t *physical)
{
    size_t reserve = frame_allocator.origin_frames / 32;
    if (reserve < 256) reserve = 256;
    size_t available = __atomic_load_n(&frame_allocator.usable_frames, __ATOMIC_ACQUIRE);
    if (available <= reserve) {
        size_t target = reserve - available + 1;
        if (target > 64) target = 64;
        (void)pagecache_reclaim(target);
    }
    uint64_t frame = alloc_frames(1);
    if (!frame && pagecache_reclaim(64)) frame = alloc_frames(1);
    if (!frame) return NULL;
    *physical = frame;
    return phys_to_virt(frame);
}

/* Release a pagecache frame. */
static void vfs_page_free(void *page, uint64_t physical)
{
    (void)page;
    free_frames(physical, 1);
}

/* Pagecache read callback forwarding to the filesystem. */
static int64_t vfs_page_read_backend(void *context, void *buffer, uint64_t offset, size_t size)
{
    vfs_node_t node = context;
    return (int64_t)callbackof(node, read)(node->handle, buffer, (size_t)offset, size);
}

/* Pagecache write callback forwarding to the filesystem. */
static int64_t vfs_page_write_backend(void *context, const void *buffer, uint64_t offset, size_t size)
{
    vfs_node_t node = context;
    return (int64_t)callbackof(node, write)(node->handle, buffer, (size_t)offset, size);
}

/* Pagecache resize callback forwarding to the filesystem. */
static int vfs_page_resize_backend(void *context, uint64_t size)
{
    vfs_node_t node = context;
    if (callbackof(node, resize) == vfs_empty_callback.resize) return -EOPNOTSUPP;
    return callbackof(node, resize)(node->handle, size);
}

/* Pagecache sync callback forwarding to the filesystem. */
static int vfs_page_sync_backend(void *context)
{
    vfs_node_t node = context;
    if (callbackof(node, sync) == vfs_empty_callback.sync) return EOK;
    return callbackof(node, sync)(node->handle, 0);
}

/* Whether the node can be served through the page cache. */
static bool vfs_pagecache_eligible(vfs_node_t node)
{
    if (!node || (node->type & ~file_delete) != file_none || (node->flags & VFS_NODE_NOCACHE) || !node->handle || callbackof(node, read) == vfs_empty_callback.read) return false;
    if (node->nlink > 1) return false;
    return vfs_icache_alias_count(node) <= 1;
}

/* Look up a node's cache mapping, creating it on demand. */
static pagecache_mapping_t *vfs_pagecache_mapping(vfs_node_t node, int create)
{
    pagecache_mapping_t *mapping = __atomic_load_n(&node->mapping, __ATOMIC_ACQUIRE);
    if (mapping || !create || !vfs_pagecache_eligible(node)) return mapping;
    pagecache_ops_t ops = {
        .read   = vfs_page_read_backend,
        .write  = callbackof(node, write) == vfs_empty_callback.write ? NULL : vfs_page_write_backend,
        .resize = callbackof(node, resize) == vfs_empty_callback.resize ? NULL : vfs_page_resize_backend,
        .sync   = vfs_page_sync_backend,
    };
    pagecache_mapping_t *new_mapping = pagecache_mapping_create(node, &ops, node->size, 0);
    if (!new_mapping) return NULL;
    mapping = NULL;
    if (!__atomic_compare_exchange_n(&node->mapping, &mapping, new_mapping, 0, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
        pagecache_mapping_destroy(new_mapping);
        return mapping;
    }
    return new_mapping;
}

/* Drop a node's cache mapping. */
static void vfs_pagecache_destroy(vfs_node_t node)
{
    pagecache_mapping_t *mapping = __atomic_exchange_n(&node->mapping, NULL, __ATOMIC_ACQ_REL);
    if (mapping) pagecache_mapping_destroy(mapping);
}

/* Split an absolute path into a parent path copy and a leaf name pointer. */
int vfs_split_parent(const char *path, char *parent, size_t size, const char **leaf)
{
    const char *slash;
    size_t      length;

    if (!path || !parent || !size || path[0] != '/') return -EINVAL;
    slash = strrchr(path, '/');
    if (!slash || !slash[1]) return -ENOENT;
    length = slash == path ? 1 : (size_t)(slash - path);
    if (length + 1 > size) return -ENAMETOOLONG;

    memcpy(parent, path, length);
    parent[length] = '\0';
    if (leaf) *leaf = slash + 1;
    return EOK;
}

/* Open the parent directory of an absolute path, or NULL when there is none. */
vfs_node_t vfs_open_parent_of(const char *path)
{
    char parent[CONFIG_VFS_PATH_MAX];

    if (vfs_split_parent(path, parent, sizeof(parent), NULL) != EOK) return NULL;
    return vfs_open(parent);
}

/* Resolve a path against a base directory into an absolute path buffer. */
int vfs_resolve_path(const char *base, const char *path, char *resolved, size_t size)
{
    size_t out = 1;

    if (!base || !path || !resolved || size < 2 || base[0] != '/') return -EINVAL;

    /*
     * Pathname-taking syscalls reject an empty pathname unless the individual
     * syscall explicitly implements AT_EMPTY_PATH.  Treating it as the base
     * directory would make open("") and mkdir("") operate on cwd.
     */
    if (!path[0]) return -ENOENT;
    resolved[0] = '/';
    resolved[1] = '\0';

    const char *parts[2] = {path[0] == '/' ? "" : base, path};
    for (size_t part = 0; part < 2; part++) {
        const char *cur = parts[part];
        while (*cur) {
            while (*cur == '/') cur++;
            const char *component = cur;
            while (*cur && *cur != '/') cur++;
            size_t len = (size_t)(cur - component);

            if (!len || (len == 1 && component[0] == '.')) continue;
            if (len == 2 && component[0] == '.' && component[1] == '.') {
                if (out > 1) {
                    while (out > 1 && resolved[out - 1] != '/') out--;
                    if (out > 1) out--;
                    resolved[out] = '\0';
                }
                continue;
            }
            if (out + len + (out > 1) >= size) return -ENAMETOOLONG;
            if (out > 1) resolved[out++] = '/';
            memcpy(resolved + out, component, len);
            out += len;
            resolved[out] = '\0';
        }
    }
    return EOK;
}

/* Reconstruct the absolute path of a node into the caller's buffer. */
int vfs_node_path(vfs_node_t node, char *path, size_t size)
{
    size_t     len = 0;
    vfs_node_t cur;

    if (!node || !path || size < 2) return -EINVAL;
    for (cur = node; cur && cur->parent; cur = cur->parent) len += strlen(cur->name) + 1;
    if (!len) len = 1;
    if (len + 1 > size) return -ENAMETOOLONG;

    path[len] = '\0';
    if (len == 1) {
        path[0] = '/';
        return EOK;
    }

    size_t pos = len;
    for (cur = node; cur && cur->parent; cur = cur->parent) {
        size_t name_len = strlen(cur->name);
        pos -= name_len;
        memcpy(path + pos, cur->name, name_len);
        path[--pos] = '/';
    }
    return EOK;
}

/* Build the absolute path of a node into a malloc'd buffer. */
static char *vfs_node_absolute_path(vfs_node_t node)
{
    size_t     len = 0;
    vfs_node_t cur;

    if (!node) return 0;
    for (cur = node; cur && cur->parent; cur = cur->parent) len += strlen(cur->name) + 1;

    if (!len) len = 1;
    char *path = malloc(len + 1);
    if (!path) return 0;

    path[len] = '\0';
    if (len == 1) {
        path[0] = '/';
        path[1] = '\0';
        return path;
    }

    size_t pos = len;
    for (cur = node; cur && cur->parent; cur = cur->parent) {
        size_t name_len = strlen(cur->name);
        pos -= name_len;
        memcpy(path + pos, cur->name, name_len);
        path[--pos] = '/';
    }

    return path;
}

/* Preserve directory-only lookup semantics when normalization strips "/" or "/.". */
int vfs_preserve_dir_suffix(const char *input, char *resolved, size_t capacity)
{
    size_t len   = strlen(input);
    bool   slash = len && input[len - 1] == '/';
    bool   dot   = len >= 2 && input[len - 2] == '/' && input[len - 1] == '.';
    if (!slash && !dot) return EOK;

    size_t used = strlen(resolved);
    if (used && resolved[used - 1] == '/') return EOK;
    if (used + 1 >= capacity) return -ENAMETOOLONG;
    resolved[used]     = '/';
    resolved[used + 1] = '\0';
    return EOK;
}

/* Resolve a symlink node to its absolute target path. */
static char *vfs_resolve_link_path(vfs_node_t node, int *error)
{
    char        dynamic_target[CONFIG_VFS_PATH_MAX];
    const char *linkname;

    if (error) *error = -ENOENT;
    if (!node) return 0;

    linkname = node->linkname;

    if (!linkname && node->fsid && callbackof(node, readlink) != vfs_empty_callback.readlink) {
        size_t length = callbackof(node, readlink)(node, dynamic_target, 0, sizeof(dynamic_target) - 1);
        if (!length || length >= sizeof(dynamic_target)) return 0;
        dynamic_target[length] = '\0';
        linkname               = dynamic_target;
    }
    if (!linkname || !*linkname) return NULL;

    process_t *proc = process_current();
    char       resolved[CONFIG_VFS_PATH_MAX];
    int        status;

    if (linkname[0] == '/' && proc && proc->root[0]) {
        status = process_resolve_path_at(proc, PROCESS_AT_FDCWD, linkname, resolved, sizeof(resolved));
    } else {
        char *base = vfs_node_absolute_path(node->parent ? node->parent : node);
        if (!base) {
            if (error) *error = -ENOMEM;
            return NULL;
        }
        status = vfs_resolve_path(base, linkname, resolved, sizeof(resolved));
        free(base);
        if (status == EOK && proc && proc->root[0]) {
            size_t root_len = strlen(proc->root);
            if (root_len != 1 && (strncmp(resolved, proc->root, root_len) != 0 || (resolved[root_len] && resolved[root_len] != '/'))) status = -EPERM;
        }
    }
    if (status == EOK) status = vfs_preserve_dir_suffix(linkname, resolved, sizeof(resolved));
    if (status != EOK) {
        if (error) *error = status;
        return NULL;
    }
    char *target = strdup(resolved);
    if (!target && error) *error = -ENOMEM;
    return target;
}

/* VFS operation: open internal. */
static vfs_node_t vfs_open_internal(const char *str, int symlink_depth, bool follow_final, int *error);

/* Open a file or directory, invoking the appropriate callback */
static void do_open(vfs_node_t file)
{
    bool     authoritative = true;
    uint16_t delete_marker = file->type & file_delete;

    if (file->handle) {
        authoritative = callbackof(file, stat)(file->handle, file) == EOK;
    } else if (file->parent) {
        callbackof(file, open)(file->parent->handle, file->name, file);
    } else {
        authoritative = false;
    }
    if (delete_marker) file->type |= delete_marker;
    if (file->handle && file->inode) {
        if (authoritative) {
            (void)vfs_icache_refresh(file);
        } else {
            (void)vfs_icache_bind(file);
        }
    }
}

/* Update a file or directory node, if necessary */
static void do_update(vfs_node_t file)
{
    if ((file->fsid && callbackof(file, refresh_dir) != vfs_empty_callback.refresh_dir) || file->type & file_none || !file->handle || file->type & file_dir || file->type & file_symlink
        || file->type & file_pipe)
        do_open(file);
    if (file->mapping) file->size = pagecache_size(file->mapping);
    vfs_icache_publish(file);
}

/* Add a child node to a parent directory */
static vfs_node_t vfs_child_append(vfs_node_t parent, const char *name, void *handle)
{
    vfs_node_t node = vfs_node_alloc(parent, name);
    if (!node) return 0;

    node->handle = handle;
    return node;
}

/* Find a child node by name within a parent directory */
static vfs_node_t vfs_child_find(vfs_node_t parent, const char *name)
{
    vfs_node_t             node   = NULL;
    enum vfs_dcache_result cached = vfs_dcache_lookup(parent, name, &node);
    if (cached == VFS_DCACHE_POSITIVE) return node;
    if (cached == VFS_DCACHE_NEGATIVE) return NULL;

    node = clist_first(parent->child, data,
                       !(((vfs_node_t)data)->flags & (VFS_NODE_FINALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_INITIALIZING)) && !(((vfs_node_t)data)->type & file_delete)
                           && vfs_name_compare(parent, ((vfs_node_t)data)->name, name) == 0);
    if (node) {
        vfs_dcache_add(node);
    } else {
        vfs_dcache_add_negative(parent, name);
    }
    return node;
}

/*
 * Creation must also see entries which are not published yet.  Otherwise two
 * concurrent creators can both pass lookup and hand duplicate names to the
 * backing filesystem.  Deleted entries are deliberately ignored: POSIX
 * permits a name to be reused while an unlinked inode is still open.
 */
static vfs_node_t vfs_child_find_reserved(vfs_node_t parent, const char *name)
{
    return clist_first(parent->child, data,
                       !(((vfs_node_t)data)->flags & VFS_NODE_UNLINKED) && !(((vfs_node_t)data)->type & file_delete) && vfs_name_compare(parent, ((vfs_node_t)data)->name, name) == 0);
}

/* Check whether the directory still has children that can be seen. */
static bool vfs_directory_has_visible_children(vfs_node_t node)
{
    for (clist_t child = node ? node->child : NULL; child; child = child->next) {
        vfs_node_t vnode = child->data;
        if (!vnode || (vnode->flags & VFS_NODE_VIRTUAL)) continue;
        if (vnode->type & file_delete) continue;
        if (vnode->flags & (VFS_NODE_UNLINKED | VFS_NODE_FINALIZING)) continue;
        return true;
    }
    return false;
}

/* Allocate a new vfs node with the given parent and name */
vfs_node_t vfs_node_alloc(vfs_node_t parent, const char *name)
{
    vfs_node_t node = (vfs_node_t)(malloc(sizeof(struct vfs_node)));
    if (!node) return 0;

    memset(node, 0, sizeof(struct vfs_node));
    node->parent = parent;
    node->name   = name ? strdup(name) : 0;
    if (name && !node->name) {
        free(node);
        return 0;
    }
    node->type = file_none;
    node->fsid = parent ? parent->fsid : 0;
    node->root = parent ? parent->root : node;
    node->dev  = parent ? parent->dev : 0;

    /*
     * Virtual filesystems need real inode identity too.  In particular,
     * dynamic linkers use (st_dev, st_ino) to decide whether a shared object
     * is already loaded.  Zero for every tmpfs node aliases unrelated files.
     */
    node->inode = __atomic_fetch_add(&vfs_next_ino, 1, __ATOMIC_RELAXED);
    if (!node->inode) node->inode = __atomic_fetch_add(&vfs_next_ino, 1, __ATOMIC_RELAXED);
    node->nlink             = 1;
    node->refcount          = 0;
    node->dcache_generation = 1;
    node->blksz             = PAGE_4K_SIZE;
    node->blocks            = VFS_BLOCKS_UNKNOWN;
    node->mode              = 0777;
    node->linkto            = 0;
    int64_t now             = 0;
    int32_t now_ns          = 0;
    vfs_current_timestamp(&now, &now_ns);
    node->createtime = node->readtime = node->writetime = now;
    node->createtime_ns = node->readtime_ns = node->writetime_ns = now_ns;
    node->birthtime                                              = 0;
    node->birthtime_ns                                           = 0;
    node->birthtime_valid                                        = false;
    vfs_poll_source_init(&node->poll_source);

    if (parent) {
        parent->child = clist_prepend(parent->child, node);

        /* The node is not necessarily initialized yet; only kill a stale miss. */
        vfs_dcache_invalidate(parent, node->name);
    }
    return node;
}

/* Get the root directory node */
vfs_node_t get_rootdir(void)
{
    return rootdir;
}

/* Set the root directory node of the Virtual File System (VFS) */
void set_rootdir(vfs_node_t node)
{
    rootdir         = node;
    rootdir->parent = 0;
}

/* Search for a file or directory by name in the specified directory */
vfs_node_t vfs_do_search(vfs_node_t dir, const char *name)
{
    vfs_node_t node = NULL;
    if (vfs_dcache_lookup(dir, name, &node) == VFS_DCACHE_POSITIVE) return node;
    node = clist_first(dir->child, data,
                       !(((vfs_node_t)data)->flags & (VFS_NODE_FINALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_INITIALIZING)) && !(((vfs_node_t)data)->type & file_delete)
                           && vfs_name_compare(dir, ((vfs_node_t)data)->name, name) == 0);
    if (node) vfs_dcache_add(node);
    return node;
}

/* Update a file or directory, ensuring it is open and ready */
void vfs_update(vfs_node_t node)
{
    if (!node) return;
    mutex_lock(&vfs_namespace_lock);
    do_update(node);
    mutex_unlock(&vfs_namespace_lock);
}

/* Shared directory contents may have changed through another mount. */
static int vfs_refresh_dir(vfs_node_t node)
{
    if (!node || !node->fsid || !(node->type & file_dir) || callbackof(node, refresh_dir) == vfs_empty_callback.refresh_dir) return EOK;
    return callbackof(node, refresh_dir)(node);
}

/* Open a file or directory by path */
static vfs_node_t vfs_open_internal(const char *str, int symlink_depth, bool follow_final, int *error)
{
    vfs_node_t owned_reference = NULL;
    bool       trailing_slash;

    /*
     * For PID1, /proc/1/root must be same as /.  The procfs symlink for pid 1's
     * root is correctly created as a symlink to "/", but the VFS lookup for the
     * intermediate "1" directory may be considered a different mount if the
     * dcache for "1" under /proc is stale. Handle the full path directly.
     */
    process_t *p = process_current();
    if (p && p->task && p->task->pid == 1) {
        if (str && (streq(str, "/proc/1/root") || streq(str, "/proc/self/root") || streq(str, "/proc/1/root/") || streq(str, "/proc/self/root/"))) str = "/";
    }

    if (error) *error = -ENOENT;
    if (!str || str[0] != '/') {
        if (error) *error = -EINVAL;
        return 0;
    }
    if (symlink_depth > 40) {
        if (error) *error = -ELOOP;
        return 0;
    }
    trailing_slash = str[1] != '\0' && str[strlen(str) - 1] == '/';
    if (str[1] == '\0') {
        rootdir->refcount++;
        if (error) *error = EOK;
        return rootdir;
    }

    char *path = strdup(str + 1);
    if (!path) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("vfs: Path allocation failed while resolving %s\n", str);
        if (error) *error = -ENOMEM;
        return 0;
    }

    char      *save_ptr = path;
    vfs_node_t current  = rootdir;

    for (char *buf = pathtok(&save_ptr); buf; buf = pathtok(&save_ptr)) {
        if (!(current->type & file_dir)) {
            if (error) *error = -ENOTDIR;
            goto err;
        }
        if (vfs_access_check(current, VFS_ACCESS_X) != EOK) {
            if (error) *error = -EACCES;
            goto err;
        }
        if (streq(buf, ".")) continue;
        if (streq(buf, "..")) {
            vfs_node_t next = current->parent ? current->parent : current;
            if (owned_reference && owned_reference != next && owned_reference->refcount) owned_reference->refcount--;
            owned_reference = owned_reference == next ? owned_reference : NULL;
            current         = next;
            continue;
        }

        vfs_node_t next = vfs_child_find(current, buf);
        if (!next) {
            if (error) *error = -ENOENT;
            goto err;
        }
        if (owned_reference && owned_reference->refcount) owned_reference->refcount--;
        owned_reference = NULL;
        current         = next;

        do_update(current);
        int refresh = vfs_refresh_dir(current);
        if (refresh != EOK) {
            if (error) *error = refresh;
            goto err;
        }
        if ((current->type & file_symlink) && (follow_final || trailing_slash || *save_ptr != '\0')) {
            char      *target_path = vfs_resolve_link_path(current, error);
            vfs_node_t target;

            if (!target_path) goto err;
            target = vfs_open_internal(target_path, symlink_depth + 1, true, error);
            free(target_path);
            if (!target) goto err;

            current         = target;
            owned_reference = target;
            continue;
        }
    }
    if (trailing_slash && !(current->type & file_dir)) {
        if (error) *error = -ENOTDIR;
        goto err;
    }
    if (!owned_reference) current->refcount++;
    free(path);
    if (error) *error = EOK;
    return current;
err:
    if (owned_reference && owned_reference->refcount) owned_reference->refcount--;
    free(path);
    return 0;
}

/* Resolve a sibling and pin it before the namespace lock is dropped. */
vfs_node_t vfs_open_sibling(vfs_node_t node, const char *name)
{
    mutex_lock(&vfs_namespace_lock);
    vfs_node_t sibling = node && node->parent && vfs_refresh_dir(node->parent) == EOK ? vfs_child_find(node->parent, name) : NULL;
    if (sibling) sibling->refcount++;
    mutex_unlock(&vfs_namespace_lock);
    return sibling;
}

/* Open a file or directory by path. */
vfs_node_t vfs_open(const char *str)
{
    mutex_lock(&vfs_namespace_lock);
    vfs_node_t node = vfs_open_internal(str, 0, true, NULL);
    mutex_unlock(&vfs_namespace_lock);
    return node;
}

/* Open a file or directory by path, reporting lookup errors. */
vfs_node_t vfs_open_checked(const char *str, int *error)
{
    mutex_lock(&vfs_namespace_lock);
    vfs_node_t node = vfs_open_internal(str, 0, true, error);
    mutex_unlock(&vfs_namespace_lock);
    return node;
}

/* Open a path without following the final symlink component. */
vfs_node_t vfs_open_nofollow(const char *str)
{
    mutex_lock(&vfs_namespace_lock);
    vfs_node_t node = vfs_open_internal(str, 0, false, NULL);
    mutex_unlock(&vfs_namespace_lock);
    return node;
}

/* Open a path without following the final symlink, reporting errors. */
vfs_node_t vfs_open_nofollow_checked(const char *str, int *error)
{
    mutex_lock(&vfs_namespace_lock);
    vfs_node_t node = vfs_open_internal(str, 0, false, error);
    mutex_unlock(&vfs_namespace_lock);
    return node;
}

/* Retain a node reference, refusing nodes already finalizing. */
vfs_node_t vfs_node_retain(vfs_node_t node)
{
    if (!node) return NULL;
    mutex_lock(&vfs_namespace_lock);
    if (node->flags & VFS_NODE_FINALIZING) node = NULL;
    if (node) node->refcount++;
    mutex_unlock(&vfs_namespace_lock);
    return node;
}

/*
 * Resolve the existing parent of a creation pathname.  Creation is
 * non-recursive: mkdir/open/link/symlink never manufacture missing parent
 * directories as a side effect.
 */
static int vfs_prepare_create(const char *name, bool allow_trailing_slash, char **storage, char **leaf, vfs_node_t *parent)
{
    if (!name || !storage || !leaf || !parent) return -EINVAL;
    if (!name[0]) return -ENOENT;
    if (name[0] != '/') return -EINVAL;

    size_t length = strlen(name);
    if (length >= CONFIG_VFS_PATH_MAX) return -ENAMETOOLONG;
    if (!allow_trailing_slash && length > 1 && name[length - 1] == '/') return -ENOENT;

    char *path = strdup(name);
    if (!path) return -ENOMEM;
    if (allow_trailing_slash)
        while (length > 1 && path[length - 1] == '/') path[--length] = '\0';
    if (length == 1) {
        free(path);
        return -EEXIST;
    }

    char *last_slash = strrchr(path, '/');
    if (!last_slash || !last_slash[1]) {
        free(path);
        return -ENOENT;
    }
    *leaf = last_slash + 1;
    if (streq(*leaf, ".") || streq(*leaf, "..")) {
        free(path);
        return -EEXIST;
    }
    if (strlen(*leaf) > VFS_NAME_MAX) {
        free(path);
        return -ENAMETOOLONG;
    }

    const char *parent_path;
    if (last_slash == path) {
        parent_path = "/";
    } else {
        *last_slash = '\0';
        parent_path = path;
    }

    vfs_node_t dir = vfs_open(parent_path);
    if (!dir) {
        free(path);
        return -ENOENT;
    }
    if (!(dir->type & file_dir)) {
        vfs_close(dir);
        free(path);
        return -ENOTDIR;
    }
    if (vfs_mount_is_readonly(dir)) {
        vfs_close(dir);
        free(path);
        return -EROFS;
    }
    if (vfs_access_check(dir, VFS_ACCESS_W | VFS_ACCESS_X) != EOK) {
        vfs_close(dir);
        free(path);
        return -EACCES;
    }
    if (vfs_flag_guard(dir, 1) != EOK) {
        vfs_close(dir);
        free(path);
        return -EPERM;
    }

    *storage = path;
    *parent  = dir;
    return EOK;
}

/* Remove an unpublished node after a failed creation. */
static void vfs_abort_created_node(vfs_node_t parent, vfs_node_t node)
{
    if (!parent || !node) return;
    mutex_lock(&vfs_namespace_lock);
    vfs_dcache_remove(node);
    parent->child = clist_delete(parent->child, node);
    node->flags |= VFS_NODE_UNLINKED;
    vfs_dcache_add_negative(parent, node->name);
    mutex_unlock(&vfs_namespace_lock);
    vfs_free(node);
}

/* Reserve a child name to serialize concurrent creators. */
vfs_node_t vfs_reserve_child(vfs_node_t parent, const char *name, int *status)
{
    if (status) *status = -ENOMEM;
    mutex_lock(&vfs_namespace_lock);
    if (parent->flags & VFS_NODE_RENAME_BUSY) {
        mutex_unlock(&vfs_namespace_lock);
        if (status) *status = -EBUSY;
        return NULL;
    }
    if (vfs_child_find_reserved(parent, name)) {
        mutex_unlock(&vfs_namespace_lock);
        if (status) *status = -EEXIST;
        return NULL;
    }
    vfs_node_t node = vfs_child_append(parent, name, NULL);
    if (node) node->flags |= VFS_NODE_INITIALIZING;
    mutex_unlock(&vfs_namespace_lock);
    if (node && status) *status = EOK;
    return node;
}

/* Make a reserved child visible to concurrent lookups. */
void vfs_publish_child(vfs_node_t node)
{
    mutex_lock(&vfs_namespace_lock);
    node->flags &= ~VFS_NODE_INITIALIZING;
    vfs_dcache_invalidate(node->parent, node->name);
    vfs_dcache_add(node);
    mutex_unlock(&vfs_namespace_lock);
}

/* Create exactly one new directory, matching mkdir(2) rather than mkdir -p. */
int vfs_mkdir_mode(const char *name, uint16_t mode)
{
    char      *path;
    char      *filename;
    vfs_node_t parent;
    int        status = vfs_prepare_create(name, true, &path, &filename, &parent);
    if (status != EOK) return status;

    vfs_node_t node = vfs_reserve_child(parent, filename, &status);
    if (!node) goto out;
    node->type        = file_dir;
    node->mode        = mode & 07777;
    node->permissions = node->mode;
    process_t *proc   = process_current();
    if (proc) {
        node->owner = proc->fsuid;
        node->group = proc->fsgid;
    }
    status = callbackof(parent, mkdir)(parent->handle, filename, node);
    if (status != EOK) {
        vfs_abort_created_node(parent, node);
    } else {
        do_update(node);
        vfs_touch_modify(parent);
        vfs_publish_child(node);
        inotify_notify_create(parent, node);
    }
out:
    vfs_close(parent);
    free(path);
    return status;
}

/* VFS operation: mkdir. */
int vfs_mkdir(const char *name)
{
    return vfs_mkdir_mode(name, 0777);
}

/* Create a new regular file without replacing an existing namespace entry. */
int vfs_mkfile_mode(const char *name, uint16_t mode)
{
    char      *path;
    char      *filename;
    vfs_node_t parent;
    int        status = vfs_prepare_create(name, false, &path, &filename, &parent);
    if (status != EOK) return status;

    vfs_node_t node = vfs_reserve_child(parent, filename, &status);
    if (!node) goto out;
    node->type        = file_none;
    node->mode        = mode & 07777;
    node->permissions = node->mode;
    process_t *proc   = process_current();
    if (proc) {
        node->owner = proc->fsuid;
        node->group = proc->fsgid;
    }
    status = callbackof(parent, mkfile)(parent->handle, filename, node);
    if (status != EOK) {
        vfs_abort_created_node(parent, node);
    } else {
        (void)vfs_icache_refresh(node);
        vfs_touch_modify(parent);
        vfs_publish_child(node);
        inotify_notify_create(parent, node);
    }
out:
    vfs_close(parent);
    free(path);
    return status;
}

/* VFS operation: mkfile. */
int vfs_mkfile(const char *name)
{
    return vfs_mkfile_mode(name, 0666);
}

/* Create a special node through the filesystem's mknod callback. */
int vfs_mknod(const char *name, uint16_t mode, dev_t dev)
{
    char      *path;
    char      *filename;
    vfs_node_t parent;
    uint16_t   node_type;
    int        status = vfs_prepare_create(name, false, &path, &filename, &parent);

    if (status != EOK) return status;
    if (callbackof(parent, mknod) == vfs_empty_callback.mknod) {
        vfs_close(parent);
        free(path);
        return -EOPNOTSUPP;
    }
    switch (mode & 0170000) {
        case 0010000 :
            node_type = file_pipe;
            break;
        case 0020000 :
            node_type = file_stream;
            break;
        case 0060000 :
            node_type = file_block;
            break;
        case 0140000 :
            node_type = file_socket;
            break;
        default :
            vfs_close(parent);
            free(path);
            return -EINVAL;
    }

    vfs_node_t node = vfs_reserve_child(parent, filename, &status);
    if (!node) goto out;

    node->type        = node_type;
    node->mode        = mode & 07777;
    node->permissions = node->mode;
    node->rdev        = (node_type == file_stream || node_type == file_block) ? dev : 0;
    process_t *proc   = process_current();
    if (proc) {
        node->owner = proc->fsuid;
        node->group = proc->fsgid;
    }

    status = callbackof(parent, mknod)(parent->handle, filename, node);
    if (status != EOK) {
        vfs_abort_created_node(parent, node);
    } else {
        (void)vfs_icache_refresh(node);
        vfs_touch_modify(parent);
        vfs_publish_child(node);
        inotify_notify_create(parent, node);
    }
out:
    vfs_close(parent);
    free(path);
    return status;
}

/* Read a directory entry by index from the specified directory node */
int vfs_readdir(vfs_node_t dir, size_t index, vfs_dirent_t *entry)
{
    if (!dir || !entry) return -EINVAL;
    mutex_lock(&vfs_namespace_lock);

    /*
     * A pathname open already refreshes the directory.  Refresh once again
     * at the start of an enumeration to pick up dynamic procfs/sysfs entries,
     * but never once per returned entry: sysfs_stat() walks and de-duplicates
     * all children, so doing that from every getdents64 loop iteration turns
     * udev's parallel tree walk into an O(entries^2) global-spinlock storm.
     */
    if (index == 0) {
        do_update(dir);
        int status = vfs_refresh_dir(dir);
        if (status != EOK) {
            mutex_unlock(&vfs_namespace_lock);
            return status;
        }
    }
    if (!(dir->type & file_dir)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOTDIR;
    }

    vfs_node_t child   = NULL;
    size_t     visible = 0;
    for (clist_t list = dir->child; list; list = list->next) {
        vfs_node_t candidate = list->data;
        if (!candidate || (candidate->flags & (VFS_NODE_FINALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_INITIALIZING)) || (candidate->type & file_delete)) continue;
        if (visible++ == index) {
            child = candidate;
            break;
        }
    }
    if (!child) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOENT;
    }

    size_t name_length = strlen(child->name);
    if (name_length > VFS_NAME_MAX) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENAMETOOLONG;
    }
    memcpy(entry->name, child->name, name_length + 1);
    entry->type  = child->type;
    entry->size  = child->size;
    entry->inode = child->inode;
    mutex_unlock(&vfs_namespace_lock);
    if (index == 0) vfs_touch_access(dir);
    inotify_notify(dir, IN_ACCESS);
    return EOK;
}

/* Emit a directory range with one refresh, one lock acquisition and one walk. */
int vfs_readdir_batch(vfs_node_t dir, size_t start_index, vfs_readdir_emit_t emit, void *context, size_t *next_index)
{
    if (!dir || !emit || !next_index) return -EINVAL;

    *next_index = start_index;
    mutex_lock(&vfs_namespace_lock);

    if (start_index == 0) {
        do_update(dir);
        int status = vfs_refresh_dir(dir);
        if (status != EOK) {
            mutex_unlock(&vfs_namespace_lock);
            return status;
        }
    }
    if (!(dir->type & file_dir)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOTDIR;
    }

    size_t visible = 0;
    size_t emitted = 0;
    int    status  = EOK;
    for (clist_t list = dir->child; list; list = list->next) {
        vfs_node_t child = list->data;
        if (!child || (child->flags & (VFS_NODE_FINALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_INITIALIZING)) || (child->type & file_delete)) continue;

        size_t current_index = visible++;
        if (current_index < start_index) continue;

        size_t name_length = strlen(child->name);
        if (name_length > VFS_NAME_MAX) {
            status = -ENAMETOOLONG;
            break;
        }

        vfs_dirent_t entry;
        memcpy(entry.name, child->name, name_length + 1);
        entry.type  = child->type;
        entry.size  = child->size;
        entry.inode = child->inode;
        if (!emit(&entry, current_index + 1, context)) break;

        *next_index = current_index + 1;
        emitted++;
    }
    mutex_unlock(&vfs_namespace_lock);

    if (emitted && start_index == 0) vfs_touch_access(dir);
    if (emitted) inotify_notify(dir, IN_ACCESS);
    return status;
}

/* Open a directory stream for sequential iteration */
vfs_dir_t vfs_opendir(const char *path)
{
    vfs_dir_t  dir;
    vfs_node_t node;

    if (!path) return 0;

    node = vfs_open(path);
    if (!node) return 0;
    if (!(node->type & file_dir)) {
        vfs_close(node);
        return 0;
    }

    dir = calloc(1, sizeof(*dir));
    if (!dir) {
        vfs_close(node);
        return 0;
    }

    dir->node  = node;
    dir->index = 0;
    return dir;
}

/* Read the next entry from an open directory stream */
vfs_dirent_t *vfs_readdir_next(vfs_dir_t dir)
{
    if (!dir || !dir->node) return 0;
    if (vfs_readdir(dir->node, dir->index, &dir->entry) != EOK) return 0;

    dir->index++;
    return &dir->entry;
}

/* Close an open directory stream */
int vfs_closedir(vfs_dir_t dir)
{
    int status;

    if (!dir) return -EINVAL;

    status = dir->node ? vfs_close(dir->node) : EOK;
    free(dir);
    return status;
}

/* Create a hard link, optionally following the final symlink component. */
static int vfs_link_internal(const char *name, const char *target_name, bool follow)
{
    if (!target_name || !target_name[0]) return -ENOENT;
    vfs_node_t target = follow ? vfs_open(target_name) : vfs_open_nofollow(target_name);
    if (!target) return -ENOENT;
    if ((target->type & file_dir) || vfs_flag_guard(target, 0) != EOK) {
        vfs_close(target);
        return -EPERM;
    }

    char      *path;
    char      *filename;
    vfs_node_t parent;
    int        status = vfs_prepare_create(name, false, &path, &filename, &parent);
    if (status != EOK) {
        vfs_close(target);
        return status;
    }
    if (parent->fsid != target->fsid || parent->root != target->root) {
        status = -EXDEV;
        goto out_link;
    }

    /* A new alias would bypass the exec guard. */
    status = vfs_writer_begin(target);
    if (status) goto out_link;

    /* Flush dirty pages before dropping the target cache for the new alias. */
    if (target->mapping) {
        status = pagecache_writeback(target->mapping, 0, UINT64_MAX, PAGECACHE_WB_SYNC);
        if (status) goto out_writer;
    }
    vfs_node_t node = vfs_reserve_child(parent, filename, &status);
    if (!node) goto out_writer;
    const char *callback_target = target_name;
    char        resolved_target[CONFIG_VFS_PATH_MAX];
    if (follow) {
        status = vfs_node_path(target, resolved_target, sizeof(resolved_target));
        if (status != EOK) {
            vfs_abort_created_node(parent, node);
            goto out_writer;
        }
        callback_target = resolved_target;
    }
    vfs_pagecache_destroy(target);
    node->type = file_none;
    status     = callbackof(parent, link)(parent->handle, callback_target, node);
    if (status != EOK) {
        vfs_abort_created_node(parent, node);
    } else {
        (void)vfs_icache_refresh(node);
        vfs_touch_change(target);
        vfs_touch_modify(parent);
        vfs_publish_child(node);
        inotify_notify_create(parent, node);
    }
out_writer:
    vfs_writer_put(target);
out_link:
    vfs_close(parent);
    vfs_close(target);
    free(path);
    return status;
}

/* link(2) does not dereference the final component of the old path. */
int vfs_link(const char *name, const char *target_name)
{
    return vfs_link_internal(name, target_name, false);
}

/* linkat(2) with AT_SYMLINK_FOLLOW dereferences the old path. */
int vfs_link_follow(const char *name, const char *target_name)
{
    return vfs_link_internal(name, target_name, true);
}

/* Create a symlink at the specified path */
int vfs_symlink(const char *name, const char *target_name)
{
    if (!target_name || !target_name[0]) return -ENOENT;
    char      *path;
    char      *filename;
    vfs_node_t parent;
    int        status = vfs_prepare_create(name, false, &path, &filename, &parent);
    if (status != EOK) return status;
    vfs_node_t node = vfs_reserve_child(parent, filename, &status);
    if (!node) goto out;
    node->type        = file_symlink;
    node->mode        = 0777;
    node->permissions = 0777;
    process_t *proc   = process_current();
    if (proc) {
        node->owner = proc->fsuid;
        node->group = proc->fsgid;
    }
    node->linkname = strdup(target_name);
    if (!node->linkname) {
        vfs_abort_created_node(parent, node);
        status = -ENOMEM;
        goto out;
    }

    status = callbackof(parent, symlink)(parent->handle, target_name, node);
    if (status != EOK) {
        vfs_abort_created_node(parent, node);
    } else {
        (void)vfs_icache_refresh(node);
        vfs_touch_modify(parent);
        vfs_publish_child(node);
        inotify_notify_create(parent, node);
    }
out:
    vfs_close(parent);
    free(path);
    return status;
}

/* Register a vfs callback */
int vfs_regist(vfs_callback_t callback)
{
    return vfs_regist_fs(0, callback);
}

/* Register a vfs callback with a filesystem name */
int vfs_regist_fs(const char *name, vfs_callback_t callback)
{
    return vfs_regist_fs_flags(name, callback, 0);
}

/* statfs f_type keyed by registered filesystem name. */
static const struct {
        const char *name;
        uint32_t    magic;
} fs_magic_table[] = {
    {"tmpfs",    TMPFS_MAGIC        },
    {"devtmpfs", TMPFS_MAGIC        },
    {"memfd",    TMPFS_MAGIC        },
    {"devpts",   DEVPTS_SUPER_MAGIC },
    {"sysfs",    SYSFS_MAGIC        },
    {"proc",     PROC_SUPER_MAGIC   },
    {"cgroup2",  CGROUP2_SUPER_MAGIC},
    {"isofs",    ISOFS_SUPER_MAGIC  },
    {"extfs",    EXT4_SUPER_MAGIC   },
    {"fatfs",    MSDOS_SUPER_MAGIC  },
    {"ntfs",     NTFS_SB_MAGIC      },
    {"sockfs",   SOCKFS_MAGIC       },
    {"pipefs",   PIPEFS_MAGIC       },
    {"pidfd",    PID_FS_MAGIC       },
    {"epoll",    ANON_INODE_FS_MAGIC},
    {"inotify",  ANON_INODE_FS_MAGIC},
    {"eventfd",  ANON_INODE_FS_MAGIC},
    {"signalfd", ANON_INODE_FS_MAGIC},
    {"timerfd",  ANON_INODE_FS_MAGIC},
    {"seccomp",  ANON_INODE_FS_MAGIC},
    {"posix_mq", MQUEUE_MAGIC       },
};

/* Return the statfs magic a filesystem type registers under, 0 when unknown. */
static uint32_t fs_magic_for_name(const char *name)
{
    if (!name) return 0;
    for (size_t i = 0; i < sizeof(fs_magic_table) / sizeof(fs_magic_table[0]); i++)
        if (streq(fs_magic_table[i].name, name)) return fs_magic_table[i].magic;
    return 0;
}

/* Register a filesystem callback, filling NULL fields with empty_func. */
int vfs_regist_fs_flags(const char *name, vfs_callback_t callback, uint32_t flags)
{
    if (!callback) return -EINVAL;
    if (name) {
        for (int i = 1; i < fs_nextid; i++)
            if (fs_names[i] && streq(fs_names[i], name)) return -EEXIST;
    }

    int id = fs_nextid++;
    if (id >= 256) {
        fs_nextid--;
        return -ENOSPC;
    }

    /* Allocate and fill a copy of the callback, substituting empty_func for NULL fields */
    struct vfs_callback *cb_copy = malloc(sizeof(struct vfs_callback));
    if (!cb_copy) {
        fs_nextid--;
        return -ENOMEM;
    }

    size_t num_fields = sizeof(struct vfs_callback) / sizeof(void *);
    for (size_t i = 0; i < num_fields; i++) {
        void *func            = ((void **)callback)[i];
        ((void **)cb_copy)[i] = func ? func : ((void **)&vfs_empty_callback)[i];
    }

    fs_callbacks[id] = cb_copy;
    fs_names[id]     = name;
    fs_flags[id]     = flags;
    fs_magics[id]    = fs_magic_for_name(name);
    return id;
}

/* Check whether a filesystem should appear in /proc/filesystems and sysfs(2). */
static bool filesystem_visible(int id)
{
    return fs_names[id] && fs_names[id][0] && (fs_callbacks[id]->mount != vfs_empty_callback.mount || fs_callbacks[id]->mount_options != vfs_empty_callback.mount_options);
}

/* sysfs(2) uses dense zero-based indices in /proc/filesystems order. */
int vfs_filesystem_lookup(const char *name, unsigned index, const char **result)
{
    unsigned count = 0;
    for (int i = 1; i < fs_nextid; i++) {
        if (!filesystem_visible(i)) continue;
        if (name && streq(fs_names[i], name)) return (int)count;
        if (result && count == index) {
            *result = fs_names[i];
            return 0;
        }
        count++;
    }
    return name || result ? -EINVAL : (int)count;
}

/* Format the registered filesystem table for /proc/filesystems. */
size_t vfs_format_filesystems(char *buffer, size_t capacity)
{
    if (!buffer || !capacity) return 0;

    size_t used = 0;
    buffer[0]   = '\0';
    for (int i = 1; i < fs_nextid; i++) {
        if (!filesystem_visible(i)) continue;
        const char *prefix = (fs_flags[i] & VFS_FS_NODEV) ? "nodev\t" : "\t";
        int         length = snprintf(used < capacity ? buffer + used : buffer + capacity - 1, used < capacity ? capacity - used : 0, "%s%s\n", prefix, fs_names[i]);
        if (length > 0) used += (size_t)length;
    }
    if (used >= capacity) {
        buffer[capacity - 1] = '\0';
        return capacity - 1;
    }
    return used;
}

/* Return the name registered for a filesystem id. */
const char *vfs_filesystem_name(uint16_t fsid)
{
    if (!fsid || fsid >= (uint16_t)fs_nextid) return NULL;
    return fs_names[fsid];
}

/* Return the statfs f_type of a registered filesystem, 0 when it has none. */
uint32_t vfs_filesystem_magic(uint16_t fsid)
{
    if (!fsid || fsid >= (uint16_t)fs_nextid) return 0;
    return fs_magics[fsid];
}

/* Forget an alias removed through another mount without deleting its inode twice. */
bool vfs_drop_cached_child(vfs_node_t node)
{
    if (!node || !node->parent || node->is_mount || (node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY))) return false;
    for (clist_t it = node->child, next; it; it = next) {
        next             = it->next;
        vfs_node_t child = it->data;
        if (!child || child == node || child->parent != node || !vfs_drop_cached_child(child)) return false;
    }

    vfs_dcache_remove(node);
    node->parent->child = clist_delete(node->parent->child, node);
    node->flags |= VFS_NODE_UNLINKED | VFS_NODE_DELETE_COMMITTED;
    node->type |= file_delete;

    if (node->refcount) {
        if (!(node->flags & VFS_NODE_PARENT_RETAINED)) {
            node->parent->refcount++;
            node->flags |= VFS_NODE_PARENT_RETAINED;
        }
    } else {
        node->parent = NULL;
        vfs_free(node);
    }
    return true;
}

/* Discard unpublished mount entries without unlinking files or notifying watchers. */
void vfs_discard_mount_children(vfs_node_t node)
{
    /* A mount starts on an empty directory. Detach the entire partial tree at once. */
    mutex_lock(&vfs_namespace_lock);
    clist_t children = node->child;
    node->child      = NULL;
    vfs_dcache_invalidate_parent(node);
    mutex_unlock(&vfs_namespace_lock);

    while (children) {
        vfs_node_t child = children->data;
        children         = clist_delete_node(children, children);
        vfs_free(child);
    }
}

/* Restore the directory without replacing live namespace links or references. */
static void vfs_restore_covered(vfs_node_t node, vfs_covered_t *covered)
{
    node->handle          = covered->handle;
    node->inode           = covered->inode;
    node->size            = covered->size;
    node->realsize        = covered->realsize;
    node->blksz           = covered->blksz;
    node->blocks          = covered->blocks;
    node->flags           = covered->flags;
    node->createtime      = covered->createtime;
    node->readtime        = covered->readtime;
    node->writetime       = covered->writetime;
    node->birthtime       = covered->birthtime;
    node->birthtime_valid = covered->birthtime_valid;
    node->createtime_ns   = covered->createtime_ns;
    node->readtime_ns     = covered->readtime_ns;
    node->writetime_ns    = covered->writetime_ns;
    node->birthtime_ns    = covered->birthtime_ns;
    node->nlink           = covered->nlink;
    node->owner           = covered->owner;
    node->group           = covered->group;
    node->permissions     = covered->permissions;
    node->mode            = covered->mode;
    node->type            = covered->type;
    node->dev             = covered->dev;
    node->rdev            = covered->rdev;
    node->visited         = covered->visited;
    node->child           = covered->children;
    free(covered);
}

/* Look up a named filesystem that supports mounting. */
static int vfs_mount_type(const char *fstype)
{
    if (!fstype || !*fstype) return -EINVAL;
    for (int i = 1; i < fs_nextid; i++) {
        if (!fs_names[i] || !streq(fs_names[i], fstype)) continue;
        if (fs_callbacks[i]->mount == vfs_empty_callback.mount && fs_callbacks[i]->mount_options == vfs_empty_callback.mount_options) break;
        return i;
    }
    return -ENODEV;
}

/* Filesystems without an option parser do not require a user string. */
bool vfs_mount_uses_options(const char *fstype)
{
    int id = vfs_mount_type(fstype);
    return id > 0 && fs_callbacks[id]->mount_options != vfs_empty_callback.mount_options;
}

/* Reconfigure the current mount without changing its source or identity. */
static int vfs_remount(vfs_node_t node, uint64_t flags, const char *options)
{
    mutex_lock(&vfs_namespace_lock);
    if (!node->is_mount) {
        mutex_unlock(&vfs_namespace_lock);
        return -EINVAL;
    }
    if (node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_REMOUNTING)) {
        mutex_unlock(&vfs_namespace_lock);
        return -EBUSY;
    }
    if ((fs_flags[node->fsid] & VFS_FS_READONLY) && !(flags & MOUNT_FLAG_RDONLY)) {
        mutex_unlock(&vfs_namespace_lock);
        return -EROFS;
    }

    /* Keep an existing mount visible to pathname lookups while parsing options. */
    node->flags |= VFS_NODE_REMOUNTING;
    mutex_unlock(&vfs_namespace_lock);
    int status = EOK;

    /* A flags-only remount must not reset filesystem-specific options. */
    if (options && callbackof(node, mount_options) != vfs_empty_callback.mount_options) status = callbackof(node, mount_options)(node, NULL, options, true);
    mutex_lock(&vfs_namespace_lock);
    if (status == EOK) node->flags = (node->flags & ~MOUNT_FLAG_MASK) | (flags & MOUNT_FLAG_MASK);

    node->flags &= ~VFS_NODE_REMOUNTING;
    mutex_unlock(&vfs_namespace_lock);
    return status;
}

static bool vfs_mount_tree_busy_locked(vfs_node_t node, vfs_node_t mount_root);

/* Mount a named filesystem with the same arguments used by the syscall. */
int vfs_mount(const char *src, vfs_node_t node, const char *fstype, uint64_t flags, const char *options)
{
    uint16_t old_fsid;
    int      status;

    if (!node) return -EINVAL;
    if (flags & (MS_BIND | MS_MOVE | MS_PROPAGATION_MASK)) return -EOPNOTSUPP;
    if (!(node->type & file_dir)) return -ENOTDIR;
    if (flags & MS_REMOUNT) return vfs_remount(node, flags, options);

    int fsid = vfs_mount_type(fstype);
    if (fsid < 0) return fsid;
    mutex_lock(&vfs_namespace_lock);

    /* Any filesystem may cover a directory; its old contents are restored on unmount. */
    if ((node->flags & VFS_NODE_INITIALIZING) || node->is_mount || (node->child && vfs_mount_tree_busy_locked(node, node))) {
        mutex_unlock(&vfs_namespace_lock);
        return -EBUSY;
    }
    if (node->flags & (VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) {
        mutex_unlock(&vfs_namespace_lock);
        return -EBUSY;
    }
    node->flags |= VFS_NODE_INITIALIZING;
    mutex_unlock(&vfs_namespace_lock);

    const char    *display_source = src && *src ? src : fs_names[fsid];
    size_t         length         = strlen(display_source) + 1;
    vfs_covered_t *covered        = malloc(sizeof(*covered) + length);
    if (!covered) {
        mutex_lock(&vfs_namespace_lock);
        node->flags &= ~VFS_NODE_INITIALIZING;
        mutex_unlock(&vfs_namespace_lock);
        return -ENOMEM;
    }

    memcpy(covered->source, display_source, length);
    covered->handle          = node->handle;
    covered->inode           = node->inode;
    covered->size            = node->size;
    covered->realsize        = node->realsize;
    covered->blksz           = node->blksz;
    covered->blocks          = node->blocks;
    covered->flags           = node->flags;
    covered->createtime      = node->createtime;
    covered->readtime        = node->readtime;
    covered->writetime       = node->writetime;
    covered->birthtime       = node->birthtime;
    covered->birthtime_valid = node->birthtime_valid;
    covered->createtime_ns   = node->createtime_ns;
    covered->readtime_ns     = node->readtime_ns;
    covered->writetime_ns    = node->writetime_ns;
    covered->birthtime_ns    = node->birthtime_ns;
    covered->nlink           = node->nlink;
    covered->owner           = node->owner;
    covered->group           = node->group;
    covered->permissions     = node->permissions;
    covered->mode            = node->mode;
    covered->type            = node->type;
    covered->dev             = node->dev;
    covered->rdev            = node->rdev;
    covered->visited         = node->visited;
    covered->children        = node->child;
    for (clist_t link = node->child; link; link = link->next) vfs_dcache_remove(link->data);
    node->child = NULL;

    /* Children created by the mount callback inherit this mount's cache identity. */
    vfs_node_t old_root = node->root;
    old_fsid            = node->fsid;
    node->root          = node;
    node->visited       = 0;
    node->mount_id      = __atomic_fetch_add(&vfs_next_mount_id, 1, __ATOMIC_RELAXED);
    if (!node->mount_id) node->mount_id = __atomic_fetch_add(&vfs_next_mount_id, 1, __ATOMIC_RELAXED);
    node->handle = NULL;
    node->fsid   = fsid;
    if (fs_flags[fsid] & VFS_FS_READONLY) flags |= MOUNT_FLAG_RDONLY;
    node->flags = (node->flags & ~MOUNT_FLAG_MASK) | (flags & MOUNT_FLAG_MASK);

    if (fs_callbacks[fsid]->mount_options != vfs_empty_callback.mount_options)
        status = fs_callbacks[fsid]->mount_options(node, src, options, false);
    else
        status = fs_callbacks[fsid]->mount(src, node);
    if (status == EOK) {
        node->covered  = covered;
        node->is_mount = 1;
        vfs_icache_unbind(node);
        (void)vfs_icache_refresh(node);
        vfs_dcache_invalidate_parent(node);
        mutex_lock(&vfs_namespace_lock);
        node->flags &= ~VFS_NODE_INITIALIZING;
        mutex_unlock(&vfs_namespace_lock);
        return EOK;
    }

    vfs_restore_covered(node, covered);
    node->root     = old_root;
    node->mount_id = 0;
    node->fsid     = old_fsid;
    mutex_lock(&vfs_namespace_lock);
    node->flags &= ~VFS_NODE_INITIALIZING;
    mutex_unlock(&vfs_namespace_lock);
    return status;
}

/* Only probe device-backed filesystems. Each attempt uses the normal mount path. */
int vfs_mount_auto(const char *src, vfs_node_t node, uint64_t flags, const char *options)
{
    if (flags & (MS_REMOUNT | MS_BIND | MS_MOVE | MS_PROPAGATION_MASK)) return vfs_mount(src, node, NULL, flags, options);
    if (!src || !*src || !node) return -EINVAL;

    int last_error = -ENODEV;
    for (int i = 1; i < fs_nextid; i++) {
        if (!fs_names[i] || (fs_flags[i] & VFS_FS_NODEV) || fs_callbacks[i]->mount == vfs_empty_callback.mount) continue;
        int status = vfs_mount(src, node, fs_names[i], flags, options);
        if (status == EOK || status == -EBUSY || status == -ENOMEM || status == -ENOTDIR) return status;
        if (status != -ENOENT) last_error = status;
    }
    return last_error;
}

/* Unmount a file system from a directory: check whether the mount tree still holds references or nested mounts. */
static bool vfs_mount_tree_busy_locked(vfs_node_t node, vfs_node_t mount_root)
{
    if (!node) return false;
    if (node != mount_root && (node->is_mount || (node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_RENAME_BUSY)))) return true;
    uint32_t allowed = node == mount_root ? 1 : 0; // the caller's mount point reference
    if (node->refcount > allowed) return true;
    for (clist_t link = node->child; link; link = link->next)
        if (link->data && vfs_mount_tree_busy_locked(link->data, mount_root)) return true;
    return false;
}

/* Check whether a canonical path is equal to or below a directory path. */
static bool vfs_path_under(const char *path, const char *prefix)
{
    size_t length = strlen(prefix);
    if (!path || !length) return false;
    if (strncmp(path, prefix, length) != 0) return false;
    if (path[length] == '\0') return true;
    return prefix[length - 1] == '/' || path[length] == '/';
}

/* A process whose working directory or root lies in the mount keeps it busy. */
static bool vfs_mount_in_use_by_process(vfs_node_t mount_root)
{
    char path[CONFIG_VFS_PATH_MAX];
    if (vfs_node_path(mount_root, path, sizeof(path)) != EOK) return false;

    /*
     * The namespace lock is held here, so use the reference-free snapshot
     * helpers: dropping a process reference could run the final destructor and
     * re-enter the VFS lock.
     */
    pid_t *pids = malloc(CONFIG_PROCESS_TABLE_SIZE * sizeof(pid_t));
    if (!pids) return false;

    size_t count = process_snapshot_pids(pids, CONFIG_PROCESS_TABLE_SIZE, NULL);
    bool   busy  = false;
    char   current[CONFIG_VFS_PATH_MAX];
    for (size_t i = 0; i < count && !busy; i++) {
        if (process_path_snapshot(pids[i], 1, current, sizeof(current)) == EOK && vfs_path_under(current, path)) busy = true;
        if (process_path_snapshot(pids[i], 2, current, sizeof(current)) == EOK && vfs_path_under(current, path)) busy = true;
    }
    free(pids);
    return busy;
}

/* Resolve the requested mount point and release only the reference acquired here. */
int vfs_umount_auto(const char *path, uint64_t flags)
{
    int status;
    if (!path || !*path) return -EINVAL;
    vfs_node_t node = vfs_open_checked(path, &status);
    if (!node) return status;
    status = vfs_umount(node, flags);
    vfs_close(node);
    return status;
}

/* Unmount an exact mount point, leaving the caller's reference intact. */
int vfs_umount(vfs_node_t node, uint64_t flags)
{
    if (!node || (flags & ~(MNT_FORCE | MNT_DETACH | MNT_EXPIRE))) return -EINVAL;
    if ((flags & MNT_EXPIRE) && (flags & (MNT_FORCE | MNT_DETACH))) return -EINVAL;
    if (flags) return -EOPNOTSUPP;
    if (!(node->type & file_dir)) return -ENOTDIR;

    mutex_lock(&vfs_namespace_lock);
    if (!node->fsid || node->root != node || !node->is_mount) {
        mutex_unlock(&vfs_namespace_lock);
        return -EINVAL;
    }
    if (!node->parent || (node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_REMOUNTING)) || vfs_mount_tree_busy_locked(node, node) || vfs_mount_in_use_by_process(node)) {
        mutex_unlock(&vfs_namespace_lock);
        return -EBUSY;
    }
    node->flags |= VFS_NODE_INITIALIZING;
    mutex_unlock(&vfs_namespace_lock);

    vfs_node_t parent = node->parent;
    inotify_notify_unmount(node);
    vfs_dcache_invalidate_parent(node);
    vfs_icache_invalidate_mount(node);
    vfs_free_child(node);
    vfs_icache_unbind(node);

    /* Release the mounted root before reinstating the parent filesystem handle. */
    void *handle = node->handle;
    node->handle = NULL;

    callbackof(node, unmount)(handle);
    vfs_dcache_invalidate_parent(node);
    vfs_restore_covered(node, node->covered);

    node->covered  = NULL;
    node->mount_id = 0;
    node->fsid     = parent->fsid;
    node->root     = parent->root;
    node->is_mount = 0;

    if (node->fsid) {
        do_update(node);
    } else {
        (void)vfs_icache_bind(node);
    }
    mutex_lock(&vfs_namespace_lock);

    node->flags &= ~VFS_NODE_INITIALIZING;
    mutex_unlock(&vfs_namespace_lock);

    return EOK;
}

typedef struct vfs_mount_format_scratch {
        char path[CONFIG_VFS_PATH_MAX];
        char escaped_path[CONFIG_VFS_PATH_MAX * 4];
        char escaped_source[CONFIG_VFS_PATH_MAX * 4];
        char options[64];
        char fs_options[128];
} vfs_mount_format_scratch_t;

/* VFS operation: mount escape. */
static size_t vfs_mount_escape(char *output, size_t capacity, const char *input)
{
    size_t used = 0;
    if (!input) input = "none";
    for (size_t i = 0; input[i]; i++) {
        const char *escape = NULL;
        switch (input[i]) {
            case ' ' :
                escape = "\\040";
                break;
            case '\t' :
                escape = "\\011";
                break;
            case '\n' :
                escape = "\\012";
                break;
            case '\\' :
                escape = "\\134";
                break;
            default :
                break;
        }
        if (escape) {
            for (size_t j = 0; escape[j]; j++) {
                if (used + 1 < capacity) output[used] = escape[j];
                used++;
            }
        } else {
            if (used + 1 < capacity) output[used] = input[i];
            used++;
        }
    }
    if (capacity) output[used < capacity ? used : capacity - 1] = '\0';
    return used;
}

/* Format the mount flag options into the output buffer. */
static size_t vfs_mount_options(char *output, size_t capacity, vfs_node_t node)
{
    if (!capacity) return 0;
    int n = snprintf(output, capacity, "%s%s%s%s", (node->flags & MOUNT_FLAG_RDONLY) ? "ro" : "rw", (node->flags & MOUNT_FLAG_NOSUID) ? ",nosuid" : "",
                     (node->flags & MOUNT_FLAG_NODEV) ? ",nodev" : "", (node->flags & MOUNT_FLAG_NOEXEC) ? ",noexec" : "");
    return n < 0 ? 0 : (size_t)n;
}

/* Find the nearest enclosing mount id above the node. */
static uint64_t vfs_parent_mount_id(vfs_node_t node)
{
    for (vfs_node_t parent = node ? node->parent : NULL; parent; parent = parent->parent)
        if (parent->is_mount && parent->mount_id) return parent->mount_id;
    return node && node->mount_id ? node->mount_id : 0;
}

/* Emit one mount table line per mount in the subtree. */
static void vfs_format_mount_subtree(vfs_node_t node, char *buffer, size_t capacity, size_t *used, bool mountinfo, vfs_mount_format_scratch_t *scratch)
{
    if (!node || (node->flags & VFS_NODE_INITIALIZING)) return;
    if (node->is_mount && node->mount_id && vfs_node_path(node, scratch->path, sizeof(scratch->path)) == EOK) {
        vfs_mount_escape(scratch->escaped_path, sizeof(scratch->escaped_path), scratch->path);
        vfs_mount_escape(scratch->escaped_source, sizeof(scratch->escaped_source), node->covered->source);
        vfs_mount_options(scratch->options, sizeof(scratch->options), node);
        const char *type        = node->fsid < (uint16_t)fs_nextid && fs_names[node->fsid] ? fs_names[node->fsid] : "unknown";
        char       *destination = *used < capacity ? buffer + *used : buffer + capacity - 1;
        size_t      remaining   = *used < capacity ? capacity - *used : 0;
        int         length;
        scratch->fs_options[0] = '\0';
        if (callbackof(node, show_options) != vfs_empty_callback.show_options) callbackof(node, show_options)(node, scratch->fs_options, sizeof(scratch->fs_options));
        if (mountinfo) {
            dev_t dev = node->dev ? node->dev : MKDEV(0, node->fsid);
            length    = snprintf(destination, remaining, "%llu %llu %u:%u / %s %s - %s %s %s%s\n", node->mount_id, vfs_parent_mount_id(node), MAJOR(dev), MINOR(dev), scratch->escaped_path,
                                 scratch->options, type, scratch->escaped_source, (node->flags & MOUNT_FLAG_RDONLY) ? "ro" : "rw", scratch->fs_options);
        } else {
            length = snprintf(destination, remaining, "%s %s %s %s%s 0 0\n", scratch->escaped_source, scratch->escaped_path, type, scratch->options, scratch->fs_options);
        }
        if (length > 0) *used += (size_t)length;
    }
    for (clist_t child = node->child; child; child = child->next) vfs_format_mount_subtree((vfs_node_t)child->data, buffer, capacity, used, mountinfo, scratch);
}

/* Format the full mount table for /proc/mounts or /proc/self/mountinfo. */
size_t vfs_format_mount_table(char *buffer, size_t capacity, bool mountinfo)
{
    if (!buffer || !capacity) return 0;
    vfs_mount_format_scratch_t *scratch = malloc(sizeof(*scratch));
    if (!scratch) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("vfs: mount table scratch alloc failed.\n");
        return 0;
    }

    size_t used = 0;
    buffer[0]   = '\0';
    mutex_lock(&vfs_namespace_lock);
    vfs_format_mount_subtree(rootdir, buffer, capacity, &used, mountinfo, scratch);
    mutex_unlock(&vfs_namespace_lock);
    free(scratch);

    if (used >= capacity) {
        buffer[capacity - 1] = '\0';
        return capacity - 1;
    }
    return used;
}

/* Read data from a file node into the provided memory buffer */
size_t vfs_read(vfs_node_t file, void *addr, size_t offset, size_t size)
{
    if (!file || !addr) return (size_t)-1;
    if (vfs_access_check(file, VFS_ACCESS_R)) return (size_t)-1;
    do_update(file);

    if (file->type & file_dir) return (size_t)-1;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    int64_t              result  = mapping ? pagecache_read(mapping, addr, offset, size) : (int64_t)callbackof(file, read)(file->handle, addr, offset, size);
    if (mapping) file->size = pagecache_size(mapping);
    if (result > 0) {
        vfs_touch_access(file);
        inotify_notify(file, IN_ACCESS);
    }
    return (size_t)result;
}

/* Read data from a link file node into the provided memory buffer */
size_t vfs_readlink(vfs_node_t node, char *buf, size_t bufsize)
{
    size_t len;

    if (!node || !buf || !bufsize) return 0;
    if (node->linkname) {
        len = strlen(node->linkname);
        if (len > bufsize) len = bufsize;
        memcpy(buf, node->linkname, len);
        return len;
    }

    return callbackof(node, readlink)(node, buf, 0, bufsize);
}

/* Write data from the provided memory buffer to a file node */
size_t vfs_write(vfs_node_t file, const void *addr, size_t offset, size_t size)
{
    if (!file || !addr) return (size_t)-1;
    if (file->flags & VFS_NODE_SWAPFILE) return (size_t)-1;
    if (vfs_access_check(file, VFS_ACCESS_W)) return (size_t)-1;
    do_update(file);

    if (file->type & file_dir) return (size_t)-1;
    uint32_t file_flags = vfs_node_fileflags(file);
    if ((file_flags & FS_IMMUTABLE_FL) || ((file_flags & FS_APPEND_FL) && offset != file->size)) return (size_t)-1;
    if (vfs_writer_begin(file)) return (size_t)-1;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    int64_t              ret     = mapping ? pagecache_write(mapping, addr, offset, size) : (int64_t)callbackof(file, write)(file->handle, addr, offset, size);

    if (mapping) {
        file->size = pagecache_size(mapping);
    } else {
        do_update(file);
    }
    vfs_writer_put(file);
    if (ret > 0) {
        vfs_touch_modify(file);
        inotify_notify(file, IN_MODIFY);
    }
    return (size_t)ret;
}

/* Read from a file node as a specific process, optionally enforcing its permissions. */
static int64_t vfs_file_read_process_impl(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc, bool check_access)
{
    if (!file || !addr) return -EINVAL;
    if (check_access && vfs_access_check_process(file, VFS_ACCESS_R, proc)) return -EACCES;
    do_update(file);
    if (file->type & file_dir) return -EISDIR;

    int64_t              result;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    if (mapping) {
        result = pagecache_read(mapping, addr, offset, size);
    } else if (callbackof(file, file_read) != vfs_empty_callback.file_read) {
        result = callbackof(file, file_read)(file, private_data, flags, addr, offset, size);
    } else {
        size_t legacy_ret = callbackof(file, read)(file->handle, addr, offset, size);
        result            = legacy_ret == (size_t)-1 ? -EIO : (int64_t)legacy_ret;
    }

    /*
     * A filesystem callback may return a short read, but never more bytes
     * than the caller supplied.  Enforce the contract before the syscall
     * layer copies from its bounded bounce buffer.
     */
    if (result > 0 && (uint64_t)result > size) {
        plogk("vfs: Read overrun from %s callback: returned %lld for %zu requested.\n", file->name, result, size);
        return -EIO;
    }
    if (result > 0) {
        vfs_touch_access(file);
        inotify_notify(file, IN_ACCESS);
    }
    return result;
}

/*
 * Read through an already-authorized descriptor.  Access rights are decided
 * once at open time and travel with the open file description across setuid,
 * fork and exec; re-checking the current fsuid here would revoke access that
 * was legitimately granted (e.g. a shell inheriting its terminal from su).
 */
int64_t vfs_file_read_granted(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_read_process_impl(file, private_data, flags, addr, offset, size, proc, false);
}

/* Read from a file node as a specific process, enforcing its permissions. */
int64_t vfs_file_read_process(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_read_process_impl(file, private_data, flags, addr, offset, size, proc, true);
}

/* Read a file node as the current process. */
int64_t vfs_file_read(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size)
{
    return vfs_file_read_process(file, private_data, flags, addr, offset, size, process_current());
}

/* Write to a file node as a specific process, optionally enforcing its permissions. */
static int64_t vfs_file_write_process_impl(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc, bool check_access)
{
    int64_t ret;

    if (!file || !addr) return -EINVAL;
    if (file->flags & VFS_NODE_SWAPFILE) return -EBUSY;
    if (check_access && vfs_access_check_process(file, VFS_ACCESS_W, proc)) return -EACCES;
    do_update(file);
    if (file->type & file_dir) return -EISDIR;
    int guard = vfs_write_flag_guard(file, flags, offset);
    if (guard != EOK) return guard;

    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    if (mapping) {
        guard = vfs_writer_begin(file);
        if (guard) return guard;
        ret = pagecache_write(mapping, addr, offset, size);
        vfs_writer_put(file);
        file->size = pagecache_size(mapping);
    } else if (callbackof(file, file_write) != vfs_empty_callback.file_write) {
        ret = callbackof(file, file_write)(file, private_data, flags, addr, offset, size);
    } else {
        size_t legacy_ret = callbackof(file, write)(file->handle, addr, offset, size);
        ret               = legacy_ret == (size_t)-1 ? -EIO : (int64_t)legacy_ret;
    }
    if (ret > 0 && (uint64_t)ret > size) return -EIO;

    if (!mapping) do_update(file);
    if (ret > 0) {
        vfs_touch_modify(file);
        inotify_notify(file, IN_MODIFY);
    }
    return ret;
}

/* Write through an already-authorized descriptor; see vfs_file_read_granted(). */
int64_t vfs_file_write_granted(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_write_process_impl(file, private_data, flags, addr, offset, size, proc, false);
}

/* Write to a file node as a specific process, enforcing its permissions. */
int64_t vfs_file_write_process(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_write_process_impl(file, private_data, flags, addr, offset, size, proc, true);
}

/* Write a file node as the current process. */
int64_t vfs_file_write(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size)
{
    return vfs_file_write_process(file, private_data, flags, addr, offset, size, process_current());
}

/*
 * Userspace I/O is carried through VFS instead of being unconditionally
 * bounced by the syscall layer.  Filesystems that understand user buffers
 * (pipes and no-copy devices) can consume them directly; all existing
 * callbacks retain their old semantics through this bounded fallback.
 */
static int64_t vfs_file_read_user_process_impl(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc, bool check_access)
{
    if (!file || (!addr && size)) return -EINVAL;
    if (!user_range_ok(addr, size)) return -EFAULT;
    vfs_file_read_user_cb_t read_user = callbackof(file, file_read_user);

    /*
     * Pipes are already opened and have no cache-backed metadata to refresh.
     * Keep their user-buffer callback completely outside the generic VFS
     * update path: do_update() calls pipe stat on every short read, which is
     * particularly expensive for small-block streaming workloads.
     */
    if ((file->type & (file_stream | file_pipe)) && read_user != vfs_empty_callback.file_read_user) {
        if (check_access && vfs_access_check_process(file, VFS_ACCESS_R, proc)) return -EACCES;

        int64_t ret = read_user(file, private_data, flags, addr, offset, size, proc);
        if (ret > 0 && (uint64_t)ret > size) return -EIO;
        if (ret > 0) inotify_notify(file, IN_ACCESS);
        return ret;
    }

    /*
     * Page-cached regular files must use the cache path for both kernel and
     * userspace buffers.  Calling a filesystem's direct-user callback after
     * O_TRUNC has created a mapping would update the backing inode while the
     * zero-length cache continued to shadow it (and vice versa).
     */
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    if (!mapping && read_user != vfs_empty_callback.file_read_user) {
        if (check_access && vfs_access_check_process(file, VFS_ACCESS_R, proc)) return -EACCES;
        do_update(file);
        if (file->type & file_dir) return -EISDIR;

        int64_t ret = read_user(file, private_data, flags, addr, offset, size, proc);
        if (ret > 0 && (uint64_t)ret > size) return -EIO;
        if (ret > 0) {
            vfs_touch_access(file);
            inotify_notify(file, IN_ACCESS);
        }
        return ret;
    }

    if (!size) return 0;

    size_t   capacity = size < VFS_USER_IO_CHUNK ? size : VFS_USER_IO_CHUNK;
    uint8_t *tmp      = malloc(capacity);
    if (!tmp) return -ENOMEM;

    size_t  done   = 0;
    int64_t result = 0;
    while (done < size) {
        size_t  chunk = size - done < capacity ? size - done : capacity;
        int64_t ret
            = check_access ? vfs_file_read_process(file, private_data, flags, tmp, offset + done, chunk, proc) : vfs_file_read_granted(file, private_data, flags, tmp, offset + done, chunk, proc);
        if (ret < 0) {
            result = done ? (int64_t)done : ret;
            goto out;
        }
        if (!ret) break;
        if ((uint64_t)ret > chunk) {
            result = done ? (int64_t)done : -EIO;
            goto out;
        }
        if (copy_to_user((uint8_t *)addr + done, tmp, (size_t)ret)) {
            result = done ? (int64_t)done : -EFAULT;
            goto out;
        }
        done += (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    result = (int64_t)done;
out:
    free(tmp);
    return result;
}

/* Read through an already-authorized descriptor; see vfs_file_read_granted(). */
int64_t vfs_file_read_user_granted(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_read_user_process_impl(file, private_data, flags, addr, offset, size, proc, false);
}

/* Read through a process-authorized descriptor; see vfs_file_read_granted(). */
int64_t vfs_file_read_user_process(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_read_user_process_impl(file, private_data, flags, addr, offset, size, proc, true);
}

/* Write through a process-authorized descriptor; see vfs_file_write_granted(). */
static int64_t vfs_file_write_user_process_impl(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc, bool check_access)
{
    if (!file || (!addr && size)) return -EINVAL;
    if (!user_range_ok(addr, size)) return -EFAULT;
    vfs_file_write_user_cb_t write_user = callbackof(file, file_write_user);

    /*
     * See the matching read path above. A pipe write only moves bytes and
     * must not perform a per-call metadata refresh through do_update().
     */
    if ((file->type & (file_stream | file_pipe)) && write_user != vfs_empty_callback.file_write_user) {
        if (file->flags & VFS_NODE_SWAPFILE) return -EBUSY;
        if (check_access && vfs_access_check_process(file, VFS_ACCESS_W, proc)) return -EACCES;

        int64_t ret = write_user(file, private_data, flags, addr, offset, size, proc);
        if (ret > 0 && (uint64_t)ret > size) return -EIO;
        if (ret > 0) inotify_notify(file, IN_MODIFY);
        return ret;
    }

    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    if (!mapping && write_user != vfs_empty_callback.file_write_user) {
        if (file->flags & VFS_NODE_SWAPFILE) return -EBUSY;
        if (check_access && vfs_access_check_process(file, VFS_ACCESS_W, proc)) return -EACCES;
        do_update(file);
        if (file->type & file_dir) return -EISDIR;

        int64_t ret = write_user(file, private_data, flags, addr, offset, size, proc);
        if (ret > 0 && (uint64_t)ret > size) return -EIO;
        if (ret >= 0) do_update(file);
        if (ret > 0) {
            vfs_touch_modify(file);
            inotify_notify(file, IN_MODIFY);
        }
        return ret;
    }

    if (!size) {
        uint8_t empty = 0;
        return check_access ? vfs_file_write_process(file, private_data, flags, &empty, offset, 0, proc) : vfs_file_write_granted(file, private_data, flags, &empty, offset, 0, proc);
    }

    size_t   capacity = size < VFS_USER_IO_CHUNK ? size : VFS_USER_IO_CHUNK;
    uint8_t *tmp      = malloc(capacity);
    if (!tmp) return -ENOMEM;

    size_t  done   = 0;
    int64_t result = 0;
    while (done < size) {
        size_t chunk = size - done < capacity ? size - done : capacity;
        if (copy_from_user(tmp, (const uint8_t *)addr + done, chunk)) {
            result = done ? (int64_t)done : -EFAULT;
            goto out;
        }
        int64_t ret
            = check_access ? vfs_file_write_process(file, private_data, flags, tmp, offset + done, chunk, proc) : vfs_file_write_granted(file, private_data, flags, tmp, offset + done, chunk, proc);
        if (ret < 0) {
            result = done ? (int64_t)done : ret;
            goto out;
        }
        if (!ret) break;
        if ((uint64_t)ret > chunk) {
            result = done ? (int64_t)done : -EIO;
            goto out;
        }
        done += (size_t)ret;
        if ((size_t)ret < chunk) break;
    }
    result = (int64_t)done;
out:
    free(tmp);
    return result;
}

/* Write through an already-authorized descriptor; see vfs_file_read_granted(). */
int64_t vfs_file_write_user_granted(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_write_user_process_impl(file, private_data, flags, addr, offset, size, proc, false);
}

/* Write through a process-authorized descriptor; see vfs_file_write_granted(). */
int64_t vfs_file_write_user_process(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, process_t *proc)
{
    return vfs_file_write_user_process_impl(file, private_data, flags, addr, offset, size, proc, true);
}

/* Find the nearest mount point at or above a node */
vfs_node_t vfs_containing_mount(vfs_node_t node)
{
    for (vfs_node_t current = node; current; current = current->parent) {
        if (current->is_mount) return current;
        if (current == current->parent) break;
    }
    return NULL;
}

/* Check whether the node's mount subtree is read-only. */
int vfs_mount_is_readonly(vfs_node_t node)
{
    vfs_node_t mount = vfs_containing_mount(node);
    return mount && (mount->flags & MOUNT_FLAG_RDONLY);
}

/* Read a node's filesystem attribute flags, or zero when unsupported. */
uint32_t vfs_node_fileflags(vfs_node_t node)
{
    uint32_t flags = 0;
    if (!node || callbackof(node, getflags) == vfs_empty_callback.getflags) return 0;
    (void)callbackof(node, getflags)(node, &flags);
    return flags;
}

/* Check whether the node's filesystem declares device-node support. */
bool vfs_node_supports_device_nodes(vfs_node_t node)
{
    return node && node->fsid && node->fsid < (uint16_t)fs_nextid && (fs_flags[node->fsid] & VFS_FS_DEVICE_NODES);
}

/* Check whether the node's filesystem stores tmpfs_file_t handles. */
bool vfs_node_uses_tmpfs_handles(vfs_node_t node)
{
    return node && node->fsid && node->fsid < (uint16_t)fs_nextid && (fs_flags[node->fsid] & VFS_FS_TMPFS_HANDLES);
}

/* Check whether the node's filesystem can persist named FIFOs. */
bool vfs_node_supports_fifo(vfs_node_t node)
{
    return node && node->fsid && node->fsid < (uint16_t)fs_nextid && (fs_flags[node->fsid] & VFS_FS_FIFO);
}

/* Whether names under this directory compare case-insensitively. */
bool vfs_node_casefold(vfs_node_t parent)
{
    return parent && parent->fsid && parent->fsid < (uint16_t)fs_nextid && (fs_flags[parent->fsid] & VFS_FS_CASEFOLD);
}

/* Compare two pathname components using the directory's filesystem rules. */
int vfs_name_compare(vfs_node_t parent, const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    if (parent && parent->fsid && parent->fsid < (uint16_t)fs_nextid && fs_callbacks[parent->fsid]->name_compare != vfs_empty_callback.name_compare)
        return fs_callbacks[parent->fsid]->name_compare(parent, a, b);
    if (!vfs_node_casefold(parent)) return strcmp(a, b);
    for (;;) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb || !ca) return (int)ca - (int)cb;
    }
}

/* Hash a pathname component using the directory's filesystem rules. */
uint64_t vfs_name_hash(vfs_node_t parent, const char *name)
{
    uint64_t hash = 1469598103934665603ULL ^ (uint64_t)(uintptr_t)parent;
    if (parent && parent->fsid && parent->fsid < (uint16_t)fs_nextid && fs_callbacks[parent->fsid]->name_hash != vfs_empty_callback.name_hash) {
        hash ^= fs_callbacks[parent->fsid]->name_hash(parent, name ? name : "");
        hash *= 1099511628211ULL;
    } else if (name) {
        bool   fold = vfs_node_casefold(parent);
        size_t len  = strlen(name);
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)name[i];
            if (fold && c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
            hash ^= c;
            hash *= 1099511628211ULL;
        }
    }
    hash ^= hash >> 32;
    return hash;
}

/* Flush all cached data for the file to stable storage, then report the errors this descriptor owes. */
int vfs_fsync(vfs_node_t file, uint32_t *wb_err, int data_only)
{
    if (!file) return -EINVAL;
    do_update(file);
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 0);
    if (mapping) {
        /* Take the mark past everything recorded up to now, including this flush's own failure. */
        int status   = pagecache_writeback(mapping, 0, UINT64_MAX, PAGECACHE_WB_SYNC);
        int recorded = pagecache_wb_err_check(mapping, wb_err);
        return status != EOK ? status : recorded;
    }
    if (callbackof(file, sync) != vfs_empty_callback.sync) return callbackof(file, sync)(file->handle, data_only);
    return EOK;
}

/* Writeback error mark a descriptor takes when it opens this node. */
uint32_t vfs_wb_err_sample(vfs_node_t node)
{
    return pagecache_wb_err_sample(vfs_pagecache_mapping(node, 0));
}

/* Report a writeback error no descriptor has taken yet, for a flush that has no descriptor behind it. */
int vfs_wb_err_claim(vfs_node_t node)
{
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(node, 0);
    if (!mapping) return 0;
    uint32_t sample = pagecache_wb_err_sample(mapping);
    return pagecache_wb_err_check(mapping, &sample);
}

/* Write back a byte range of the file. */
int vfs_writeback_range(vfs_node_t file, uint64_t start, uint64_t end, int data_only)
{
    if (!file || end < start) return -EINVAL;
    do_update(file);
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 0);
    if (mapping) return pagecache_writeback(mapping, start, end, PAGECACHE_WB_SYNC);
    if (callbackof(file, sync) != vfs_empty_callback.sync) return callbackof(file, sync)(file->handle, data_only);
    return EOK;
}

/* Write back every dirty page in the system page cache. */
int vfs_sync_all(void)
{
    return pagecache_writeback_all(PAGECACHE_WB_SYNC);
}

/* Truncate or extend a regular file to the given size. */
int vfs_truncate(vfs_node_t file, uint64_t size)
{
    if (!file) return -EINVAL;
    if (vfs_mount_is_readonly(file)) return -EROFS;
    int guard = vfs_flag_guard(file, 0);
    if (guard != EOK) return guard;
    if (file->flags & VFS_NODE_SWAPFILE) return -EBUSY;
    do_update(file);
    if ((file->type & ~file_delete) != file_none) return file->type & file_dir ? -EISDIR : -EINVAL;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    int                  result;
    if (mapping) {
        guard = vfs_writer_begin(file);
        if (guard) return guard;
        result = pagecache_truncate(mapping, size);
        vfs_writer_put(file);
    } else if (callbackof(file, resize) != vfs_empty_callback.resize) {
        result = callbackof(file, resize)(file->handle, size);
    } else {
        result = -EOPNOTSUPP;
    }
    if (!result) {
        file->size = size;
        vfs_touch_modify(file);
        inotify_notify(file, IN_MODIFY);
    }
    return result;
}

/* Drop cached pages in a byte range, optionally discarding dirty data. */
int vfs_invalidate_pages(vfs_node_t file, uint64_t start, uint64_t end, int discard_dirty)
{
    if (!file) return -EINVAL;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 0);
    if (!mapping) return EOK;
    return pagecache_invalidate(mapping, start, end, discard_dirty ? PAGECACHE_INVALIDATE_DISCARD_DIRTY : 0);
}

/* Evict cached pages in a byte range, optionally writing them back first. */
int vfs_drop_pages(vfs_node_t file, uint64_t start, uint64_t end, int writeback)
{
    if (!file || end < start) return -EINVAL;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 0);
    if (!mapping) return EOK;
    return pagecache_evict(mapping, start, end, writeback ? PAGECACHE_EVICT_WRITEBACK : 0);
}

/* Prefetch a byte range into the page cache. */
int vfs_readahead(vfs_node_t file, uint64_t offset, size_t size)
{
    if (!file) return -EINVAL;
    do_update(file);
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    return mapping ? pagecache_readahead(mapping, offset, size) : -EOPNOTSUPP;
}

/* Start an executable mapping, failing if a writer is active. */
int vfs_exec_begin(vfs_node_t node)
{
    if (!vfs_node_uses_tmpfs_handles(node)) return -EOPNOTSUPP;
    int64_t n = __atomic_load_n(&node->exec_access, __ATOMIC_RELAXED);

    do {
        if (n < 0) return -ETXTBSY;
    } while (!__atomic_compare_exchange_n(&node->exec_access, &n, n + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));

    /* Link creation can detach the cache mapping. */
    if (!node->mapping || !vfs_pagecache_eligible(node)) {
        vfs_exec_put(node);
        return -EOPNOTSUPP;
    }
    return EOK;
}

/* Take an extra reference for an executable VMA. */
void vfs_exec_get(void *node)
{
    __atomic_add_fetch(&((vfs_node_t)node)->exec_access, 1, __ATOMIC_RELAXED);
}

/* Release an executable VMA reference. */
void vfs_exec_put(void *node)
{
    __atomic_sub_fetch(&((vfs_node_t)node)->exec_access, 1, __ATOMIC_RELEASE);
}

/* Start a writer, failing if the file is mapped for execution. */
int vfs_writer_begin(vfs_node_t node)
{
    int64_t n = __atomic_load_n(&node->exec_access, __ATOMIC_RELAXED);
    do {
        if (n > 0) return -ETXTBSY;
    } while (!__atomic_compare_exchange_n(&node->exec_access, &n, n - 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    return EOK;
}

/* Take an extra reference for a writer. */
void vfs_writer_get(void *node)
{
    __atomic_sub_fetch(&((vfs_node_t)node)->exec_access, 1, __ATOMIC_RELAXED);
}

/* Release a writer reference. */
void vfs_writer_put(void *node)
{
    __atomic_add_fetch(&((vfs_node_t)node)->exec_access, 1, __ATOMIC_RELEASE);
}

/* Pin the file's cache mapping so it survives eviction. */
int vfs_cache_mapping_pin(vfs_node_t file)
{
    if (!file) return -EINVAL;
    pagecache_mapping_t *mapping = file->mapping;
    if (!mapping) {
        do_update(file);
        mapping = vfs_pagecache_mapping(file, 1);
    }
    if (!mapping) return -EOPNOTSUPP;
    pagecache_mapping_pin(mapping);
    return EOK;
}

/* Release a pin on the file's cache mapping. */
void vfs_cache_mapping_unpin(vfs_node_t file)
{
    if (file && file->mapping) pagecache_mapping_unpin(file->mapping);
}

/* Map a cached page to a physical frame for userspace DMA. */
int vfs_cache_map_page(vfs_node_t file, uint64_t index, int dirty, uint64_t *physical)
{
    if (!file || !physical) return -EINVAL;
    pagecache_mapping_t *mapping = vfs_pagecache_mapping(file, 1);
    if (!mapping) return -EOPNOTSUPP;

    /*
     * Reclaim publishes PC_PAGE_EVICTING before unlinking a page.  A fault
     * racing that short window can legitimately receive -ENOENT from
     * pagecache_lock_page(); treating it as a bad userspace address turns a
     * transient SMP cache race into SIGSEGV.  Drop the reference and retry so
     * the next lookup can install or find the replacement page.
     */
    for (unsigned attempt = 0; attempt < 4; attempt++) {
        pagecache_page_t *page = pagecache_get_page(mapping, index, 1);
        if (!page) return -ENOMEM;
        int result = pagecache_lock_page(page, 1);
        if (!result) {
            if (dirty) pagecache_mark_dirty(page);
            *physical = pagecache_page_physical(page);
            if (frame_retain_range(*physical, 1)) result = -ENOMEM;
            pagecache_unlock_page(page);
            pagecache_put_page(page);
            if (!result) pagecache_mmap_readahead(mapping, index);
            return result;
        }
        pagecache_put_page(page);
        if (result != -ENOENT) return result;
        cpu_relax();
    }
    return -EAGAIN;
}

/* Mark every cached page in a byte range as dirty. */
int vfs_cache_mark_dirty_range(vfs_node_t file, uint64_t start, uint64_t end)
{
    if (!file || end < start || !file->mapping) return -EINVAL;
    uint64_t first = start / PAGECACHE_PAGE_SIZE;
    uint64_t last  = end / PAGECACHE_PAGE_SIZE;
    for (uint64_t index = first; index <= last; index++) {
        pagecache_page_t *page = pagecache_get_page(file->mapping, index, 0);
        if (page) {
            int result = pagecache_lock_page(page, 0);
            if (!result) {
                pagecache_mark_dirty(page);
                pagecache_unlock_page(page);
            }
            pagecache_put_page(page);
            if (result) return result;
        }
        if (index == UINT64_MAX) break;
    }
    inotify_notify(file, IN_MODIFY);
    return EOK;
}

/* Forward an ioctl to the file's callback. */
int vfs_file_ioctl(vfs_node_t file, void *private_data, uint64_t flags, size_t req, void *arg)
{
    if (!file) return -EINVAL;
    do_update(file);
    if (req == FS_IOC_GETFLAGS || req == FS_IOC_SETFLAGS) {
        if (!arg) return -EFAULT;
        uint32_t value = 0;
        if (req == FS_IOC_GETFLAGS) {
            if (callbackof(file, getflags) == vfs_empty_callback.getflags) return -ENOTTY;
            int status = callbackof(file, getflags)(file, &value);
            if (status != EOK) return status;
            return copy_to_user(arg, &value, sizeof(value)) ? -EFAULT : EOK;
        }
        if (vfs_mount_is_readonly(file)) return -EROFS;
        if (callbackof(file, setflags) == vfs_empty_callback.setflags) return -ENOTTY;
        process_t *proc = process_current();
        if (proc && proc->fsuid != 0 && proc->fsuid != file->owner) return -EPERM;
        if (copy_from_user(&value, arg, sizeof(value))) return -EFAULT;
        return callbackof(file, setflags)(file, value);
    }
    if (file->type & file_dir) return -EISDIR;
    if (callbackof(file, file_ioctl) != vfs_empty_callback.file_ioctl) return callbackof(file, file_ioctl)(file, private_data, flags, req, arg);
    return callbackof(file, ioctl)(file->handle, req, arg);
}

/* Poll a file for readiness of the given events. */
int vfs_file_poll(vfs_node_t file, void *private_data, uint64_t flags, size_t events)
{
    if (!file) return -EINVAL;
    do_update(file);
    if (file->type & file_dir) return -EISDIR;
    if (callbackof(file, file_poll) != vfs_empty_callback.file_poll) return callbackof(file, file_poll)(file, private_data, flags, events);
    return callbackof(file, poll)(file->handle, events);
}

/* Notify the filesystem that the last descriptor closed. */
void vfs_file_descriptor_close(vfs_node_t file, void *private_data)
{
    if (!file) return;
    if (callbackof(file, file_descriptor_close) != vfs_empty_callback.file_descriptor_close) callbackof(file, file_descriptor_close)(file, private_data);
}

/* Return the readiness-notification source of a file. */
vfs_poll_source_t *vfs_file_poll_source(vfs_node_t file, void *private_data)
{
    if (!file) return NULL;
    if (callbackof(file, file_poll_source) != vfs_empty_callback.file_poll_source) {
        vfs_poll_source_t *source = callbackof(file, file_poll_source)(file, private_data);
        if (source) return source;
    }
    return &file->poll_source;
}

/* Initialize a poll source. */
void vfs_poll_source_init(vfs_poll_source_t *source)
{
    if (!source) return;
    memset(source, 0, sizeof(*source));
}

/* Register a subscription, notifying immediately if the source is closed. */
void vfs_poll_source_subscribe(vfs_poll_source_t *source, vfs_poll_subscription_t *subscription, uint32_t events, vfs_poll_notify_t notify, void *context)
{
    if (!source || !subscription || !notify) return;
    spin_lock(&source->lock);
    subscription->notify  = notify;
    subscription->context = context;
    subscription->events  = events;
    bool closed           = source->closed;
    if (!closed) {
        subscription->next       = source->subscribers;
        subscription->subscribed = true;
        source->subscribers      = subscription;
    } else {
        subscription->next       = NULL;
        subscription->subscribed = false;
    }
    spin_unlock(&source->lock);
    if (closed) notify(subscription, UINT32_MAX);
}

/* Remove a subscription from the source. */
void vfs_poll_source_unsubscribe(vfs_poll_source_t *source, vfs_poll_subscription_t *subscription)
{
    if (!source || !subscription) return;
    spin_lock(&source->lock);
    vfs_poll_subscription_t **link = &source->subscribers;
    while (*link && *link != subscription) link = &(*link)->next;
    if (*link) {
        *link = subscription->next;

        /*
         * Only touch ->next while the subscription is still linked.  A
         * subscription detached by vfs_poll_source_close() is iterated
         * outside the lock; clearing its ->next here would truncate that
         * iteration.
         */
        subscription->next = NULL;
    }
    subscription->subscribed = false;
    spin_unlock(&source->lock);
}

/* Deliver matching events to every subscribed poll waiter. */
void vfs_poll_source_notify(vfs_poll_source_t *source, uint32_t events)
{
    if (!source) return;
    if (!__atomic_load_n(&source->subscribers, __ATOMIC_ACQUIRE)) return;
    spin_lock(&source->lock);
    for (vfs_poll_subscription_t *sub = source->subscribers; sub; sub = sub->next) {
        uint32_t matched = events & sub->events;
        if (matched) sub->notify(sub, matched);
    }
    spin_unlock(&source->lock);
}

/* Close the source, waking all subscribers exactly once. */
void vfs_poll_source_close(vfs_poll_source_t *source, uint32_t events)
{
    if (!source) return;

    spin_lock(&source->lock);
    source->closed                        = true;
    vfs_poll_subscription_t *subscription = source->subscribers;
    source->subscribers                   = NULL;
    for (vfs_poll_subscription_t *sub = subscription; sub; sub = sub->next) sub->subscribed = false;
    spin_unlock(&source->lock);

    /*
     * Close is one-shot: the subscriber list is detached under the lock and a
     * concurrent unsubscribe (epoll_ctl(EPOLL_CTL_DEL), poll timeout) can no
     * longer mutate a detached subscription's ->next, so nothing can free or
     * truncate the snapshot.  Callbacks run after the lock is released - they may
     * unsubscribe other poll sources, remove epoll items, drop file references,
     * or close a source owning one of these subscriptions - because running them
     * under source->lock would self-deadlock on a cascading epoll close.
     */
    while (subscription) {
        vfs_poll_subscription_t *next    = subscription->next;
        uint32_t                 matched = events & subscription->events;
        subscription->next               = NULL;
        if (matched) subscription->notify(subscription, matched);
        subscription = next;
    }
}

/* Subscribe to readiness notifications on a node's poll source. */
void vfs_poll_subscribe(vfs_node_t file, vfs_poll_subscription_t *subscription, uint32_t events, vfs_poll_notify_t notify, void *context)
{
    if (file) vfs_poll_source_subscribe(&file->poll_source, subscription, events, notify, context);
}

/* Remove a readiness-notification subscription. */
void vfs_poll_unsubscribe(vfs_node_t file, vfs_poll_subscription_t *subscription)
{
    if (file) vfs_poll_source_unsubscribe(&file->poll_source, subscription);
}

/* Notify subscribers of readiness events on a node. */
void vfs_poll_notify(vfs_node_t file, uint32_t events)
{
    if (file) vfs_poll_source_notify(&file->poll_source, events);
}

/* Close the file or directory node */
int vfs_close(vfs_node_t node)
{
    if (!node) return -EINVAL;

    mutex_lock(&vfs_namespace_lock);

    /*
     * Namespace nodes must be closed exactly once for every retained
     * reference.  Anonymous descriptor nodes deliberately start at zero and
     * use their first close as the final release.
     */
    if (!node->refcount && node->parent && !(node->type & file_delete)) {
        mutex_unlock(&vfs_namespace_lock);
        return -EINVAL;
    }
    if (node->refcount) node->refcount--;
    bool last_ref = (node->refcount == 0);

    if (node == rootdir || !node->handle || node->type & file_proxy || !last_ref) {
        mutex_unlock(&vfs_namespace_lock);
        return EOK;
    }

    if (!(node->type & file_delete)) {
        /*
         * Non-delete close: invoke the close callback once.
         * For anonymous nodes (parent == NULL) that have no filesystem
         * entry, free the handle and node now instead of leaking them.
         */
        bool anonymous = node->parent == NULL;
        if (anonymous) {
            node->flags |= VFS_NODE_FINALIZING;
            spin_lock(&node->poll_source.lock);
            node->poll_source.closed = true;
            spin_unlock(&node->poll_source.lock);
        }
        mutex_unlock(&vfs_namespace_lock);
        if (anonymous) vfs_poll_notify(node, UINT32_MAX);
        if (node->mapping) (void)pagecache_writeback(node->mapping, 0, UINT64_MAX, PAGECACHE_WB_SYNC);
        if (anonymous) vfs_pagecache_destroy(node);
        callbackof(node, close)(node->handle);
        if (anonymous) {
            callbackof(node, free)(node->handle);
            node->handle = 0;
            vfs_free(node);
        }
        return EOK;
    }

    node->flags |= VFS_NODE_FINALIZING;
    mutex_unlock(&vfs_namespace_lock);

    if (node->type & file_dir) {
        mutex_lock(&vfs_namespace_lock);
        bool not_empty = vfs_directory_has_visible_children(node);
        mutex_unlock(&vfs_namespace_lock);
        if (not_empty) {
            mutex_lock(&vfs_namespace_lock);
            node->flags &= ~VFS_NODE_FINALIZING;
            mutex_unlock(&vfs_namespace_lock);
            return -ENOTEMPTY;
        }
    }

    if (node->mapping && !(node->flags & VFS_NODE_DELETE_COMMITTED)) {
        int result = pagecache_writeback(node->mapping, 0, UINT64_MAX, PAGECACHE_WB_SYNC);
        if (result) {
            mutex_lock(&vfs_namespace_lock);
            node->flags &= ~VFS_NODE_FINALIZING;
            mutex_unlock(&vfs_namespace_lock);
            return result;
        }
    }

    if (!(node->flags & VFS_NODE_DELETE_COMMITTED)) {
        int res = node->parent ? callbackof(node, del)(node->parent->handle, node) : EOK;
        if (res < 0) {
            mutex_lock(&vfs_namespace_lock);
            node->flags &= ~VFS_NODE_FINALIZING;
            mutex_unlock(&vfs_namespace_lock);
            return res;
        }
    }

    /*
     * A synchronous unlink has already released the backing inode/blocks.
     * Never let mapping destruction write stale pages back to that storage.
     */
    if (node->mapping && (node->flags & VFS_NODE_DELETE_COMMITTED)) (void)pagecache_invalidate(node->mapping, 0, UINT64_MAX, PAGECACHE_INVALIDATE_DISCARD_DIRTY);
    vfs_pagecache_destroy(node);
    callbackof(node, close)(node->handle);
    vfs_node_t retained_parent = NULL;
    mutex_lock(&vfs_namespace_lock);
    if (!(node->flags & VFS_NODE_UNLINKED) && node->parent) {
        vfs_node_t parent = node->parent;
        vfs_dcache_remove(node);
        node->parent->child = clist_delete(node->parent->child, node);
        node->flags |= VFS_NODE_UNLINKED;
        vfs_dcache_add_negative(parent, node->name);
    }
    if (node->flags & VFS_NODE_PARENT_RETAINED) {
        retained_parent = node->parent;
        node->flags &= ~VFS_NODE_PARENT_RETAINED;
    }
    node->parent = NULL;
    mutex_unlock(&vfs_namespace_lock);
    callbackof(node, free)(node->handle);
    node->handle = 0;
    vfs_free(node);
    if (retained_parent) vfs_close(retained_parent);
    return EOK;
}

/* Unlink a node from its parent, deferring the final free. */
int vfs_namespace_unlink(vfs_node_t node)
{
    if (!node || node == rootdir) return -EINVAL;
    if (node->flags & VFS_NODE_MANAGED) return -EPERM;
    if (node->flags & VFS_NODE_SWAPFILE) return -EBUSY;
    if (!node->parent) return -EINVAL;
    if (vfs_flag_guard(node, 0) != EOK || vfs_flag_guard(node->parent, 0) != EOK) return -EPERM;

    mutex_lock(&vfs_namespace_lock);
    if ((node->flags & (VFS_NODE_UNLINKED | VFS_NODE_UNLINKING | VFS_NODE_RENAME_BUSY)) || !node->parent || (node->parent->flags & VFS_NODE_RENAME_BUSY)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOENT;
    }
    if ((node->type & file_dir) && vfs_directory_has_visible_children(node)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOTEMPTY;
    }

    node->flags |= VFS_NODE_UNLINKING;
    mutex_unlock(&vfs_namespace_lock);

    int status = callbackof(node, del)(node->parent->handle, node);
    if (status < 0) {
        mutex_lock(&vfs_namespace_lock);
        node->flags &= ~VFS_NODE_UNLINKING;
        mutex_unlock(&vfs_namespace_lock);
        return status;
    }

    if (!(node->flags & VFS_NODE_EVENT_DELETE)) {
        node->flags |= VFS_NODE_EVENT_DELETE;
        inotify_notify_delete(node);
    }
    vfs_inode_drop_link(node);

    mutex_lock(&vfs_namespace_lock);
    vfs_node_t parent = node->parent;
    vfs_dcache_remove(node);
    parent->child = clist_delete(parent->child, node);
    node->parent  = NULL;
    node->flags &= ~VFS_NODE_UNLINKING;
    node->flags |= VFS_NODE_DELETE_COMMITTED | VFS_NODE_UNLINKED;
    node->type |= file_delete;
    vfs_dcache_add_negative(parent, node->name);
    mutex_unlock(&vfs_namespace_lock);
    return EOK;
}

/* Detach a node and its children from the namespace for deferred free. */
void vfs_namespace_detach(vfs_node_t node)
{
    if (!node || node == rootdir) return;

    mutex_lock(&vfs_namespace_lock);
    if (node->flags & (VFS_NODE_UNLINKED | VFS_NODE_UNLINKING | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) {
        mutex_unlock(&vfs_namespace_lock);
        return;
    }
    node->flags |= VFS_NODE_UNLINKING;
    mutex_unlock(&vfs_namespace_lock);
    if (!(node->flags & VFS_NODE_EVENT_DELETE)) {
        node->flags |= VFS_NODE_EVENT_DELETE;
        inotify_notify_delete(node);
    }
    vfs_inode_drop_link(node);

    mutex_lock(&vfs_namespace_lock);
    vfs_node_t parent = node->parent;
    if (parent) {
        vfs_dcache_remove(node);
        parent->child = clist_delete(parent->child, node);
    }
    if (parent && (node->flags & VFS_NODE_MANAGED) && node->refcount) {
        parent->refcount++;
        node->flags |= VFS_NODE_PARENT_RETAINED;
    } else {
        node->parent = NULL;
    }
    node->flags |= VFS_NODE_UNLINKED | VFS_NODE_DELETE_COMMITTED | VFS_NODE_UNLINKING;
    node->type |= file_delete;
    if (parent) vfs_dcache_add_negative(parent, node->name);
    mutex_unlock(&vfs_namespace_lock);

    /*
     * Detach children through the same deferred-free path.  A temporary
     * reference keeps each selected child alive after dropping the namespace
     * lock; open descriptors retain their own references independently.
     */
    vfs_free_child(node);

    mutex_lock(&vfs_namespace_lock);
    node->flags &= ~VFS_NODE_UNLINKING;
    int release_now = node->refcount == 0;
    mutex_unlock(&vfs_namespace_lock);
    if (release_now) vfs_close(node);
}

/* Enforce the sticky bit on namespace removals and rename victims. */
static int vfs_sticky_check(vfs_node_t parent, vfs_node_t victim)
{
    process_t *process = process_current();
    if (!process || process->fsuid == 0 || !(parent->mode & 01000)) return EOK;
    return process->fsuid == parent->owner || process->fsuid == victim->owner ? EOK : -EPERM;
}

/* Delete a VFS (Virtual File System) node and clean up associated resources */
int vfs_delete(vfs_node_t node)
{
    int status;

    if (!node || node == rootdir) return -EINVAL;
    if (node->is_mount) return -EBUSY;
    if (vfs_mount_is_readonly(node)) return -EROFS;
    if (node->flags & VFS_NODE_MANAGED) return -EPERM;
    if (node->flags & VFS_NODE_SWAPFILE) return -EBUSY;
    if (vfs_flag_guard(node, 0) != EOK) return -EPERM;
    if (node->parent && vfs_flag_guard(node->parent, 0) != EOK) return -EPERM;
    if (node->parent) {
        /* Removal requires write and search permission on the containing directory. */
        if (vfs_access_check(node->parent, VFS_ACCESS_W | VFS_ACCESS_X) != EOK) return -EACCES;
        status = vfs_sticky_check(node->parent, node);
        if (status != EOK) return status;
    }

    do_update(node);
    mutex_lock(&vfs_namespace_lock);

    /* The directory may have become a mount point since lookup. */
    if (node->is_mount) {
        mutex_unlock(&vfs_namespace_lock);
        return -EBUSY;
    }
    if ((node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) || (node->parent && (node->parent->flags & VFS_NODE_RENAME_BUSY))
        || (node->type & file_delete)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOENT;
    }
    if ((node->type & file_dir) && vfs_directory_has_visible_children(node)) {
        mutex_unlock(&vfs_namespace_lock);
        return -ENOTEMPTY;
    }
    node->flags |= VFS_NODE_UNLINKING;
    mutex_unlock(&vfs_namespace_lock);

    if ((node->flags & VFS_NODE_DELETE_SYNC) && node->parent) {
        /*
         * Flush while the filesystem object still exists.  Once delete()
         * succeeds, the callback may have freed its inode and data blocks.
         */
        if (node->mapping) {
            status = pagecache_writeback(node->mapping, 0, UINT64_MAX, PAGECACHE_WB_SYNC);
            if (status < 0) goto delete_failed;
        }
        status = callbackof(node, del)(node->parent->handle, node);
        if (status < 0) goto delete_failed;
        node->flags |= VFS_NODE_DELETE_COMMITTED;
    }
    if (!(node->flags & VFS_NODE_EVENT_DELETE)) {
        node->flags |= VFS_NODE_EVENT_DELETE;
        inotify_notify_delete(node);
    }
    vfs_inode_drop_link(node);
    if (node->parent) vfs_touch_modify(node->parent);
    mutex_lock(&vfs_namespace_lock);
    node->type |= file_delete;
    if (node->parent) {
        vfs_dcache_remove(node);
        vfs_dcache_add_negative(node->parent, node->name);
    }
    node->flags &= ~VFS_NODE_UNLINKING;
    if (node->parent && !(node->flags & VFS_NODE_PARENT_RETAINED)) {
        node->parent->refcount++;
        node->flags |= VFS_NODE_PARENT_RETAINED;
    }
    bool release_now = node->refcount == 0;
    mutex_unlock(&vfs_namespace_lock);
    if (release_now) return vfs_close(node);
    return EOK;
delete_failed:
    mutex_lock(&vfs_namespace_lock);
    node->flags &= ~VFS_NODE_UNLINKING;
    mutex_unlock(&vfs_namespace_lock);
    return status;
}

/* Rename is a single backend transaction followed by one VFS namespace commit. */
int vfs_rename(vfs_node_t node, vfs_node_t new_parent, const char *new_name_arg, uint32_t flags)
{
    int        status   = EOK;
    char      *old_name = NULL, *new_name = NULL;
    clist_t    new_link   = NULL;
    vfs_node_t old_parent = NULL, target = NULL;
    bool       target_retained = false;

    if (!node || !new_parent || !new_name_arg || !new_name_arg[0] || strchr(new_name_arg, '/') || streq(new_name_arg, ".") || streq(new_name_arg, "..")) return -EINVAL;
    if (flags & ~VFS_RENAME_NOREPLACE) return -EINVAL;
    if (strlen(new_name_arg) > VFS_NAME_MAX) return -ENAMETOOLONG;
    if (!(new_parent->type & file_dir)) return -ENOTDIR;
    if (!node->parent) return -EINVAL;
    if (node->is_mount || (node->flags & VFS_NODE_SWAPFILE)) return -EBUSY;
    if (node->fsid != new_parent->fsid || node->root != new_parent->root) return -EXDEV;
    if (vfs_mount_is_readonly(node) || vfs_mount_is_readonly(new_parent)) return -EROFS;
    if (callbackof(node, rename) == vfs_empty_callback.rename) return -EOPNOTSUPP;
    if (vfs_flag_guard(node, 0) != EOK || vfs_flag_guard(new_parent, 1) != EOK) return -EPERM;
    if (node->parent && vfs_flag_guard(node->parent, 0) != EOK) return -EPERM;
    if (new_parent == node->parent && (vfs_node_fileflags(new_parent) & FS_APPEND_FL)) return -EPERM;

    mutex_lock(&vfs_rename_serial_lock);
    old_parent = node->parent;
    if (!old_parent) {
        status = -ENOENT;
        goto out;
    }
    if (vfs_access_check(old_parent, VFS_ACCESS_W | VFS_ACCESS_X) != EOK || vfs_access_check(new_parent, VFS_ACCESS_W | VFS_ACCESS_X) != EOK) {
        status = -EACCES;
        goto out;
    }

    status = vfs_sticky_check(old_parent, node);
    if (status != EOK) goto out;

    old_name = strdup(node->name);
    new_name = strdup(new_name_arg);
    if (!old_name || !new_name) {
        status = -ENOMEM;
        goto out;
    }
    if (old_parent != new_parent) {
        new_link = clist_alloc(node);
        if (!new_link) {
            status = -ENOMEM;
            goto out;
        }
    }

    mutex_lock(&vfs_namespace_lock);
    if (node->parent != old_parent || (node->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) || (node->type & file_delete)
        || (old_parent->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) || (old_parent->type & file_delete)
        || (new_parent->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY)) || (new_parent->type & file_delete)) {
        status = -EBUSY;
        goto unlock_error;
    }
    if (node->is_mount || node->root != new_parent->root) {
        status = node->is_mount ? -EBUSY : -EXDEV;
        goto unlock_error;
    }
    if (old_parent == new_parent && streq(node->name, new_name_arg)) {
        mutex_unlock(&vfs_namespace_lock);
        status = EOK;
        goto out;
    }
    for (vfs_node_t ancestor = new_parent; ancestor; ancestor = ancestor->parent) {
        if (ancestor == node) {
            status = -EINVAL;
            goto unlock_error;
        }
        if (ancestor == ancestor->parent) break;
    }

    target = vfs_child_find_reserved(new_parent, new_name_arg);
    if (target == node) {
        mutex_unlock(&vfs_namespace_lock);
        status = EOK;
        goto out;
    }
    if (target) {
        if (flags & VFS_RENAME_NOREPLACE) {
            status = -EEXIST;
            goto unlock_error;
        }
        if (vfs_flag_guard(target, 0) != EOK || (vfs_node_fileflags(new_parent) & FS_APPEND_FL)) {
            status = -EPERM;
            goto unlock_error;
        }
        if (target->is_mount || (target->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING | VFS_NODE_UNLINKED | VFS_NODE_FINALIZING | VFS_NODE_RENAME_BUSY))) {
            status = -EBUSY;
            goto unlock_error;
        }
        bool same_inode = target->handle == node->handle || (target->fsid == node->fsid && target->inode && target->inode == node->inode);
        if (same_inode) {
            mutex_unlock(&vfs_namespace_lock);
            status = EOK;
            goto out;
        }
        bool source_is_dir = (node->type & file_dir) != 0;
        bool target_is_dir = (target->type & file_dir) != 0;
        if (source_is_dir && !target_is_dir) {
            status = -ENOTDIR;
        } else if (!source_is_dir && target_is_dir) {
            status = -EISDIR;
        } else if (target_is_dir && vfs_directory_has_visible_children(target)) {
            status = -ENOTEMPTY;
        } else if (target->flags & VFS_NODE_SWAPFILE) {
            status = -EBUSY;
        } else {
            status = vfs_sticky_check(new_parent, target);
        }
        if (status != EOK) goto unlock_error;
        if (target->refcount == UINT32_MAX) {
            status = -EOVERFLOW;
            goto unlock_error;
        }
        target->refcount++;
        target_retained = true;
        target->flags |= VFS_NODE_INITIALIZING;
    }
    node->flags |= VFS_NODE_INITIALIZING;
    old_parent->flags |= VFS_NODE_RENAME_BUSY;
    new_parent->flags |= VFS_NODE_RENAME_BUSY;
    mutex_unlock(&vfs_namespace_lock);

    vfs_rename_context_t context = {
        .old_parent = old_parent,
        .source     = node,
        .new_parent = new_parent,
        .target     = target,
        .new_name   = new_name,
        .flags      = flags,
    };
    status = callbackof(node, rename)(&context);
    if (status != EOK) {
        mutex_lock(&vfs_namespace_lock);
        node->flags &= ~VFS_NODE_INITIALIZING;
        old_parent->flags &= ~VFS_NODE_RENAME_BUSY;
        new_parent->flags &= ~VFS_NODE_RENAME_BUSY;
        if (target) target->flags &= ~VFS_NODE_INITIALIZING;
        mutex_unlock(&vfs_namespace_lock);
        goto out;
    }

    if (target && !(target->flags & VFS_NODE_EVENT_DELETE)) {
        target->flags |= VFS_NODE_EVENT_DELETE;
        inotify_notify_delete(target);
    }
    if (target) vfs_inode_drop_link(target);
    mutex_lock(&vfs_namespace_lock);
    if (target) {
        vfs_dcache_remove(target);
        new_parent->child = clist_delete(new_parent->child, target);
        target->parent    = NULL;
        target->type |= file_delete;
        target->flags &= ~VFS_NODE_INITIALIZING;
        target->flags |= VFS_NODE_DELETE_COMMITTED | VFS_NODE_UNLINKED;
    }
    vfs_dcache_remove(node);
    if (old_parent != new_parent) {
        old_parent->child = clist_delete(old_parent->child, node);
        new_link->next    = new_parent->child;
        if (new_parent->child) new_parent->child->prev = new_link;
        new_parent->child = new_link;
        new_link          = NULL;
        node->parent      = new_parent;
    }
    free(node->name);
    node->name = new_name;
    new_name   = NULL;
    vfs_dcache_add_negative(old_parent, old_name);
    vfs_dcache_invalidate(new_parent, node->name);
    vfs_dcache_add(node);
    node->flags &= ~VFS_NODE_INITIALIZING;
    old_parent->flags &= ~VFS_NODE_RENAME_BUSY;
    new_parent->flags &= ~VFS_NODE_RENAME_BUSY;
    old_parent->visited = 0;
    new_parent->visited = 0;
    vfs_touch_change(node);
    vfs_touch_modify(old_parent);
    if (new_parent != old_parent) vfs_touch_modify(new_parent);
    mutex_unlock(&vfs_namespace_lock);

    mutex_unlock(&vfs_rename_serial_lock);
    inotify_notify_move(node, old_parent, old_name, node->name);
    if (target) vfs_close(target);
    free(old_name);
    return EOK;
unlock_error:
    mutex_unlock(&vfs_namespace_lock);
out:
    mutex_unlock(&vfs_rename_serial_lock);
    if (target_retained && (target->flags & VFS_NODE_INITIALIZING)) {
        mutex_lock(&vfs_namespace_lock);
        target->flags &= ~VFS_NODE_INITIALIZING;
        mutex_unlock(&vfs_namespace_lock);
    }
    if (target_retained) vfs_close(target);
    free(new_link);
    free(new_name);
    free(old_name);
    return status;
}

/* Send control commands to a device or file */
int vfs_ioctl(vfs_node_t device, size_t options, void *arg)
{
    if (!device) return -EINVAL;
    do_update(device);

    if (device->type & file_dir) return -EISDIR;
    return callbackof(device, ioctl)(device->handle, options, arg);
}

/* Listen for actionable events on one or more file descriptors */
int vfs_poll(vfs_node_t node, size_t event)
{
    do_update(node);
    if (node->type & file_dir) return -EISDIR;
    return callbackof(node, poll)(node->handle, event);
}

/* Free all child nodes of a VFS node */
void vfs_free_child(vfs_node_t vfs)
{
    if (!vfs) return;
    for (;;) {
        mutex_lock(&vfs_namespace_lock);
        while (vfs->child && !vfs->child->data) vfs->child = clist_delete_node(vfs->child, vfs->child);
        vfs_node_t child = vfs->child ? vfs->child->data : NULL;
        if (child) child->refcount++;
        mutex_unlock(&vfs_namespace_lock);
        if (!child) break;
        vfs_namespace_detach(child);
        vfs_close(child);
    }
}

/* Free the memory associated with a vfs node */
void vfs_free(vfs_node_t vfs)
{
    if (!vfs) return;

    vfs_dcache_invalidate_parent(vfs);
    vfs_dcache_remove(vfs);
    if (vfs->child) vfs_free_child(vfs);
    if (vfs->linkto) {
        vfs_close(vfs->linkto);
        vfs->linkto = 0;
    }
    if (vfs->handle) {
        vfs_pagecache_destroy(vfs);
        callbackof(vfs, close)(vfs->handle);
        callbackof(vfs, free)(vfs->handle);
        vfs->handle = 0;
    }
    free(vfs->linkname);
    free(vfs->covered);
    free(vfs->name);
    vfs_icache_unbind(vfs);
    free(vfs);
}

/* Initialize the virtual file system */
void init_vfs(void)
{
    for (size_t i = 0; i < sizeof(struct vfs_callback) / sizeof(void *); i++) ((void **)&vfs_empty_callback)[i] = empty_func;
    mutex_init(&vfs_namespace_lock);
    mutex_init(&vfs_rename_serial_lock);
    vfs_dcache_init();
    vfs_icache_init();
    pagecache_allocator_t allocator = {.alloc = vfs_page_alloc, .free = vfs_page_free};
    size_t                max_pages = frame_allocator.origin_frames / 2;
    if (max_pages < 256) max_pages = 256;
    (void)pagecache_init(&allocator, max_pages);
    rootdir = vfs_node_alloc(0, "/");
    if (!rootdir) panic("vfs: Cannot allocate the root directory node.");
    rootdir->type = file_dir;
    (void)vfs_icache_bind(rootdir);
    plogk("vfs: Initial root directory of the virtual file system: '/'\n");
}
