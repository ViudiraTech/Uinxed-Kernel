/*
 *
 *      vfs.h
 *      Virtual file system header file
 *
 *      2025/11/2 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_VFS_H_
#define INCLUDE_VFS_H_

#include <kernel/kdev_t.h>
#include <libs/list/circular_list.h>
#include <libs/std/stdbool.h>
#include <libs/std/stdint.h>
#include <sync/spin_lock.h>

#define callbackof(node, _name_) (fs_callbacks[(node)->fsid]->_name_)

/* Filesystem-owned metadata children do not make a directory non-empty. */
#define VFS_NODE_VIRTUAL          (1ULL << 63)
#define VFS_NODE_DELETE_COMMITTED (1ULL << 62)
#define VFS_NODE_DELETE_SYNC      (1ULL << 61)
#define VFS_NODE_UNLINKED         (1ULL << 60)
#define VFS_NODE_FINALIZING       (1ULL << 59)
#define VFS_NODE_UNLINKING        (1ULL << 58)
#define VFS_NODE_INITIALIZING     (1ULL << 57)
#define VFS_NODE_NOCACHE          (1ULL << 56)
#define VFS_NODE_EVENT_DELETE     (1ULL << 55)
#define VFS_NODE_SWAPFILE         (1ULL << 54)
#define VFS_NODE_PARENT_RETAINED  (1ULL << 53)
#define VFS_NODE_RENAME_BUSY      (1ULL << 52)
#define VFS_NODE_MANAGED          (1ULL << 51)
#define VFS_NODE_REMOUNTING       (1ULL << 50)

/* Persistent attributes use the low four bits of the mount syscall flags. */
#define MOUNT_FLAG_RDONLY (1ULL << 0)
#define MOUNT_FLAG_NOSUID (1ULL << 1)
#define MOUNT_FLAG_NODEV  (1ULL << 2)
#define MOUNT_FLAG_NOEXEC (1ULL << 3)
#define MOUNT_FLAG_MASK   (MOUNT_FLAG_RDONLY | MOUNT_FLAG_NOSUID | MOUNT_FLAG_NODEV | MOUNT_FLAG_NOEXEC)

/* Operation flags are consumed by the VFS and never stored as node flags. */
#define MS_REMOUNT          (1ULL << 5)
#define MS_BIND             (1ULL << 12)
#define MS_MOVE             (1ULL << 13)
#define MS_PROPAGATION_MASK (15ULL << 17)

#define MNT_FORCE  1ULL
#define MNT_DETACH 2ULL
#define MNT_EXPIRE 4ULL

#define VFS_RENAME_NOREPLACE (1U << 0)

/* A single pathname component holds at most 255 bytes. */
#define VFS_NAME_MAX 255

#define VFS_ACCESS_R 4
#define VFS_ACCESS_W 2
#define VFS_ACCESS_X 1

/* Allocated 512-byte block count not reported by the filesystem. */
#define VFS_BLOCKS_UNKNOWN UINT64_MAX

#define VFS_SET_TIME_ATIME    (1U << 0)
#define VFS_SET_TIME_MTIME    (1U << 1)
#define VFS_SET_TIME_EXPLICIT (1U << 2)

/* Filesystem attribute ioctls (Linux ABI) */
#define FS_IOC_GETFLAGS 0x80086601UL
#define FS_IOC_SETFLAGS 0x40086602UL

#define FS_SYNC_FL      0x00000008U
#define FS_IMMUTABLE_FL 0x00000010U
#define FS_APPEND_FL    0x00000020U
#define FS_NODUMP_FL    0x00000040U
#define FS_NOATIME_FL   0x00000080U

typedef struct vfs_node             *vfs_node_t;
typedef struct vfs_inode             vfs_inode_t;
typedef struct pagecache_mapping     pagecache_mapping_t;
typedef struct vfs_poll_subscription vfs_poll_subscription_t;
struct process;

/*
 * A rename is one filesystem operation, not a delete followed by a move.
 * Supplying both parents and the optional victim lets the backend commit or
 * reject the complete namespace change without destroying the destination on
 * failure.
 */
