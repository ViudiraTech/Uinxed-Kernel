/*
 *
 *      syscall_system.c
 *      Credentials, scheduling, mounts, modules and system information
 *
 *      2026/11/17 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/smp.h>
#include <arch/misc/common.h>
#include <drivers/firmware/acpi.h>
#include <fs/core/vfs.h>
#include <kernel/abi.h>
#include <kernel/debug/printk.h>
#include <kernel/module/module.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/alloc.h>
#include <mem/frame.h>
#include <mem/swap.h>
#include <process/namespace.h>
#include <process/process.h>
#include <process/sched.h>
#include <process/uaccess.h>
#include <syscall/syscall.h>
#include <syscall/syscall_impl.h>

/* Convert the module image size limit from MiB to bytes. */
#define SYSCALL_MODULE_MAX_SIZE ((size_t)CONFIG_MODULE_MAX_SIZE * 1024U * 1024U)

/* personality */
#define PER_LINUX 0x0000

/* process credentials */
#define CREDENTIAL_ID_UNCHANGED UINT32_MAX

/* capget / capset */
typedef struct linux_cap_header {
        uint32_t version;
        int32_t  pid;
} linux_cap_header_t;

typedef struct linux_cap_data {
        uint32_t effective;
        uint32_t permitted;
        uint32_t inheritable;
} linux_cap_data_t;

/* sched_setattr / sched_getattr (v0) */
typedef struct {
        uint32_t size, policy;
        uint64_t flags;
        int32_t  nice;
        uint32_t priority;
        uint64_t runtime, deadline, period;
} linux_sched_attr_t;

/* uname syscall: report kernel identity */
int64_t sys_uname(uint64_t name, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (!name) return -EFAULT;

    linux_utsname_t  uts;
    uts_namespace_t *ns = uts_namespace_current();
    char             nodename[65];
    char             domainname[65];

    memset(&uts, 0, sizeof(uts));
    spin_lock(&ns->ns.lock);
    memcpy(nodename, ns->nodename, sizeof(nodename));
    memcpy(domainname, ns->domainname, sizeof(domainname));
    spin_unlock(&ns->ns.lock);

    strncpy(uts.sysname, KERNEL_NAME, sizeof(uts.sysname) - 1);
    strncpy(uts.nodename, nodename, sizeof(uts.nodename) - 1);
    strncpy(uts.release, KERNEL_VERSION, sizeof(uts.release) - 1);
    strncpy(uts.version, BUILD_DATE " " BUILD_TIME, sizeof(uts.version) - 1);
    strncpy(uts.machine, "x86_64", sizeof(uts.machine) - 1);
    strncpy(uts.domainname, domainname, sizeof(uts.domainname) - 1);

    return copy_to_user((void *)name, &uts, sizeof(uts)) ? -EFAULT : EOK;
}

/* System call handler for `getuid`. */
int64_t sys_getuid(uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    process_t *proc = process_current();
    return proc ? proc->uid : 0;
}

/* System call handler for `getgid`. */
int64_t sys_getgid(uint64_t arg0, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg0;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    process_t *proc = process_current();
    return proc ? proc->gid : 0;
}

/* mount syscall: attach a filesystem */
int64_t sys_mount(uint64_t source, uint64_t target, uint64_t fstype, uint64_t flags, uint64_t data, uint64_t arg5)
{
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (proc->uid != 0) return -EPERM;

    char src[CONFIG_VFS_PATH_MAX] = {0};
    char tgt[CONFIG_VFS_PATH_MAX] = {0};
    char fst[CONFIG_VFS_PATH_MAX] = {0};
    if (!target) return -EFAULT;

    int ret = copy_resolved_path_at(proc, AT_FDCWD, target, tgt);
    if (ret != EOK) return ret;
    if (!(flags & MS_REMOUNT)) {
        if (source) {
            ret = strncpy_from_user(src, (const char *)source, sizeof(src));
            if (ret < 0) return ret;
        }
        if (fstype) {
            ret = strncpy_from_user(fst, (const char *)fstype, sizeof(fst));
            if (ret < 0) return ret;
        }
    }

    vfs_node_t node = vfs_open_checked(tgt, &ret);
    if (!node) return ret;

    char        options[512];
    const char *type   = (flags & MS_REMOUNT) ? vfs_filesystem_name(node->fsid) : fst;
    const char *params = NULL;
    if (data && vfs_mount_uses_options(type)) {
        ret = strncpy_from_user(options, (const char *)data, sizeof(options));
        if (ret < 0) {
            vfs_close(node);
            return ret;
        }
        params = options;
    }
    if (fst[0] || (flags & MS_REMOUNT))
        ret = vfs_mount(src[0] ? src : NULL, node, type, flags, params);
    else
        ret = vfs_mount_auto(src, node, flags, params);
    vfs_close(node);
    return ret;
}

