/*
 *
 *      namespace.c
 *      Persistent devtmpfs directory tree and per-mount VFS views.
 *
 *      2026/12/20 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <fs/devtmpfs/devtmpfs.h>
#include <fs/tmpfs/tmpfs.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <sync/mutex.h>

/* Directory entries own inodes independently of the VFS nodes created for each mount. */
typedef struct devfs_entry {
        struct devfs_entry *next;
        devfs_inode_t      *inode;
        char                name[];
} devfs_entry_t;

struct devfs_inode {
        tmpfs_file_t   file; // tmpfs I/O callbacks operate on this first member.
        devfs_entry_t *children;
        devfs_inode_t *parent;
        uint64_t       ino, blksz;
        dev_t          dev, rdev;
        uint32_t       owner, group;
        uint16_t       mode;
        unsigned       generation;
        char           target[];
};

static mutex_t        tree_lock;
static devfs_inode_t *device_root;
static uint64_t       next_ino = 1;
static int            devtmpfs_id;

/* Allocate one persistent inode with a reference for its directory entry. */
static devfs_inode_t *new_inode(uint16_t type, uint16_t mode, const char *target)
{
    size_t         length = target ? strlen(target) : 0;
    devfs_inode_t *inode  = calloc(1, sizeof(*inode) + length + 1);
    if (!inode) return NULL;
    inode->file.type = TMPFS_REGULAR;
    if (type & file_dir) inode->file.type = TMPFS_DIR;
    if (target) {
        inode->file.type = TMPFS_SYMLINK;
        memcpy(inode->target, target, length + 1);
        inode->file.size = length;
    }
    inode->file.node_type       = type;
    inode->file.reference_count = 1;
    inode->file.link_count      = 1;
    inode->ino                  = next_ino++;
    inode->blksz                = 4096;
    inode->mode                 = mode;
    inode->generation           = 1;
    return inode;
}

/* A mounted view and an open driver registration each pin their own inode. */
static void retain_inode(devfs_inode_t *inode)
{
    spin_lock(&inode->file.link_lock);
    inode->file.reference_count++;
    spin_unlock(&inode->file.link_lock);
}

/* Return the pointer to a directory link so removal needs no second search. */
static devfs_entry_t **find_entry(devfs_inode_t *dir, const char *name)
{
    devfs_entry_t **slot = &dir->children;
    while (*slot && !streq((*slot)->name, name)) slot = &(*slot)->next;
    return slot;
}

/* Insert a new name under the tree lock. */
static int add_entry(devfs_inode_t *dir, const char *name, devfs_inode_t *inode)
{
    if (!dir->file.link_count) return -ENOENT;
    if (*find_entry(dir, name)) return -EEXIST;
    devfs_entry_t *entry = malloc(sizeof(*entry) + strlen(name) + 1);
    if (!entry) return -ENOMEM;
    strcpy(entry->name, name);
    entry->inode  = inode;
    entry->next   = dir->children;
    dir->children = entry;
    if (inode->file.type == TMPFS_DIR) inode->parent = dir;
    dir->generation++;
    return EOK;
}

/* Release the directory's reference. Open files and other views stay valid. */
static void remove_entry(devfs_inode_t *dir, devfs_entry_t **slot)
{
    devfs_entry_t *entry = *slot;
    *slot                = entry->next;
    dir->generation++;
    entry->inode->file.link_count--;
    if (entry->inode->file.type == TMPFS_DIR) entry->inode->parent = NULL;
    tmpfs_free(entry->inode);
    free(entry);
}

/* Copy shared inode metadata without changing mount-local flags or paths. */
static void load_inode(vfs_node_t node, devfs_inode_t *inode)
{
    node->inode = inode->ino;
    node->owner = inode->owner;
    node->group = inode->group;
    node->mode = node->permissions = inode->mode;
    node->type                     = inode->file.node_type | (node->type & file_delete);
    node->dev                      = inode->dev;
    node->rdev                     = inode->rdev;
    node->blksz                    = inode->blksz;
    node->nlink                    = inode->file.link_count;
    spin_lock(&inode->file.data_lock);
    node->size = inode->file.size;
    spin_unlock(&inode->file.data_lock);
}