typedef struct vfs_rename_context {
        vfs_node_t  old_parent;
        vfs_node_t  source;
        vfs_node_t  new_parent;
        vfs_node_t  target;
        const char *new_name;
        uint32_t    flags;
} vfs_rename_context_t;

typedef void (*vfs_poll_notify_t)(vfs_poll_subscription_t *subscription, uint32_t events);

struct vfs_poll_subscription {
        vfs_poll_subscription_t *next;
        vfs_poll_notify_t        notify;
        void                    *context;
        uint32_t                 events;
        bool                     subscribed;
};

typedef struct vfs_poll_source {
        spinlock_t               lock;
        vfs_poll_subscription_t *subscribers;
        bool                     closed;
} vfs_poll_source_t;

struct vm_area; // forward declaration for vfs_file_mmap_t

typedef struct vfs_dirent {
        char     name[VFS_NAME_MAX + 1];
        uint16_t type;
        uint64_t size;
        uint64_t inode;
} vfs_dirent_t;

/* Return false when the caller's output buffer is full. */
typedef bool (*vfs_readdir_emit_t)(const vfs_dirent_t *entry, size_t next_index, void *context);

typedef struct vfs_dir {
        vfs_node_t   node;
        size_t       index;
        vfs_dirent_t entry;
} *vfs_dir_t;

typedef struct vfs_statfs_info {
        uint64_t block_size;   // Size in bytes of one allocation unit
        uint64_t total_blocks; // Total allocation units in the filesystem
        uint64_t free_blocks;  // Free allocation units
        uint64_t total_files;
        uint64_t free_files;
        uint32_t magic; // Per-volume f_type override, zero uses the registered default
} vfs_statfs_info_t;

typedef int (*vfs_mount_t)(const char *src, vfs_node_t node);
typedef void (*vfs_umount_t)(void *root);
typedef void (*vfs_open_t)(void *parent, const char *name, vfs_node_t node);
typedef void (*vfs_close_t)(void *current);
typedef int (*vfs_resize_t)(void *current, uint64_t size);
typedef int (*vfs_sync_t)(void *current, int data_only);
typedef int (*vfs_chmod_t)(vfs_node_t node, uint16_t mode);
typedef size_t (*vfs_write_t)(void *file, const void *addr, size_t offset, size_t size);
typedef size_t (*vfs_read_t)(void *file, void *addr, size_t offset, size_t size);
typedef size_t (*vfs_readlink_t)(vfs_node_t node, void *addr, size_t offset, size_t size);
typedef int (*vfs_stat_t)(void *file, vfs_node_t node);
typedef int (*vfs_mk_t)(void *parent, const char *name, vfs_node_t node);
typedef int (*vfs_del_t)(void *parent, vfs_node_t node);
typedef int (*vfs_rename_t)(const vfs_rename_context_t *context);
typedef int (*vfs_ioctl_t)(void *file, size_t req, void *arg);
typedef vfs_node_t (*vfs_dup_t)(vfs_node_t node);
typedef int (*vfs_poll_t)(void *file, size_t events);
typedef int (*vfs_free_t)(void *handle);
typedef void *(*vfs_mmap_t)(void *file, size_t offset, size_t size, int flags);
typedef void *(*vfs_file_mmap_t)(vfs_node_t node, void *private_data, size_t offset, size_t size, int flags, struct vm_area *vma);
typedef int (*vfs_file_open_t)(vfs_node_t node, uint64_t flags, void **private_data);
typedef void (*vfs_file_release_t)(vfs_node_t node, void *private_data);
typedef void (*vfs_file_descriptor_close_t)(vfs_node_t node, void *private_data);
typedef int64_t (*vfs_file_read_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size);
typedef int64_t (*vfs_file_write_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size);
typedef int64_t (*vfs_file_read_user_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);
typedef int64_t (*vfs_file_write_user_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);
typedef int (*vfs_file_ioctl_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, size_t req, void *arg);
typedef int (*vfs_file_poll_cb_t)(vfs_node_t node, void *private_data, uint64_t flags, size_t events);
typedef vfs_poll_source_t *(*vfs_file_poll_source_cb_t)(vfs_node_t node, void *private_data);
typedef int (*vfs_statfs_t)(vfs_node_t node, vfs_statfs_info_t *info);
typedef uint64_t (*vfs_name_hash_t)(vfs_node_t parent, const char *name);
typedef int (*vfs_name_compare_t)(vfs_node_t parent, const char *a, const char *b);
typedef int (*vfs_mount_options_t)(vfs_node_t node, const char *src, const char *options, bool remount);
typedef int (*vfs_refresh_dir_t)(vfs_node_t node);
typedef int (*vfs_setattr_t)(vfs_node_t node);
typedef void (*vfs_show_options_t)(vfs_node_t node, char *buf, size_t size);
typedef int64_t (*vfs_getxattr_t)(vfs_node_t node, const char *name, void *value, size_t size);
typedef int64_t (*vfs_listxattr_t)(vfs_node_t node, char *list, size_t size);
typedef int (*vfs_setxattr_t)(vfs_node_t node, const char *name, const void *value, size_t size, int flags);
typedef int (*vfs_removexattr_t)(vfs_node_t node, const char *name);
typedef int (*vfs_getflags_t)(vfs_node_t node, uint32_t *flags);
typedef int (*vfs_setflags_t)(vfs_node_t node, uint32_t flags);