/* umount2 syscall: detach a filesystem */
int64_t sys_umount2(uint64_t target, uint64_t flags, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (proc->uid != 0) return -EPERM;
    if (!target) return -EFAULT;

    char tgt[CONFIG_VFS_PATH_MAX];
    int  ret = copy_resolved_path_at(proc, AT_FDCWD, target, tgt);
    if (ret != EOK) return ret;
    return vfs_umount_auto(tgt, flags);
}

/* reboot syscall: reboot, halt, or power off */
int64_t sys_reboot_impl(uint64_t magic, uint64_t magic2, uint64_t cmd, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (magic != 0xfee1dead || (magic2 != 0x28121969 && magic2 != 0x05121996 && magic2 != 0x16041998)) return -EINVAL;
    process_t *proc = process_current();

    if (!proc) return -ESRCH;
    if (proc->uid != 0) return -EPERM;

    switch (cmd) {
        case 0x00000000 : // RB_DISABLE_CAD
        case 0x89ABCDEF : // RB_ENABLE_CAD
            return EOK;
        case 0x01234567 : // RB_AUTOBOOT
        case 0xA1B2C3D4 : // RB_RESTART2
            plogk("syscall: Reboot requested.\n");
            disable_intr();
            power_reset(); // never returns (ACPI reset + 8042/0xCF9 fallbacks)
            break;
        case 0x4321FEDC : // RB_POWER_OFF
            plogk("syscall: Power-off requested.\n");
            disable_intr();
            power_off();
            break;
        case 0xCDEF0123 : // RB_HALT_SYSTEM
            plogk("syscall: Halt requested.\n");
            disable_intr();
            break;
        case 0x45584543 : // RB_KEXEC
        case 0xD000FCE2 : // RB_SW_SUSPEND
            return -ENOSYS;
        default :
            return -EINVAL;
    }

    krn_halt();
}

/* personality syscall: return the fixed personality */
int64_t sys_personality_impl(uint64_t persona, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)persona;
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return PER_LINUX;
}

/* sysinfo syscall: report system statistics */
int64_t sys_sysinfo_impl(uint64_t info, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    if (!info) return -EFAULT;

    linux_sysinfo_t si;
    memset(&si, 0, sizeof(si));
    si.uptime   = (int64_t)(timer_monotonic_ns() / TIMER_NSEC_PER_SEC);
    si.mem_unit = 1;

    spin_lock(&frame_allocator.lock);
    si.totalram = frame_allocator.origin_frames * PAGE_4K_SIZE;
    si.freeram  = frame_allocator.usable_frames * PAGE_4K_SIZE;
    spin_unlock(&frame_allocator.lock);

    size_t     process_cursor = 0;
    process_t *process;
    while ((process = process_iterate_get(&process_cursor)) != NULL) {
        si.procs++;
        process_put(process);
    }

    swap_stats_t swap;
    swap_get_stats(&swap);
    si.totalswap = swap.total_pages * SWAP_PAGE_SIZE;
    si.freeswap  = swap.free_pages * SWAP_PAGE_SIZE;

    if (copy_to_user((void *)info, &si, sizeof(si))) return -EFAULT;
    return 0;
}

/* chroot syscall: change the root directory */
int64_t sys_chroot_wrap(uint64_t path, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (proc->uid != 0) return -EPERM;

    char kpath[CONFIG_VFS_PATH_MAX];
    int  ret = copy_resolved_path_at(proc, AT_FDCWD, path, kpath);
    if (ret != EOK) return ret;

    vfs_node_t node = vfs_open(kpath);
    if (!node) return -ENOENT;
    if (!(node->type & file_dir)) {
        vfs_close(node);
        return -ENOTDIR;
    }

    vfs_close(node);
    strncpy(proc->root, kpath, sizeof(proc->root) - 1);
    proc->root[sizeof(proc->root) - 1] = '\0';
    strncpy(proc->cwd, kpath, sizeof(proc->cwd) - 1);
    proc->cwd[sizeof(proc->cwd) - 1] = '\0';

    return 0;
}