/* Bypass per-mount page caches so writes are immediately visible to all views. */
static void attach_inode(vfs_node_t node, devfs_inode_t *inode)
{
    retain_inode(inode);
    node->handle = inode;
    node->flags |= VFS_NODE_DELETE_SYNC | VFS_NODE_NOCACHE;
    load_inode(node, inode);
}

/* Resolve the driver's conventional /dev prefix inside the private tree only. */
static devfs_inode_t *driver_parent(char *path, char **leaf, bool create)
{
    if (!device_root || strncmp(path, "/dev/", 5) != 0) return NULL;
    devfs_inode_t *dir  = device_root;
    char          *name = path + 5;
    for (;;) {
        char *slash = strchr(name, '/');
        if (slash) *slash = 0;
        if (!*name || streq(name, ".") || streq(name, "..")) return NULL;
        if (!slash) {
            *leaf = name;
            return dir;
        }
        devfs_entry_t *entry = *find_entry(dir, name);
        devfs_inode_t *child = entry ? entry->inode : NULL;
        if (!child && create) {
            child = new_inode(file_dir, 0755, NULL);
            if (!child || add_entry(dir, name, child)) {
                tmpfs_free(child);
                return NULL;
            }
        }
        if (!child || child->file.type != TMPFS_DIR) return NULL;
        dir  = child;
        name = slash + 1;
    }
}

/* Publish a driver node before, during or after userspace mounts the tree. */
int devtmpfs_publish(const char *path, dev_t dev, dev_t rdev, uint16_t type, const vfs_device_ops_t *ops, devfs_inode_t **out)
{
    char *copy = strdup(path), *name;
    if (!copy) return -ENOMEM;
    mutex_lock(&tree_lock);
    devfs_inode_t *dir    = driver_parent(copy, &name, true);
    devfs_inode_t *inode  = dir ? new_inode(type, 0666, NULL) : NULL;
    int            status = -EINVAL;
    if (dir) status = inode ? add_entry(dir, name, inode) : -ENOMEM;
    if (!status) {
        inode->dev         = dev;
        inode->rdev        = rdev;
        inode->blksz       = 1;
        inode->file.device = *ops;
        retain_inode(inode);
        *out = inode;
    } else {
        tmpfs_free(inode);
    }
    mutex_unlock(&tree_lock);
    free(copy);
    return status;
}

/* Never remove a replacement installed by userspace at the same path. */
void devtmpfs_withdraw(const char *path, devfs_inode_t *inode)
{
    char copy[256], *name;
    if (!path || strlen(path) >= sizeof(copy)) return;
    strcpy(copy, path);
    mutex_lock(&tree_lock);
    __atomic_store_n(&inode->file.device_removed, true, __ATOMIC_RELEASE);
    devfs_inode_t *dir = driver_parent(copy, &name, false);
    if (dir) {
        devfs_entry_t **slot = find_entry(dir, name);
        if (*slot && (*slot)->inode == inode) remove_entry(dir, slot);
    }
    mutex_unlock(&tree_lock);
    tmpfs_free(inode);
}

/* Return an anonymous device reference, independent of every public mount. */
vfs_node_t devtmpfs_open_registered(const char *path)
{
    if (!path || !device_root) return NULL;
    char *copy = strdup(path), *name;
    if (!copy) return NULL;
    mutex_lock(&tree_lock);
    devfs_inode_t *dir   = driver_parent(copy, &name, false);
    devfs_entry_t *entry = dir ? *find_entry(dir, name) : NULL;
    vfs_node_t     node  = entry ? vfs_node_alloc(NULL, name) : NULL;
    if (node) {
        node->fsid     = devtmpfs_id;
        node->refcount = 1;
        attach_inode(node, entry->inode);
    }
    mutex_unlock(&tree_lock);
    free(copy);
    return node;
}

/* Persist chmod, chown and device geometry outside the lifetime of a view. */
int devtmpfs_setattr(vfs_node_t node)
{
    if (!node || node->fsid != devtmpfs_id || !node->handle) return EOK;
    devfs_inode_t *inode = node->handle;
    mutex_lock(&tree_lock);
    inode->owner = node->owner;
    inode->group = node->group;
    inode->mode  = node->mode;
    inode->dev   = node->dev;
    inode->rdev  = node->rdev;
    inode->blksz = node->blksz;
    if (node->rdev) {
        spin_lock(&inode->file.data_lock);
        inode->file.size = node->size;
        spin_unlock(&inode->file.data_lock);
    }
    mutex_unlock(&tree_lock);
    return EOK;
}