enum {
    file_none     = 0x1UL,    // No information retrieved
    file_dir      = 0x2UL,    // Folder
    file_block    = 0x4UL,    // Block device, such as hard drive
    file_stream   = 0x8UL,    // Streaming device, such as terminal
    file_symlink  = 0x10UL,   // Symbolic link
    file_fbdev    = 0x20UL,   // Framebuffer device
    file_keyboard = 0x40UL,   // Keyboard device
    file_mouse    = 0x80UL,   // Mouse device
    file_pipe     = 0x100UL,  // Pipe device
    file_socket   = 0x200UL,  // Socket device
    file_epoll    = 0x400UL,  // Epoll device
    file_ptmx     = 0x800UL,  // ptmx device
    file_pts      = 0x1000UL, // pts device
    file_proxy    = 0x2000UL, // Proxy node
    file_delete   = 0x4000UL, // Delete marker (only used during deletion)
    file_audio    = 0x8000UL, // Audio device
};

enum {
    VFS_FS_NODEV         = 1U << 0, // filesystem has no block-device backing
    VFS_FS_DEVICE_NODES  = 1U << 1, // filesystem can host device nodes
    VFS_FS_READONLY      = 1U << 2, // filesystem only supports read-only mounts
    VFS_FS_FIFO          = 1U << 3, // filesystem can host named FIFOs
    VFS_FS_CASEFOLD      = 1U << 4, // names compare case-insensitively
    VFS_FS_TMPFS_HANDLES = 1U << 5, // node handles are tmpfs_file_t objects
};