/* Copy module parameter string from user space */
static int copy_module_params(uint64_t user_params, char params[CONFIG_MODULE_PARAM_MAX])
{
    if (!user_params) {
        params[0] = 0;
        return EOK;
    }

    int ret = strncpy_from_user(params, (const char *)user_params, CONFIG_MODULE_PARAM_MAX);
    return ret < 0 ? ret : EOK;
}

/* init_module syscall: load a kernel module */
int64_t sys_init_module_impl(uint64_t image, uint64_t length, uint64_t user_params, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *process = process_current();
    if (!process) return -ESRCH;
    if (process->uid != 0) return -EPERM;
    if (!image || !length) return -EINVAL;
    if (length > SYSCALL_MODULE_MAX_SIZE) return -EFBIG;

    char params[CONFIG_MODULE_PARAM_MAX];
    int  ret = copy_module_params(user_params, params);
    if (ret != EOK) return ret;

    void *copy = malloc((size_t)length);
    if (!copy) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("syscall: init_module image allocation failed (%llu bytes)\n", length);
        return -ENOMEM;
    }
    if (copy_from_user(copy, (const void *)image, (size_t)length)) {
        free(copy);
        return -EFAULT;
    }

    ret = module_load(copy, (size_t)length, params, 0, NULL);
    free(copy);
    return ret;
}

/* finit_module syscall: load a kernel module from a fd */
int64_t sys_finit_module_impl(uint64_t fd, uint64_t user_params, uint64_t flags, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *process = process_current();
    if (!process) return -ESRCH;
    if (process->uid != 0) return -EPERM;

    char params[CONFIG_MODULE_PARAM_MAX];
    int  ret = copy_module_params(user_params, params);
    if (ret != EOK) return ret;

    process_file_t *file = process_fd_get(process, (int)fd);
    if (!file) return -EBADF;
    if ((file->flags & O_ACCMODE) == O_WRONLY) {
        process_file_put(file);
        return -EBADF;
    }

    size_t length = file->node ? file->node->size : 0;
    if (!length || length > SYSCALL_MODULE_MAX_SIZE) {
        process_file_put(file);
        return length ? -EFBIG : -EINVAL;
    }

    void *image = malloc(length);
    if (!image) {
        static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
        if (ratelimit_allow(&ratelimit)) plogk("syscall: finit_module image allocation failed (%zu bytes)\n", length);
        process_file_put(file);
        return -ENOMEM;
    }

    size_t total = 0;
    while (total < length) {
        int64_t count = vfs_file_read(file->node, file->private_data, file->flags, (uint8_t *)image + total, total, length - total);
        if (count < 0) {
            ret = (int)count;
            goto out_finit;
        }
        if (!count) {
            ret = -EIO;
            goto out_finit;
        }
        total += (size_t)count;
    }

    ret = module_load(image, length, params, (unsigned int)flags, file->node->name);
out_finit:
    free(image);
    process_file_put(file);
    return ret;
}

/* delete_module syscall: unload a kernel module */
int64_t sys_delete_module_impl(uint64_t user_name, uint64_t flags, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *process = process_current();
    if (!process) return -ESRCH;
    if (process->uid != 0) return -EPERM;

    char name[CONFIG_MODULE_NAME_LEN];
    if (!user_name) return -EFAULT;

    int ret = strncpy_from_user(name, (const char *)user_name, sizeof(name));
    if (ret < 0) return ret;
    return module_unload(name, (unsigned int)flags);
}

/* getgroups syscall: read supplementary groups */
int64_t sys_getgroups_impl(uint64_t size, uint64_t list, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint16_t count = proc->supplementary_group_count;
    if (size == 0) return count;
    if (size < count) return -EINVAL;
    if (count && !list) return -EFAULT;
    if (count && copy_to_user((void *)list, proc->supplementary_groups, (size_t)count * sizeof(uint32_t))) return -EFAULT;

    return count;
}

