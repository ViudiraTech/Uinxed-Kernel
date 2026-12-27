/*
 *
 *      do_init.h
 *      Init process creation header
 *
 *      2026/12/28 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_DO_INIT_H_
#define INCLUDE_DO_INIT_H_

/* Create the init process (PID 1) and keep it dormant until enqueued. */
void swapper_run_init(void);

/* Make the init process runnable once kernel bootstrap work is complete. */
void swapper_enqueue_init(void);

#endif // INCLUDE_DO_INIT_H_