typedef struct vfs_callback {
        vfs_mount_t                 mount;                 // Mount the file system
        vfs_umount_t                unmount;               // Unmount the file system (virtual file systems do not support unmounting)
        vfs_open_t                  open;                  // Open a file handle
        vfs_close_t                 close;                 // Close a file handle
        vfs_read_t                  read;                  // Read a file
        vfs_write_t                 write;                 // Write to a file
        vfs_readlink_t              readlink;              // Read a symbolic link
        vfs_mk_t                    mkdir;                 // Create a folder
        vfs_mk_t                    mkfile;                // Create a file
        vfs_mk_t                    link;                  // Create a hard link
        vfs_mk_t                    symlink;               // Create a symbolic link
        vfs_mk_t                    mknod;                 // Create a device node
        vfs_stat_t                  stat;                  // Check file status information
        vfs_ioctl_t                 ioctl;                 // I/O control interface (implemented only by special file systems such as devfs)
        vfs_dup_t                   dup;                   // Copy file node
        vfs_poll_t                  poll;                  // Polling file status (implemented only for special file systems such as devfs)
        vfs_free_t                  free;                  // Release file handle
        vfs_del_t                   del;                   // Delete files or folders
        vfs_rename_t                rename;                // Rename files or folders
        vfs_mmap_t                  mmap;                  // Memory-map a device/file into the process address space
        vfs_file_open_t             file_open;             // Per-open-instance allocation callback
        vfs_file_release_t          file_release;          // Per-open-instance teardown callback
        vfs_file_descriptor_close_t file_descriptor_close; // Last descriptor closed
        vfs_file_mmap_t             file_mmap;             // Per-open mmap callback (for GEM, etc.)
        vfs_file_read_cb_t          file_read;             // Per-open read callback
        vfs_file_write_cb_t         file_write;            // Per-open write callback
        vfs_file_read_user_cb_t     file_read_user;        // Direct userspace-buffer read callback
        vfs_file_write_user_cb_t    file_write_user;       // Direct userspace-buffer write callback
        vfs_file_ioctl_cb_t         file_ioctl;            // Per-open ioctl callback
        vfs_file_poll_cb_t          file_poll;             // Per-open poll callback
        vfs_file_poll_source_cb_t   file_poll_source;      // Per-open readiness notification source
        vfs_resize_t                resize;                // Change the persistent file size
        vfs_sync_t                  sync;                  // Commit data and metadata to stable storage
        vfs_chmod_t                 chmod;                 // Validate a permission-mode change
        vfs_mount_options_t         mount_options;         // Parse filesystem mount options
        vfs_refresh_dir_t           refresh_dir;           // Synchronize a shared directory under the namespace lock
        vfs_setattr_t               setattr;               // Persist changes made by the VFS
        vfs_show_options_t          show_options;          // Format filesystem mount options
        vfs_statfs_t                statfs;                // Report filesystem capacity and free space
        vfs_name_hash_t             name_hash;             // Hash a pathname component using filesystem rules
        vfs_name_compare_t          name_compare;          // Compare pathname components using filesystem rules
        vfs_getxattr_t              getxattr;              // Read an extended attribute
        vfs_listxattr_t             listxattr;             // List extended attribute names
        vfs_setxattr_t              setxattr;              // Set an extended attribute
        vfs_removexattr_t           removexattr;           // Remove an extended attribute
        vfs_getflags_t              getflags;              // Read file attribute flags
        vfs_setflags_t              setflags;              // Change file attribute flags
} *vfs_callback_t;

/* Directory state hidden by a mount, kept until rollback or unmount. */
typedef struct vfs_covered {
        void    *handle;
        uint64_t inode, size, realsize, blksz, blocks, flags;
        bool     birthtime_valid;
        int64_t  createtime, readtime, writetime, birthtime;
        int32_t  createtime_ns, readtime_ns, writetime_ns, birthtime_ns;
        uint32_t nlink, owner, group, permissions;
        uint16_t mode, type;
        dev_t    dev, rdev;
        int      visited;
        clist_t  children;
        char     source[];
} vfs_covered_t;