/* setgroups syscall: set supplementary groups */
int64_t sys_setgroups_impl(uint64_t size, uint64_t list, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (proc->uid != 0) return -EPERM;
    if (size > CONFIG_PROCESS_MAX_GROUPS) return -EINVAL;
    if (size && !list) return -EFAULT;

    uint32_t groups[CONFIG_PROCESS_MAX_GROUPS];
    if (size && copy_from_user(groups, (const void *)list, (size_t)size * sizeof(uint32_t))) return -EFAULT;
    if (size) memcpy(proc->supplementary_groups, groups, (size_t)size * sizeof(uint32_t));

    proc->supplementary_group_count = (uint16_t)size;
    return 0;
}

#define LINUX_CAPABILITY_VERSION_1 0x19980330U
#define LINUX_CAPABILITY_VERSION_2 0x20071026U
#define LINUX_CAPABILITY_VERSION_3 0x20080522U
#define LINUX_CAP_LAST_CAP         40 // must match /proc/sys/kernel/cap_last_cap

/*
 * Validate a capability header the way Linux does.  Returns the number of
 * 32-bit data elements of the requested ABI (1 for v1, 2 for v2/v3).  For an
 * unknown version the preferred version is written back and -EINVAL is
 * returned; libcap and libcap-ng probe with version 0 and a NULL data
 * pointer, and capget() then reports success.
 */
static int capability_header_check(uint64_t header, linux_cap_header_t *hdr)
{
    if (!header) return -EFAULT;
    if (copy_from_user(hdr, (const void *)header, sizeof(*hdr))) return -EFAULT;
    if (hdr->version == LINUX_CAPABILITY_VERSION_1) return 1;
    if (hdr->version == LINUX_CAPABILITY_VERSION_2 || hdr->version == LINUX_CAPABILITY_VERSION_3) return 2;
    uint32_t preferred = LINUX_CAPABILITY_VERSION_3;
    if (copy_to_user((void *)header, &preferred, sizeof(preferred))) return -EFAULT;
    return -EINVAL;
}

/* capget syscall: report process capabilities (root holds the full set, everyone else none) */
int64_t sys_capget_impl(uint64_t header, uint64_t data, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    linux_cap_header_t hdr;
    int                words = capability_header_check(header, &hdr);
    if (words < 0) return (words == -EINVAL && !data) ? 0 : words;
    if (hdr.pid < 0) return -EINVAL;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    process_t *target = (hdr.pid == 0 || hdr.pid == (int32_t)proc->task->pid) ? proc : process_find_get((pid_t)hdr.pid);
    if (!target) return -ESRCH;
    bool full = target->uid == 0;
    if (target != proc) process_put(target);
    if (!data) return 0;

    linux_cap_data_t caps[2] = {0};
    if (full) {
        caps[0].effective = caps[0].permitted = 0xffffffffU;
        caps[1].effective = caps[1].permitted = (1U << (LINUX_CAP_LAST_CAP - 31)) - 1U;
    }
    if (copy_to_user((void *)data, caps, sizeof(caps[0]) * (size_t)words)) return -EFAULT;
    return 0;
}

/* capset syscall: set process capabilities */
int64_t sys_capset_impl(uint64_t header, uint64_t data, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    linux_cap_header_t hdr;
    int                words = capability_header_check(header, &hdr);
    if (words < 0) return words;
    process_t *proc = process_current();
    if (!proc) return -ESRCH;
    if (hdr.pid != 0 && hdr.pid != (int32_t)proc->task->pid) return -EPERM; // only the calling thread may be changed
    linux_cap_data_t caps[2];
    if (!data || copy_from_user(caps, (const void *)data, sizeof(caps[0]) * (size_t)words)) return -EFAULT;

    /*
     * Capability sets are not tracked and never consulted: privilege checks in
     * this kernel are made on uid 0.  Accepting the request keeps the libcap-ng
     * "drop to a service user but retain a capability" sequence (prctl keep
     * caps, setuid, capset) working for daemons such as dbus-daemon, without
     * granting anything.
     */
    return 0;
}

/* Pin the owning process, including for non-leader thread IDs. */
static int sched_target(int32_t pid, bool modify, int *nice)
{
    if (pid < 0) return -EINVAL;
    process_t *caller = process_current();
    if (!caller) return -ESRCH;

    process_t *owner = caller;
    task_t    *task  = pid ? process_task_find_get(pid, &owner) : current_task();
    if (!task) return -ESRCH;

    int ret = 0;
    if (modify && caller->uid && caller->uid != owner->uid)
        ret = -EPERM;
    else if (modify && nice) {
        spin_lock(&scheduler.lock);
        ret = sched_set_nice_locked(task, *nice, !caller->uid);
        spin_unlock(&scheduler.lock);
    } else if (nice)
        *nice = sched_task_nice(task);
    if (pid) process_put(owner);

    return ret;
}