/* Drivers may set permissions before any device mount exists. */
void devtmpfs_set_mode(const char *path, uint16_t mode)
{
    vfs_node_t node = devtmpfs_open_registered(path);
    if (!node) return;
    node->mode = mode;
    devtmpfs_setattr(node);
    vfs_close(node);
}

/* Refresh metadata for paths reached through a different mount. */
static int devfs_stat(void *handle, vfs_node_t node)
{
    if (!handle) return -EINVAL;
    mutex_lock(&tree_lock);
    load_inode(node, handle);
    mutex_unlock(&tree_lock);
    return EOK;
}

/* Synchronize a mount-local directory only after its shared entries change. */
static int devfs_refresh(vfs_node_t dir)
{
    devfs_inode_t *inode = dir->handle;
    if (!inode) return -EINVAL;
    mutex_lock(&tree_lock);
    if ((unsigned)dir->visited == inode->generation) {
        mutex_unlock(&tree_lock);
        return EOK;
    }
    int  status = EOK;
    bool retry  = false;
    for (clist_t it = dir->child, next; it; it = next) {
        next             = it->next;
        vfs_node_t child = it->data;
        if (!child || (child->type & file_delete)) continue;
        if (child->flags & (VFS_NODE_INITIALIZING | VFS_NODE_UNLINKING)) {
            retry = true;
            continue;
        }
        if (child->is_mount) continue;
        devfs_entry_t *entry = *find_entry(inode, child->name);
        if ((!entry || child->handle != entry->inode) && !vfs_drop_cached_child(child)) retry = true;
    }
    for (devfs_entry_t *entry = inode->children; entry; entry = entry->next) {
        vfs_node_t child = vfs_do_search(dir, entry->name);
        if (child) continue;
        if (retry) {
            bool reserved = false;
            for (clist_t it = dir->child; it; it = it->next) {
                vfs_node_t n = it->data;
                if (n && !(n->type & file_delete) && streq(n->name, entry->name)) reserved = true;
            }
            if (reserved) continue;
        }
        devfs_inode_t *item   = entry->inode;
        char          *target = item->file.type == TMPFS_SYMLINK ? strdup(item->target) : NULL;
        if (item->file.type == TMPFS_SYMLINK && !target) {
            status = -ENOMEM;
            break;
        }
        child = vfs_node_alloc(dir, entry->name);
        if (!child) {
            free(target);
            status = -ENOMEM;
            break;
        }
        child->linkname = target;
        attach_inode(child, item);
    }
    if (!status && !retry) dir->visited = (int)inode->generation;
    mutex_unlock(&tree_lock);
    return status;
}

/* Mounts pin the shared root, not the individual driver registrations. */
static int devfs_mount(const char *source, vfs_node_t node)
{
    (void)source;
    mutex_lock(&tree_lock);
    attach_inode(node, device_root);
    mutex_unlock(&tree_lock);
    return EOK;
}

/* Drop only the view's root reference. */
static void devfs_unmount(void *handle)
{
    tmpfs_free(handle);
}

/* Publish a userspace-created inode in the persistent namespace. */
static int devfs_create(void *parent, const char *name, vfs_node_t node, const char *target)
{
    mutex_lock(&tree_lock);
    devfs_inode_t *inode  = new_inode(node->type, node->mode, target);
    int            status = inode ? add_entry(parent, name, inode) : -ENOMEM;
    if (!status) {
        inode->owner = node->owner;
        inode->group = node->group;
        attach_inode(node, inode);
    } else
        tmpfs_free(inode);
    mutex_unlock(&tree_lock);
    return status;
}

/* Directories and ordinary files use the type selected by the VFS. */
static int devfs_make(void *parent, const char *name, vfs_node_t node)
{
    return devfs_create(parent, name, node, NULL);
}

/* Keep a private copy of the link target after the originating view goes away. */
static int devfs_symlink(void *parent, const char *target, vfs_node_t node)
{
    return devfs_create(parent, node->name, node, target);
}