typedef struct vfs_node {
        vfs_node_t           parent;          // Parent directory
        vfs_node_t           linkto;          // Node pointed to by the symbolic link
        char                *name;            // Name
        char                *linkname;        // Symbolic link name
        uint64_t             realsize;        // Actual space occupied by the project (optional)
        uint64_t             size;            // File size or 0 if it is a folder
        int64_t              createtime;      // Status-change time (legacy field name)
        int64_t              readtime;        // Last read time
        int64_t              writetime;       // Last write time
        int64_t              birthtime;       // Creation time
        bool                 birthtime_valid; // Whether the filesystem provided birthtime
        int32_t              createtime_ns;   // Nanosecond part of status-change time
        int32_t              readtime_ns;     // Nanosecond part of last read time
        int32_t              writetime_ns;    // Nanosecond part of last write time
        int32_t              birthtime_ns;    // Nanosecond part of creation time
        uint64_t             inode;           // Node number
        uint32_t             nlink;           // Number of namespace links to the inode
        uint64_t             blksz;           // Block size
        uint64_t             blocks;          // Allocated 512-byte blocks, or VFS_BLOCKS_UNKNOWN
        uint32_t             owner;           // Owner
        uint32_t             group;           // All groups
        uint32_t             permissions;     // Permissions
        uint16_t             type;            // Type
        uint32_t             refcount;        // Reference count
        uint16_t             mode;            // Mode
        uint16_t             fsid;            // File system mount ID
        void                *handle;          // Handle to the file
        uint64_t             flags;           // File flags
        clist_t              child;           // Child nodes
        vfs_node_t           root;            // Root directory
        int                  visited;         // Whether to synchronize with the specific file system
        int                  is_mount;        // Whether it is a mount point
        uint64_t             mount_id;        // Stable namespace mount identifier
        vfs_covered_t       *covered;         // Directory hidden by this mount
        dev_t                dev;             // Device number
        dev_t                rdev;            // Real device number
        vfs_poll_source_t    poll_source;
        uint32_t             inotify_watch_count; // Direct inotify watches; avoids global scans for ordinary I/O
        pagecache_mapping_t *mapping;             // Unified cache for regular-file contents
        int64_t              exec_access;         // Positive for executable VMAs, negative for writers

        /* dcache index state; protected by the dcache bucket lock. */
        vfs_node_t dcache_next;
        uint64_t   dcache_hash;
        uint64_t   dcache_generation;
        bool       dcache_hashed;

        /* Unique mount-scoped inode identity and its alias-list links. */
        vfs_inode_t *cache_inode;
        vfs_node_t   inode_alias_prev;
        vfs_node_t   inode_alias_next;
} *vfs_node_t;

extern vfs_callback_t      fs_callbacks[];
extern struct vfs_callback vfs_empty_callback;
extern vfs_node_t          rootdir;

/* Allocate a new vfs node with the given parent and name */
vfs_node_t vfs_node_alloc(vfs_node_t parent, const char *name);

/* Filesystems initialize a reserved child completely before publishing it. */
vfs_node_t vfs_reserve_child(vfs_node_t parent, const char *name, int *status);
void       vfs_publish_child(vfs_node_t node);
vfs_node_t vfs_open_sibling(vfs_node_t node, const char *name);

/* Get the root directory node */
vfs_node_t get_rootdir(void);

/* Set the root directory node of the Virtual File System (VFS) */
void set_rootdir(vfs_node_t node);

/* Search a directory during a filesystem callback.  The caller must already serialize namespace mutation; the returned node is borrowed, not retained. */
vfs_node_t vfs_do_search(vfs_node_t dir, const char *name);

/* Update a file or directory, ensuring it is open and ready */
void vfs_update(vfs_node_t node);

/* Open a file or directory by path */
vfs_node_t vfs_open(const char *str);
vfs_node_t vfs_open_checked(const char *str, int *error);

/* Open without following the final pathname component if it is a symlink. */
vfs_node_t vfs_open_nofollow(const char *str);
vfs_node_t vfs_open_nofollow_checked(const char *str, int *error);

/* Build a normalized absolute path from an absolute base and a pathname. */
int vfs_resolve_path(const char *base, const char *path, char *resolved, size_t size);

/* Preserve the directory requirement of a normalized lookup path. */
int vfs_preserve_dir_suffix(const char *input, char *resolved, size_t capacity);

/* Split an absolute path into a parent path copy and an optional leaf name pointer. */
int vfs_split_parent(const char *path, char *parent, size_t size, const char **leaf);

/* Open the parent directory of an absolute path, or NULL when there is none. */
vfs_node_t vfs_open_parent_of(const char *path);

/* Return the absolute namespace path of a node. */
int vfs_node_path(vfs_node_t node, char *path, size_t size);

/* Retain an already resolved node without consulting the namespace. */
vfs_node_t vfs_node_retain(vfs_node_t node);

/* Check file access permissions against the current process */
int vfs_access_check(vfs_node_t node, uint32_t access_mask);
int vfs_access_check_process(vfs_node_t node, uint32_t access_mask, struct process *proc);