/* Query or update nice values by task, process group or user */
static int priority_op(int which, uint32_t who, int nice, bool set)
{
    if (which < 0 || which > 2) return -EINVAL;
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    if (!which) {
        if (who > INT32_MAX) return -ESRCH;
        int ret = sched_target(who, set, &nice);
        return ret || set ? ret : 20 - nice;
    }

    process_t *caller = process_current();
    if (!caller) return -ESRCH;
    if (!who) who = which == 1 ? (uint32_t)caller->pgid : caller->uid;

    int        best = 0, error = 0;
    size_t     pos = 0;
    process_t *proc;
    while ((proc = process_iterate_get(&pos))) {
        if ((which == 1 ? (uint32_t)proc->pgid : proc->uid) == who) {
            spin_lock(&scheduler.lock);
            for (ilist_node_t *node = proc->threads.next; node != &proc->threads; node = node->next) {
                task_t *task  = rb_entry(node, task_t, thread_node);
                int     value = 20 - sched_task_nice(task);
                if (value > best) best = value;
                if (!set) continue;
                int ret = caller->uid && caller->uid != proc->uid ? -EPERM : sched_set_nice_locked(task, nice, !caller->uid);
                if (ret && !error) error = ret;
            }
            spin_unlock(&scheduler.lock);
        }
        process_put(proc);
    }
    if (!best) return -ESRCH;
    return set ? error : best;
}

/* getpriority syscall: return 20 minus the lowest matching nice value */
int64_t sys_getpriority_impl(uint64_t which, uint64_t who, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return priority_op(which, who, 0, false);
}

/* setpriority syscall: set nice values for matching tasks */
int64_t sys_setpriority_impl(uint64_t which, uint64_t who, uint64_t niceval, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return priority_op(which, who, (int32_t)niceval, true);
}

/* sched_setscheduler syscall: accept SCHED_OTHER with priority zero */
int64_t sys_sched_setscheduler_impl(uint64_t pid, uint64_t policy, uint64_t param, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;
    int32_t priority;
    if (copy_from_user(&priority, (const void *)param, sizeof(priority))) return -EFAULT;
    if ((int32_t)policy != 0 || priority != 0) return -EINVAL;
    return sched_target(pid, true, NULL);
}

/* sched_setparam syscall: set priority under the current policy */
int64_t sys_sched_setparam_impl(uint64_t pid, uint64_t param, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return sys_sched_setscheduler_impl(pid, 0, param, 0, 0, 0);
}

/* sched_getparam syscall: report the SCHED_OTHER priority */
int64_t sys_sched_getparam_impl(uint64_t pid, uint64_t param, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    int ret = sched_target(pid, false, NULL);
    if (ret) return ret;
    int32_t priority = 0;
    return copy_to_user((void *)param, &priority, sizeof(priority)) ? -EFAULT : 0;
}

/* sched_getscheduler syscall: report the scheduling policy */
int64_t sys_sched_getscheduler_impl(uint64_t pid, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return sched_target(pid, false, NULL); // SCHED_OTHER
}

/* sched_get_priority_max syscall */
int64_t sys_sched_get_priority_max_impl(uint64_t policy, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
    if (policy == 1 || policy == 2) return 99;
    return -EINVAL;
}

/* sched_get_priority_min syscall */
int64_t sys_sched_get_priority_min_impl(uint64_t policy, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (policy == 0 || policy == 3 || policy == 5 || policy == 6) return 0;
    if (policy == 1 || policy == 2) return 1;
    return -EINVAL;
}

/* sched_rr_get_interval syscall: report the EEVDF base slice */
int64_t sys_sched_rr_get_interval_impl(uint64_t pid, uint64_t tp, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    int ret = sched_target(pid, false, NULL);
    if (ret) return ret;
    uint64_t         ns = timer_ticks_to_ns(CONFIG_SCHED_BASE_SLICE);
    linux_timespec_t ts = {.tv_sec = ns / 1000000000, .tv_nsec = ns % 1000000000};
    return copy_to_user((void *)tp, &ts, sizeof(ts)) ? -EFAULT : 0;
}

