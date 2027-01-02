/*
 *
 *      clock.c
 *      Platform clock initialization, counters and timer interrupt entry
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/clock.h>
#include <arch/cpu/eflags.h>
#include <arch/cpu/smp.h>
#include <arch/misc/common.h>
#include <arch/tables/idt.h>
#include <drivers/firmware/apic.h>
#include <drivers/firmware/facp.h>
#include <drivers/firmware/hpet.h>
#include <drivers/time/rtc.h>
#include <drivers/time/tsc.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clockevent.h>
#include <kernel/timer/clocksource.h>
#include <kernel/timer/timer.h>
#include <mem/hhdm.h>
#include <sync/signal.h>
#include <syscall/syscall.h>

/* Input clock frequencies for the ACPI PM timer and the PIT. */
#define ACPI_PM_TIMER_HZ 3579545U
#define PIT_TIMER_HZ     1193182U

/* PIT channel selection, rate generator and speaker gate. */
#define PIT_CHANNEL_0 0x40
#define PIT_CHANNEL_2 0x42
#define PIT_CONTROL   0x43
#define PIT_GATE      0x61
#define PIT_RATE_MODE 0x34
#define PIT_SELECT_2  0x80

/* Timer interrupt entry shared by local ticks and broadcast IPIs. */
extern void timer_handle(void);

/* ACPI PM timer location, PIT latch state and free-running PIT channel. */
static uint16_t             pm_port;
static const volatile void *pm_mmio;
static bool                 pit_busy;
static uint16_t             pit_cached;
static uint16_t             pit_port = PIT_CHANNEL_0;
static uint16_t             pit_offset;
static bool                 pit_registered;

/* ACPI PM timer, PIT counter and periodic PIT callbacks. */
static uint64_t pm_read(void);
static uint64_t pit_read(void);
static bool     pit_event_prepare(void);
static void     pit_event_start(void);
static void     pit_event_stop(void);

/* ACPI PM timer clocksource. */
static clocksource_t pm_source = {
    .name   = "acpi-pm",
    .read   = pm_read,
    .rating = CLOCK_RATING_ACPI_PM,
};

/* Programmable Interval Timer clocksource. */
static clocksource_t pit_source = {
    .name   = "pit",
    .read   = pit_read,
    .mask   = UINT16_MAX,
    .rating = CLOCK_RATING_PIT,
};

/* Global periodic timer routed through the I/O APIC. */
static clockevent_t pit_event = {
    .name    = "pit-periodic",
    .rating  = CLOCKEVENT_RATING_PIT,
    .global  = true,
    .prepare = pit_event_prepare,
    .start   = pit_event_start,
    .stop    = pit_event_stop,
};

/* Read the ACPI power management timer. */
static uint64_t pm_read(void)
{
    return pm_mmio ? mmio_read32(pm_mmio) : inl(pm_port);
}

/* Locate the ACPI PM timer in the FADT and register its counter. */
static void pm_timer_init(acpi_facp_t *facp)
{
    if (!facp || facp->header.length < offsetof(acpi_facp_t, reset_reg)) return;
    if (facp->flags & (1U << 20)) return; // Hardware-reduced ACPI.
    if (facp->header.length >= offsetof(acpi_facp_t, x_gpe0_blk)) {
        const generic_address_t *reg = &facp->x_pm_tmr_blk;
        if (reg->address && !reg->bit_offset && (reg->bit_width == 24 || reg->bit_width == 32)) {
            if (reg->address_space == 0)
                pm_mmio = phys_to_virt(reg->address);
            else if (reg->address_space == 1 && reg->address <= UINT16_MAX - 3)
                pm_port = reg->address;
        }
    }
    if (!pm_mmio && !pm_port) {
        if (facp->pm_tmr_len != 4 || !facp->pm_tmr_blk || facp->pm_tmr_blk > UINT16_MAX - 3) return;
        pm_port = facp->pm_tmr_blk;
    }
    pm_source.mask = (facp->flags & (1U << 8)) ? UINT32_MAX : 0xffffffU;
    clocksource_register(&pm_source, TIMER_NSEC_PER_SEC, ACPI_PM_TIMER_HZ);
}

/* Latch a PIT down-counter and convert it to increasing cycles. */
static uint16_t pit_cycles(uint16_t port)
{
    uint16_t count;

    outb(PIT_CONTROL, port == PIT_CHANNEL_2 ? PIT_SELECT_2 : 0);
    count = inb(port);
    count |= (uint16_t)inb(port) << 8;
    return (uint16_t)-count;
}

/* Read the free-running PIT channel with a serialized latch operation. */
static uint64_t pit_read(void)
{
    uint16_t cycles;
    uint64_t flags = get_rflags();

    disable_intr();
    if (__atomic_test_and_set(&pit_busy, __ATOMIC_ACQUIRE)) {
        if (flags & X86_EFLAGS_IF) enable_intr();
        return __atomic_load_n(&pit_cached, __ATOMIC_RELAXED);
    }

    cycles = pit_cycles(pit_port) + pit_offset;
    __atomic_store_n(&pit_cached, cycles, __ATOMIC_RELAXED);
    __atomic_clear(&pit_busy, __ATOMIC_RELEASE);
    if (flags & X86_EFLAGS_IF) enable_intr();
    return cycles;
}

/* Program a PIT channel as a periodic rate generator. */
static void pit_program(uint16_t port, uint16_t reload)
{
    outb(PIT_CONTROL, PIT_RATE_MODE | (port == PIT_CHANNEL_2 ? PIT_SELECT_2 : 0));
    outb(port, reload & 0xff);
    outb(port, reload >> 8);
}