/* Change a file's mode or ownership using permission semantics. */
int vfs_chmod_process(vfs_node_t node, uint16_t mode, struct process *proc);
int vfs_chown_process(vfs_node_t node, uint32_t owner, uint32_t group, struct process *proc);

/* Change atime/mtime and advance ctime using ownership rules. */
int vfs_set_times_process(vfs_node_t node, int64_t atime, int32_t atime_ns, int64_t mtime, int32_t mtime_ns, uint32_t flags, struct process *proc);

/* Extended attributes on a node.  Sizes follow the Linux syscall conventions. */
int64_t vfs_getxattr(vfs_node_t node, const char *name, void *value, size_t size);
int64_t vfs_listxattr(vfs_node_t node, char *list, size_t size);
int     vfs_setxattr(vfs_node_t node, const char *name, const void *value, size_t size, int flags);
int     vfs_removexattr(vfs_node_t node, const char *name);
bool    vfs_xattr_name_supported(const char *name);

/* Create a new directory at the specified path */
int vfs_mkdir(const char *name);
int vfs_mkdir_mode(const char *name, uint16_t mode);

/* Create a new file at the specified path */
int vfs_mkfile(const char *name);
int vfs_mkfile_mode(const char *name, uint16_t mode);

/* Create a character or block device node through the filesystem callback. */
int vfs_mknod(const char *name, uint16_t mode, dev_t dev);

/* Read a directory entry by index from the specified directory node */
int vfs_readdir(vfs_node_t dir, size_t index, vfs_dirent_t *entry);

/*
 * Emit as many entries as the caller can accept in one linear directory
 * walk.  The callback runs under namespace serialization and therefore must
 * not call back into the VFS.  next_index is advanced only for emitted
 * entries, allowing getdents64() to resume after a full userspace buffer.
 */
int vfs_readdir_batch(vfs_node_t dir, size_t start_index, vfs_readdir_emit_t emit, void *context, size_t *next_index);

/* Open a directory stream for sequential iteration */
vfs_dir_t vfs_opendir(const char *path);

/* Read the next entry from an open directory stream */
vfs_dirent_t *vfs_readdir_next(vfs_dir_t dir);

/* Close an open directory stream */
int vfs_closedir(vfs_dir_t dir);

/* Create a hard link at the specified path */
int vfs_link(const char *name, const char *target_name);
int vfs_link_follow(const char *name, const char *target_name);

/* Create a symlink at the specified path */
int vfs_symlink(const char *name, const char *target_name);

/* Register a vfs callback */
int vfs_regist(vfs_callback_t callback);

/* Register a vfs callback with a filesystem name */
int vfs_regist_fs(const char *name, vfs_callback_t callback);
int vfs_regist_fs_flags(const char *name, vfs_callback_t callback, uint32_t flags);

/* List the available filesystem names in /proc/filesystems format. */
size_t vfs_format_filesystems(char *buffer, size_t capacity);

/* Return the stable userspace filesystem type registered for an fsid. */
const char *vfs_filesystem_name(uint16_t fsid);
int         vfs_filesystem_lookup(const char *name, unsigned index, const char **result);

/* statfs(2) f_type values, reported for the filesystem type they belong to. */
#define TMPFS_MAGIC         0x01021994
#define SYSFS_MAGIC         0x62656572
#define PROC_SUPER_MAGIC    0x00009fa0
#define DEVPTS_SUPER_MAGIC  0x00001cd1
#define MQUEUE_MAGIC        0x19800202
#define CGROUP2_SUPER_MAGIC 0x63677270
#define ISOFS_SUPER_MAGIC   0x00009660
#define EXT4_SUPER_MAGIC    0x0000ef53
#define MSDOS_SUPER_MAGIC   0x00004d44
#define EXFAT_SUPER_MAGIC   0x2011bab0
#define NTFS_SB_MAGIC       0x5346544e
#define SOCKFS_MAGIC        0x534f434b
#define PIPEFS_MAGIC        0x50495045
#define ANON_INODE_FS_MAGIC 0x09041934
#define PID_FS_MAGIC        0x50494446