/* The scheduler currently allows every user task on all scheduler CPUs. */
static int affinity_mask(int32_t pid, uint32_t size, void *mask, bool set)
{
    int ret = sched_target(pid, set, NULL);
    if (ret) return ret;

    uint32_t count                                            = sched_cpu_count();
    uint64_t words[(CONFIG_PER_CPU_TABLE_MAX_CPUS + 63) / 64] = {0};
    size_t   bytes                                            = ((size_t)count + 63) / 64 * sizeof(uint64_t);
    if (!count || bytes > sizeof(words)) return -EINVAL;
    if (!set) {
        if (size < bytes || size % sizeof(uint64_t)) return -EINVAL;
        for (uint32_t cpu = 0; cpu < count; cpu++) words[cpu / 64] |= 1ULL << (cpu % 64);
        if (copy_to_user(mask, words, bytes)) return -EFAULT;
        return (int)bytes;
    }
    if (!size) return -EINVAL;
    if (copy_from_user(words, mask, size < bytes ? size : bytes)) return -EFAULT;

    uint32_t enabled = 0;
    for (uint32_t cpu = 0; cpu < count; cpu++) enabled += (words[cpu / 64] >> (cpu % 64)) & 1;
    if (!enabled) return -EINVAL;
    return enabled == count ? 0 : -EOPNOTSUPP;
}

/* sched_setaffinity syscall: accept masks covering all scheduler CPUs */
int64_t sys_sched_setaffinity_impl(uint64_t pid, uint64_t cpusetsize, uint64_t mask, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return affinity_mask(pid, cpusetsize, (void *)mask, true);
}

/* sched_getaffinity syscall: copy the allowed CPU mask to user space */
int64_t sys_sched_getaffinity_impl(uint64_t pid, uint64_t cpusetsize, uint64_t mask, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;
    return affinity_mask(pid, cpusetsize, (void *)mask, false);
}

/* sched_setattr syscall: validate scheduling attributes and apply nice */
int64_t sys_sched_setattr_impl(uint64_t pid, uint64_t attr, uint64_t flags, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (flags) return -EINVAL;
    linux_sched_attr_t data;

    if (copy_from_user(&data, (const void *)attr, sizeof(data.size))) return -EFAULT;
    uint32_t size = data.size ? data.size : sizeof(data);

    if (size < sizeof(data) || size > 4096) goto bad_size;
    if (copy_from_user(&data, (const void *)attr, sizeof(data))) return -EFAULT;
    for (uint32_t i = sizeof(data); i < size;) {
        uint8_t extra[64];
        size_t  len = size - i;
        if (len > sizeof(extra)) len = sizeof(extra);
        if (copy_from_user(extra, (const void *)(attr + i), len)) return -EFAULT;
        for (size_t j = 0; j < len; j++)
            if (extra[j]) goto bad_size;
        i += len;
    }
    if (data.flags || data.policy || data.priority) return -EINVAL;
    if (data.runtime || data.deadline || data.period) return -EOPNOTSUPP;
    if (data.nice < -20) data.nice = -20;
    if (data.nice > 19) data.nice = 19;
    return sched_target(pid, true, &data.nice);
bad_size:
    data.size = sizeof(data);
    return copy_to_user((void *)attr, &data.size, sizeof(data.size)) ? -EFAULT : -E2BIG;
}

/* sched_getattr syscall: report scheduling attributes */
int64_t sys_sched_getattr_impl(uint64_t pid, uint64_t attr, uint64_t size, uint64_t flags, uint64_t arg4, uint64_t arg5)
{
    (void)arg4;
    (void)arg5;
    linux_sched_attr_t data = {.size = sizeof(data)};
    if (flags || size < sizeof(data) || size > 4096) return -EINVAL;
    int ret = sched_target(pid, false, &data.nice);
    if (ret) return ret;
    return copy_to_user((void *)attr, &data, sizeof(data)) ? -EFAULT : 0;
}