/* A hard link owns one more reference to the same persistent inode. */
static int devfs_link(void *parent, const char *path, vfs_node_t node)
{
    vfs_node_t source = vfs_open_nofollow(path);
    if (!source) return -ENOENT;
    if (source->root != node->root || source->fsid != devtmpfs_id || !source->handle || (source->type & file_dir)) {
        vfs_close(source);
        return -EXDEV;
    }
    mutex_lock(&tree_lock);

    devfs_inode_t *inode = source->handle;
    if (source->linkname) {
        node->linkname = strdup(source->linkname);
        if (!node->linkname) {
            mutex_unlock(&tree_lock);
            vfs_close(source);
            return -ENOMEM;
        }
    }

    int status = inode->file.link_count ? add_entry(parent, node->name, inode) : -ENOENT;
    if (!status) {
        retain_inode(inode);
        inode->file.link_count++;
        attach_inode(node, inode);
    }

    mutex_unlock(&tree_lock);
    vfs_close(source);
    return status;
}

/* Refuse to remove an entry replaced through another view. */
static int devfs_delete(void *parent, vfs_node_t node)
{
    devfs_inode_t *dir = parent;
    mutex_lock(&tree_lock);
    devfs_entry_t **slot   = find_entry(dir, node->name);
    int             status = -ENOENT;
    if (*slot && (*slot)->inode == node->handle) {
        status = (*slot)->inode->children ? -ENOTEMPTY : EOK;
        if (!status) remove_entry(dir, slot);
    }
    mutex_unlock(&tree_lock);
    return status;
}

/* Commit a rename in the shared tree before the VFS publishes the local name. */
static int devfs_rename(const vfs_rename_context_t *ctx)
{
    devfs_inode_t *from = ctx->old_parent->handle, *to = ctx->new_parent->handle;
    devfs_inode_t *inode = ctx->source->handle;
    if (!from || !to || !inode) return -EINVAL;
    int status = -EAGAIN;
    mutex_lock(&tree_lock);
    devfs_entry_t **src    = find_entry(from, ctx->source->name);
    devfs_entry_t  *victim = *find_entry(to, ctx->new_name);

    if (!*src || (*src)->inode != inode || !to->file.link_count) goto out;
    if (ctx->target) {
        if (!victim || !victim->inode || victim->inode != ctx->target->handle) goto out;
    } else if (victim)
        goto out;
    if (victim && victim->inode->children) {
        status = -ENOTEMPTY;
        goto out;
    }
    for (devfs_inode_t *p = to; p; p = p->parent) {
        if (p == inode) {
            status = -EINVAL;
            goto out;
        }
    }

    devfs_entry_t *entry = malloc(sizeof(*entry) + strlen(ctx->new_name) + 1);
    if (!entry) {
        status = -ENOMEM;
        goto out;
    }

    strcpy(entry->name, ctx->new_name);
    entry->inode       = inode;
    devfs_entry_t *old = *src;
    *src               = old->next;
    free(old);

    if (victim) remove_entry(to, find_entry(to, ctx->new_name));
    entry->next  = to->children;
    to->children = entry;

    if (inode->file.type == TMPFS_DIR) inode->parent = to;
    from->generation++;
    to->generation++;
    status = EOK;
out:
    mutex_unlock(&tree_lock);
    return status;
}

/* Register the persistent device namespace without mounting it. */
void devtmpfs_regist(void)
{
    mutex_init(&tree_lock);
    device_root = new_inode(file_dir, 0755, NULL);
    if (!device_root) {
        plogk("devtmpfs: Register error (%d)\n", -ENOMEM);
        return;
    }

    struct vfs_callback ops = {
        .mount       = devfs_mount,
        .unmount     = devfs_unmount,
        .mkdir       = devfs_make,
        .mkfile      = devfs_make,
        .symlink     = devfs_symlink,
        .link        = devfs_link,
        .stat        = devfs_stat,
        .del         = devfs_delete,
        .rename      = devfs_rename,
        .refresh_dir = devfs_refresh,
        .setattr     = devtmpfs_setattr,
    };
    tmpfs_init_file_ops(&ops);

    devtmpfs_id = vfs_regist_fs_flags("devtmpfs", &ops, VFS_FS_NODEV | VFS_FS_DEVICE_NODES | VFS_FS_FIFO | VFS_FS_TMPFS_HANDLES);
    if (devtmpfs_id & ERRNO_MASK) {
        tmpfs_free(device_root);
        device_root = NULL;
        plogk("devtmpfs: Register error (%d)\n", devtmpfs_id);
    } else {
        plogk("devtmpfs: Filesystem registered (fsid=%d)\n", devtmpfs_id);
    }
}