/* Return the statfs f_type of a registered filesystem, 0 when it has none. */
uint32_t vfs_filesystem_magic(uint16_t fsid);

/* Roll back an incomplete mount before freeing its filesystem state. */
void vfs_discard_mount_children(vfs_node_t node);

/* Drop a stale directory cache entry from a refresh_dir callback. */
bool vfs_drop_cached_child(vfs_node_t node);

/* The caller retains its reference to the target node on success and failure. */
int vfs_mount(const char *src, vfs_node_t node, const char *fstype, uint64_t flags, const char *options);
int vfs_umount(vfs_node_t node, uint64_t flags);

/* Probe a device for mounting, or resolve an exact mount point for unmounting. */
int vfs_mount_auto(const char *src, vfs_node_t node, uint64_t flags, const char *options);
int vfs_umount_auto(const char *path, uint64_t flags);

/* Only copy textual mount options for filesystems which accept them. */
bool vfs_mount_uses_options(const char *fstype);

/* Format the current namespace in /proc/mounts or mountinfo syntax. */
size_t vfs_format_mount_table(char *buffer, size_t capacity, bool mountinfo);

/* Read data from a file node into the provided memory buffer */
size_t vfs_read(vfs_node_t file, void *addr, size_t offset, size_t size);

/* Read data from a link file node into the provided memory buffer */
size_t vfs_readlink(vfs_node_t node, char *buf, size_t bufsize);

/* Write data from the provided memory buffer to a file node */
size_t vfs_write(vfs_node_t file, const void *addr, size_t offset, size_t size);

/* Flush cached contents, truncate a regular file, or invalidate cached data. */
int vfs_fsync(vfs_node_t file, uint32_t *wb_err, int data_only);
int vfs_writeback_range(vfs_node_t file, uint64_t start, uint64_t end, int data_only);
int vfs_sync_all(void);
int vfs_truncate(vfs_node_t file, uint64_t size);
int vfs_invalidate_pages(vfs_node_t file, uint64_t start, uint64_t end, int discard_dirty);
int vfs_drop_pages(vfs_node_t file, uint64_t start, uint64_t end, int writeback);
int vfs_readahead(vfs_node_t file, uint64_t offset, size_t size);

/* Track executable mappings and writers on cached files. */
int  vfs_exec_begin(vfs_node_t node);
void vfs_exec_get(void *node);
void vfs_exec_put(void *node);
int  vfs_writer_begin(vfs_node_t node);
void vfs_writer_get(void *node);
void vfs_writer_put(void *node);

/* Pin a cached node's mapping and access its pages. */
int  vfs_cache_mapping_pin(vfs_node_t file);
void vfs_cache_mapping_unpin(vfs_node_t file);
int  vfs_cache_map_page(vfs_node_t file, uint64_t index, int dirty, uint64_t *physical);
int  vfs_cache_mark_dirty_range(vfs_node_t file, uint64_t start, uint64_t end);

/* Writeback error mark a descriptor takes when it opens this node. */
uint32_t vfs_wb_err_sample(vfs_node_t node);

/* Report a writeback error no descriptor has taken yet. */
int vfs_wb_err_claim(vfs_node_t node);

/* Per-open operations, falling back to the legacy node callbacks. */
int64_t vfs_file_read(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size);
int64_t vfs_file_write(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size);
int64_t vfs_file_read_process(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);
int64_t vfs_file_write_process(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);
int64_t vfs_file_read_user_process(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);
int64_t vfs_file_write_user_process(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);

/*
 * Descriptor-backed I/O on an open file description that was already
 * authorized at open time.  Credentials are not re-evaluated so inherited
 * descriptors keep working across setuid (su) and exec.
 */
int64_t vfs_file_read_granted(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);

/* VFS operation: file write granted. */
int64_t vfs_file_write_granted(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);

/* VFS operation: file read user granted. */
int64_t vfs_file_read_user_granted(vfs_node_t file, void *private_data, uint64_t flags, void *addr, size_t offset, size_t size, struct process *proc);