/* sethostname syscall */
int64_t sys_sethostname_impl(uint64_t name, uint64_t len, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (!name) return -EFAULT;
    if (len > 64) return -EINVAL;

    process_t *proc = process_current();
    if (!proc || proc->uid != 0) return -EPERM;

    char buffer[65];
    if (copy_from_user(buffer, (const void *)name, len)) return -EFAULT;
    buffer[len] = '\0';

    uts_namespace_t *uts = uts_namespace_current();
    spin_lock(&uts->ns.lock);
    memcpy(uts->nodename, buffer, len + 1);
    spin_unlock(&uts->ns.lock);

    return 0;
}

/* setdomainname syscall */
int64_t sys_setdomainname_impl(uint64_t name, uint64_t len, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (!name) return -EFAULT;
    if (len > 64) return -EINVAL;

    process_t *proc = process_current();
    if (!proc || proc->uid != 0) return -EPERM;

    char buffer[65];
    if (copy_from_user(buffer, (const void *)name, len)) return -EFAULT;
    buffer[len] = '\0';

    uts_namespace_t *uts = uts_namespace_current();
    spin_lock(&uts->ns.lock);
    memcpy(uts->domainname, buffer, len + 1);
    spin_unlock(&uts->ns.lock);

    return 0;
}

/* Check whether a UID transition is permitted */
static bool credential_uid_allowed(const process_t *proc, uint32_t uid)
{
    return uid == CREDENTIAL_ID_UNCHANGED || proc->uid == 0 || uid == proc->uid || uid == proc->fsuid;
}

/* Check whether a GID transition is permitted */
static bool credential_gid_allowed(const process_t *proc, uint32_t gid)
{
    return gid == CREDENTIAL_ID_UNCHANGED || proc->uid == 0 || gid == proc->gid || gid == proc->fsgid;
}

/* setuid syscall */
int64_t sys_setuid_impl(uint64_t uid, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t requested = (uint32_t)uid;
    if (requested == CREDENTIAL_ID_UNCHANGED) return -EINVAL;
    if (!credential_uid_allowed(proc, requested)) return -EPERM;

    proc->uid   = requested;
    proc->fsuid = requested;
    return 0;
}

/* setgid syscall */
int64_t sys_setgid_impl(uint64_t gid, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t requested = (uint32_t)gid;
    if (requested == CREDENTIAL_ID_UNCHANGED) return -EINVAL;
    if (!credential_gid_allowed(proc, requested)) return -EPERM;

    proc->gid   = requested;
    proc->fsgid = requested;
    return 0;
}

/* setreuid syscall */
int64_t sys_setreuid_impl(uint64_t ruid, uint64_t euid, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t real = (uint32_t)ruid, effective = (uint32_t)euid;
    if (!credential_uid_allowed(proc, real) || !credential_uid_allowed(proc, effective)) return -EPERM;
    if (effective != CREDENTIAL_ID_UNCHANGED) {
        proc->uid   = effective;
        proc->fsuid = effective;
    }

    return 0;
}

/* setregid syscall */
int64_t sys_setregid_impl(uint64_t rgid, uint64_t egid, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t real = (uint32_t)rgid, effective = (uint32_t)egid;
    if (!credential_gid_allowed(proc, real) || !credential_gid_allowed(proc, effective)) return -EPERM;
    if (effective != CREDENTIAL_ID_UNCHANGED) {
        proc->gid   = effective;
        proc->fsgid = effective;
    }

    return 0;
}

/* setresuid syscall */
int64_t sys_setresuid_impl(uint64_t ruid, uint64_t euid, uint64_t suid, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t real = (uint32_t)ruid, effective = (uint32_t)euid, saved = (uint32_t)suid;
    if (!credential_uid_allowed(proc, real) || !credential_uid_allowed(proc, effective) || !credential_uid_allowed(proc, saved)) return -EPERM;
    if (effective != CREDENTIAL_ID_UNCHANGED) {
        proc->uid   = effective;
        proc->fsuid = effective;
    }

    return 0;
}

/* setresgid syscall */
int64_t sys_setresgid_impl(uint64_t rgid, uint64_t egid, uint64_t sgid, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t real = (uint32_t)rgid, effective = (uint32_t)egid, saved = (uint32_t)sgid;
    if (!credential_gid_allowed(proc, real) || !credential_gid_allowed(proc, effective) || !credential_gid_allowed(proc, saved)) return -EPERM;
    if (effective != CREDENTIAL_ID_UNCHANGED) {
        proc->gid   = effective;
        proc->fsgid = effective;
    }

    return 0;
}