/* Register PIT channel 0 as a fallback reference counter. */
void pit_register_clocksource(void)
{
    acpi_facp_t *facp = get_acpi_facp();
    if (pit_registered || (facp && facp->header.length >= offsetof(acpi_facp_t, reset_reg) && (facp->flags & (1U << 20)))) return;

    /* Binary mode 2, reload 65536. Wraps every 54.9 ms. */
    pit_program(PIT_CHANNEL_0, 0);
    pit_registered = clocksource_register(&pit_source, TIMER_NSEC_PER_SEC, PIT_TIMER_HZ);
}

/* Check whether the free-running clock occupies the speaker channel. */
bool pit_channel2_reserved(void)
{
    return pit_port == PIT_CHANNEL_2;
}

/* Check whether the programmed PIT channel is counting down. */
static bool pit_running(uint16_t port)
{
    uint16_t first = pit_cycles(port);

    for (unsigned i = 0; i < 4096; i++) {
        if (pit_cycles(port) != first) return true;
        cpu_relax();
    }
    return false;
}

/* Preserve the PIT clocksource on channel 2 before assigning channel 0 to IRQ 0. */
static bool pit_event_prepare(void)
{
    uint32_t reload = (PIT_TIMER_HZ + CONFIG_TIMER_HZ / 2) / CONFIG_TIMER_HZ;

    if (!pit_registered) pit_register_clocksource();
    if (!pit_registered || !reload || reload > UINT16_MAX || ioapic_route_pit() < 0) return false;
    if (clocksource_release(&pit_source)) {
        pit_registered = false;
    } else {
        uint8_t gate = inb(PIT_GATE);

        outb(PIT_GATE, (gate & ~2U) | 1U);
        pit_program(PIT_CHANNEL_2, 0);
        if (!pit_running(PIT_CHANNEL_2)) {
            outb(PIT_GATE, gate);
            return false;
        }
        pit_offset = pit_cycles(PIT_CHANNEL_0);
        pit_offset -= pit_cycles(PIT_CHANNEL_2);
        pit_port = PIT_CHANNEL_2;
    }
    pit_program(PIT_CHANNEL_0, (uint16_t)reload);
    return pit_running(PIT_CHANNEL_0);
}

/* Deliver periodic PIT interrupts to the boot CPU. */
static void pit_event_start(void)
{
    ioapic_timer_mask(0);
}

/* Mask the PIT interrupt without stopping the free-running clock. */
static void pit_event_stop(void)
{
    ioapic_timer_mask(1);
}

/* Broadcast global timer ticks and dispatch local scheduler accounting. */
__attribute__((used)) void timer_handle_frame(syscall_frame_t *frame)
{
    disable_intr();
    clockevent_rearm();
    if (clockevent_is_global() && !percpu_gs_cpu_id()) send_ipi_all(IRQ_0);
    send_eoi();
    nmi_log_flush();
    timer_tick(user_mode(frame));
    if (user_mode(frame)) (void)signal_deliver_if_pending(frame);
}

/* Assembly trampoline for timer_handle: saves all GPRs so signal delivery sees a complete frame. */
__asm__(".text\n"
        ".global timer_handle\n"
        ".type timer_handle, @function\n"
        "timer_handle:\n"
        "cld\n"
        "testb $3, 8(%rsp)\n"
        "jz 1f\n"
        "swapgs\n"
        "1:\n"
        "pushq %rax\n"
        "pushq %rbx\n"
        "pushq %rcx\n"
        "pushq %rdx\n"
        "pushq %rbp\n"
        "pushq %rsi\n"
        "pushq %rdi\n"
        "pushq %r8\n"
        "pushq %r9\n"
        "pushq %r10\n"
        "pushq %r11\n"
        "pushq %r12\n"
        "pushq %r13\n"
        "pushq %r14\n"
        "pushq %r15\n"
        "movq %rsp, %r12\n"
        "movq %r12, %rdi\n"
        "andq $-16, %rsp\n"
        "call timer_handle_frame\n"
        "movq %r12, %rsp\n"
        "popq %r15\n"
        "popq %r14\n"
        "popq %r13\n"
        "popq %r12\n"
        "popq %r11\n"
        "popq %r10\n"
        "popq %r9\n"
        "popq %r8\n"
        "popq %rdi\n"
        "popq %rsi\n"
        "popq %rbp\n"
        "popq %rdx\n"
        "popq %rcx\n"
        "popq %rbx\n"
        "popq %rax\n"
        "testb $3, 8(%rsp)\n"
        "jz 2f\n"
        "cli\n"
        "swapgs\n"
        "2:\n"
        "iretq\n"
        ".size timer_handle, .-timer_handle\n");

/* Initialize the monotonic clock, scheduler timer and wall clock. */
void clock_init(void)
{
    uint64_t seconds;

    pm_timer_init(get_acpi_facp());
    hpet_register_clocksource();
    if (!timer_monotonic_highres()) pit_register_clocksource();
    tsc_init();

    /* Early boot delays require a free-running counter. */
    if (!timer_monotonic_highres()) pit_register_clocksource();
    if (!timer_monotonic_highres()) panic("clocksource: no usable boot counter.");
    register_interrupt_handler(IRQ_0, (void *)timer_handle, 0, 0x8e);
    lapic_timer_init();
    hpet_register_clockevent();
    clockevent_register(&pit_event);
    if (!clockevent_select()) panic("clockevent: no usable scheduler timer.");
    clockevent_start();

    /* Initialize wall time from RTC seconds since the Unix epoch. */
    seconds = rtc_since_epoch();
    if (seconds <= INT64_MAX / TIMER_NSEC_PER_SEC) timer_realtime_set_ns(seconds * TIMER_NSEC_PER_SEC);
}