/* VFS operation: file write user granted. */
int64_t vfs_file_write_user_granted(vfs_node_t file, void *private_data, uint64_t flags, const void *addr, size_t offset, size_t size, struct process *proc);

/* VFS operation: file ioctl. */
int vfs_file_ioctl(vfs_node_t file, void *private_data, uint64_t flags, size_t req, void *arg);

/* VFS operation: file poll. */
int vfs_file_poll(vfs_node_t file, void *private_data, uint64_t flags, size_t events);

/* Return the enclosing mount while the caller retains the node. */
vfs_node_t vfs_containing_mount(vfs_node_t node);

/* VFS operation: mount is readonly. */
int vfs_mount_is_readonly(vfs_node_t node);

/* Read the filesystem attribute flags currently set on a node. */
uint32_t vfs_node_fileflags(vfs_node_t node);

/* VFS operation: the node's filesystem can host device nodes. */
bool vfs_node_supports_device_nodes(vfs_node_t node);

/* VFS operation: the node's filesystem stores tmpfs_file_t handles. */
bool vfs_node_uses_tmpfs_handles(vfs_node_t node);

/* VFS operation: the node's filesystem can host named FIFOs. */
bool vfs_node_supports_fifo(vfs_node_t node);

/* Whether names under this directory compare case-insensitively. */
bool vfs_node_casefold(vfs_node_t parent);

/* Hash a pathname component using the directory's filesystem rules. */
uint64_t vfs_name_hash(vfs_node_t parent, const char *name);

/* Compare two pathname components using the directory's filesystem rules. */
int vfs_name_compare(vfs_node_t parent, const char *a, const char *b);

/* VFS operation: file descriptor close. */
void vfs_file_descriptor_close(vfs_node_t file, void *private_data);

/* VFS operation: file poll source. */
vfs_poll_source_t *vfs_file_poll_source(vfs_node_t file, void *private_data);

/* Readiness-notification subscriptions on a node or a raw poll source. */
void vfs_poll_subscribe(vfs_node_t file, vfs_poll_subscription_t *subscription, uint32_t events, vfs_poll_notify_t notify, void *context);
void vfs_poll_unsubscribe(vfs_node_t file, vfs_poll_subscription_t *subscription);
void vfs_poll_notify(vfs_node_t file, uint32_t events);
void vfs_poll_source_init(vfs_poll_source_t *source);
void vfs_poll_source_subscribe(vfs_poll_source_t *source, vfs_poll_subscription_t *subscription, uint32_t events, vfs_poll_notify_t notify, void *context);
void vfs_poll_source_unsubscribe(vfs_poll_source_t *source, vfs_poll_subscription_t *subscription);
void vfs_poll_source_notify(vfs_poll_source_t *source, uint32_t events);
void vfs_poll_source_close(vfs_poll_source_t *source, uint32_t events);

/* Close the file or directory node */
int vfs_close(vfs_node_t node);

/* Delete a VFS (Virtual File System) node and clean up associated resources */
int vfs_delete(vfs_node_t node);

/* Remove a node from pathname lookup immediately, retaining open references. */
int vfs_namespace_unlink(vfs_node_t node);

/* Detach a kernel-owned virtual subtree, deferring frees until open references close. */
void vfs_namespace_detach(vfs_node_t node);

/* Atomically rename a node within one mounted filesystem. */
int vfs_rename(vfs_node_t node, vfs_node_t new_parent, const char *new_name, uint32_t flags);

/* Send control commands to a device or file */
int vfs_ioctl(vfs_node_t device, size_t options, void *arg);

/* Listen for actionable events on one or more file descriptors */
int vfs_poll(vfs_node_t node, size_t event);

/* Free all child nodes of a VFS node */
void vfs_free_child(vfs_node_t vfs);

/* Free the memory associated with a vfs node */
void vfs_free(vfs_node_t vfs);

/* Initialize the virtual file system */
void init_vfs(void);

#endif // INCLUDE_VFS_H_