/* setfsuid syscall */
int64_t sys_setfsuid_impl(uint64_t uid, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t old = proc->fsuid, requested = (uint32_t)uid;
    if (requested != CREDENTIAL_ID_UNCHANGED && credential_uid_allowed(proc, requested)) proc->fsuid = requested;

    return old;
}

/* setfsgid syscall */
int64_t sys_setfsgid_impl(uint64_t gid, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t old = proc->fsgid, requested = (uint32_t)gid;
    if (requested != CREDENTIAL_ID_UNCHANGED && credential_gid_allowed(proc, requested)) proc->fsgid = requested;

    return old;
}

/* getresuid syscall */
int64_t sys_getresuid_impl(uint64_t ruid, uint64_t euid, uint64_t suid, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t uid = proc->uid;
    if (ruid && copy_to_user((void *)ruid, &uid, sizeof(uid))) return -EFAULT;
    if (euid && copy_to_user((void *)euid, &uid, sizeof(uid))) return -EFAULT;
    if (suid && copy_to_user((void *)suid, &uid, sizeof(uid))) return -EFAULT;

    return 0;
}

/* getresgid syscall */
int64_t sys_getresgid_impl(uint64_t rgid, uint64_t egid, uint64_t sgid, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint32_t gid = proc->gid;
    if (rgid && copy_to_user((void *)rgid, &gid, sizeof(gid))) return -EFAULT;
    if (egid && copy_to_user((void *)egid, &gid, sizeof(gid))) return -EFAULT;
    if (sgid && copy_to_user((void *)sgid, &gid, sizeof(gid))) return -EFAULT;

    return 0;
}

/* umask syscall */
int64_t sys_umask_impl(uint64_t mask, uint64_t arg1, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg1;
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    process_t *proc = process_current();
    if (!proc) return -ESRCH;

    uint16_t old = proc->umask;
    proc->umask  = (uint16_t)(mask & 0777);
    return old;
}

/* getcpu syscall */
int64_t sys_getcpu_impl(uint64_t cpu, uint64_t node, uint64_t tcache, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)tcache;
    (void)arg3;
    (void)arg4;
    (void)arg5;

    task_t  *task = current_task();
    uint32_t c    = task ? task->cpu_id : 0;
    uint32_t n    = 0;

    if (cpu && copy_to_user((void *)cpu, &c, sizeof(c))) return -EFAULT;
    if (node && copy_to_user((void *)node, &n, sizeof(n))) return -EFAULT;

    return 0;
}

/* getrandom syscall */
int64_t sys_getrandom_impl(uint64_t buf, uint64_t buflen, uint64_t flags, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;

    if (flags & ~7ULL) return -EINVAL;          // GRND_NONBLOCK=1, GRND_RANDOM=2, GRND_INSECURE=4
    if ((flags & 6ULL) == 6ULL) return -EINVAL; // GRND_INSECURE excludes GRND_RANDOM
    if (!buf) return -EFAULT;
    if (!buflen) return 0;
    if (buflen > 33554431) return -EINVAL; // max: 32 MiB - 1

    static spinlock_t random_lock;
    static uint64_t   seed;
    uint8_t           output[256];
    uint64_t          done = 0;

    while (done < buflen) {
        size_t count = buflen - done;
        if (count > sizeof(output)) count = sizeof(output);

        spin_lock(&random_lock);
        uint64_t state = seed;
        if (!state) state = (uint64_t)timer_realtime_ns() ^ sched_ticks() ^ 0x9e3779b97f4a7c15ULL;
        for (size_t i = 0; i < count; i++) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            output[i] = (uint8_t)state;
        }

        seed = state;
        spin_unlock(&random_lock);

        if (copy_to_user((void *)(buf + done), output, count)) return done ? (int64_t)done : -EFAULT;
        done += count;
    }
    return (int64_t)done;
}

/* ioprio_get syscall */
int64_t sys_ioprio_get_impl(uint64_t which, uint64_t who, uint64_t arg2, uint64_t arg3, uint64_t arg4, uint64_t arg5)
{
    (void)arg2;
    (void)arg3;
    (void)arg4;
    (void)arg5;
    if (which < 1 || which > 3) return -EINVAL;
    int ret = priority_op(which - 1, who, 0, false);
    return ret < 0 ? ret : 0;
}
