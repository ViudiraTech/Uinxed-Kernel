/*
 *
 *      do_init.c
 *      Init process creation and startup
 *
 *      2026/12/28 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <boot/limine_module.h>
#include <drivers/gpu/fbdev/fbcon.h>
#include <drivers/tty/tty.h>
#include <fs/core/vfs.h>
#include <fs/devtmpfs/devtmpfs.h>
#include <init/do_init.h>
#include <kernel/cmdline/cmdline.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <process/elf_loader.h>
#include <process/fcntl.h>
#include <process/process.h>
#include <process/sched.h>
#include <sync/spin_lock.h>

/* Load `path` as PID 1, logging any failure and returning the status. */
static int swapper_try_init_path(process_t *init, const char *path)
{
    char *init_argv[] = {(char *)path, NULL};
    int   status      = elf_loader_load_initial_path(init, path, init_argv, NULL);

    if (!status) return 0;

    plogk(status != -ENOENT ? "swapper/0: %s exists but couldn't execute it (error %d)\n" : "swapper/0: %s not found.\n", path, status);
    return status;
}

/* Create init process */
void swapper_run_init(void)
{
    process_t *init = process_create("init");
    if (!init) panic("Failed to create init process.");
    if (!init->task || init->task->pid != 1) panic("User init did not receive PID 1");

    /*
     * PID 1 starts with full system credentials.  Login/session services are
     * responsible for dropping to the configured desktop user later.
     */
    init->uid      = 0;
    init->gid      = 0;
    init->fsuid    = 0;
    init->fsgid    = 0;
    init_process   = init;
    pid_t init_sid = 0;
    if (process_setsid(init, &init_sid) || init_sid != 1 || init->pgid != 1) panic("Failed to establish init session.");

    /*
      * Hand PID 1 the console as its standard descriptors before it runs.
      * A missing console is a warning, never a reason to abandon init.
      */
    {
        vfs_node_t console = devtmpfs_open_registered("/dev/console");
        if (!console) {
            plogk("swapper/0: Unable to open an initial console.\n");
        } else {
            int std_fd = process_fd_install(init, console, O_RDWR | O_NOCTTY);
            if (std_fd != 0) {
                /* Should never happen: a fresh process has fd 0 free. */
                if (std_fd < 0) {
                    vfs_close(console);
                } else {
                    process_fd_close(init, std_fd);
                }
                plogk("swapper/0: Unable to open an initial console.\n");
            } else {
                /*
                  * process_fd_dup2() returns the NEW descriptor number (1 or 2)
                  * on success; only a negative value is an error.
                  * Comparing against EOK (0) misreported every successful dup.
                  */
                int dup_stdout = process_fd_dup2(init, 0, 1);
                if (dup_stdout < 0) plogk("init: dup2 stdout failed (err=%d)\n", dup_stdout);
                int dup_stderr = process_fd_dup2(init, 0, 2);
                if (dup_stderr < 0) plogk("init: dup2 stderr failed (err=%d)\n", dup_stderr);
                (void)tty_console_acquire(init, O_RDWR);
            }
        }
    }
    const char *chosen_path = NULL; // raw path stored in exe_path

    /* init= value buffer; chosen_path may point into it. */
    char init_opt[CONFIG_VFS_PATH_MAX];
#if CONFIG_INIT_MODULE
    lmodule_t  *init_mod = get_lmodule("init");
    const char *mod_name = init_mod ? (init_mod->path ? init_mod->path : init_mod->name) : "init";
#endif
    /* Probe order: init=, CONFIG_INIT_PATH, conventional paths, then the bootloader module. */
    const char *init_param = cmdline_get_option("init", init_opt, sizeof(init_opt));
    if (init_param && !swapper_try_init_path(init, init_param)) chosen_path = init_param;
    if (!chosen_path && CONFIG_INIT_PATH[0] && !swapper_try_init_path(init, CONFIG_INIT_PATH)) chosen_path = CONFIG_INIT_PATH;
    if (!chosen_path) {
        static const char *const init_paths[] = {"/sbin/init", "/etc/init", "/bin/init", "/bin/sh"};
        const size_t             n_paths      = sizeof(init_paths) / sizeof(init_paths[0]);
        for (size_t i = 0; i < n_paths; i++) {
            if (!swapper_try_init_path(init, init_paths[i])) {
                chosen_path = init_paths[i];
                break;
            }
        }
#if CONFIG_INIT_MODULE
        /* Bootloader "init" module as a last resort. */
        if (!chosen_path) {
            char *init_argv[] = {(char *)mod_name, NULL};
            int   status      = (init_mod && init_mod->data && init_mod->size) ? elf_loader_load_initial_process(init, init_mod->data, init_mod->size, init_argv, NULL) : -ENOENT;
            if (!status) {
                chosen_path = mod_name;
            } else {
                plogk(status != -ENOENT ? "swapper/0: %s exists but couldn't execute it (error %d)\n" : "swapper/0: %s not found.\n", mod_name, status);
            }
        }
#endif
    }
    if (!chosen_path) panic("No working init found.");
    strncpy(init->exe_path, chosen_path, sizeof(init->exe_path) - 1);
    init->exe_path[sizeof(init->exe_path) - 1] = '\0';

    for (uint32_t i = 0; i < sched_cpu_count(); i++)
        if (cpu_rqs[i].idle) cpu_rqs[i].idle->process = init;
    plogk("swapper/0: Init process (pid=1) ready: %s\n", chosen_path);

    /*
     * Kernel init is complete: hand the full screen back to the console.
     * The boot logo is not cleared or redrawn - it stays on screen and the
     * first console scrolls naturally cover it line by line.
     */
    fbcon_release_logo();
}

/* Make init runnable only after driver init is complete. */
void swapper_enqueue_init(void)
{
    spin_lock(&scheduler.lock);
    enqueue_task(init_process->task);
    spin_unlock(&scheduler.lock);
    request_task_cpu(init_process->task);
}
