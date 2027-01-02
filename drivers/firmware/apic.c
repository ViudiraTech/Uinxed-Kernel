/*
 *
 *      apic.c
 *      Advanced programmable interrupt controller
 *
 *      2025/2/17 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/cpu/clock.h>
#include <arch/cpu/cpuid.h>
#include <arch/cpu/eflags.h>
#include <arch/misc/common.h>
#include <arch/tables/idt.h>
#include <drivers/firmware/apic.h>
#include <drivers/time/tsc.h>
#include <kernel/debug/debug.h>
#include <kernel/debug/deferlog.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/clockevent.h>
#include <kernel/timer/clocksource.h>
#include <libs/std/errno.h>
#include <mem/hhdm.h>

/* CPUID feature bits for the local APIC and x2APIC mode. */
#define CPUID_FEAT_EDX_APIC   (1 << 9)
#define CPUID_FEAT_ECX_X2APIC (1 << 21)

/* APIC mode and register mappings. */
int            x2apic_mode = -1; // -1 undetermined, 0 xAPIC, 1 x2APIC
pointer_cast_t lapic_ptr;
pointer_cast_t ioapic_ptr;

/* ACPI discovery log, I/O APIC timer route and local timer state. */
static deferlog_t apic_log;
static uint32_t   ioapic_gsi_base;
static uint32_t   pit_gsi = 2;
static uint16_t   pit_flags;
static int        timer_pin = -1;
static bool       deadline_supported;
static uint64_t   deadline_ticks;
static uint32_t   periodic_count;
static uint32_t   periodic_divider;

/* Local timer callbacks for the TSC-deadline and periodic LAPIC modes. */
static void deadline_rearm(void);
static void deadline_start(void);
static void deadline_stop(void);
static bool periodic_prepare(void);
static void periodic_start(void);
static void periodic_stop(void);

/* LAPIC TSC-deadline clockevent descriptor. */
static clockevent_t lapic_deadline_event = {
    .name   = "lapic-deadline",
    .rating = CLOCKEVENT_RATING_DEADLINE,
    .start  = deadline_start,
    .rearm  = deadline_rearm,
    .stop   = deadline_stop,
};

/* LAPIC periodic clockevent descriptor. */
static clockevent_t lapic_periodic_event = {
    .name    = "lapic-periodic",
    .rating  = CLOCKEVENT_RATING_PERIODIC,
    .prepare = periodic_prepare,
    .start   = periodic_start,
    .stop    = periodic_stop,
};

/* Turn off PIC */
void disable_pic(void)
{
    outb(0x21, 0xff);
    outb(0xa1, 0xff);
}

/* Check whether the I/O APIC can route legacy interrupts. */
int ioapic_available(void)
{
    return ioapic_ptr.ptr != NULL;
}

/* Write I/O APIC register */
void ioapic_write(uint32_t reg, uint32_t value)
{
    mmio_write32(ioapic_ptr.ptr, reg);
    pointer_cast_t reg_ptr;
    reg_ptr.val = ioapic_ptr.val + 0x10;
    mmio_write32(reg_ptr.ptr, value);
}

/* Read I/O APIC registers */
uint32_t ioapic_read(uint32_t reg)
{
    mmio_write32(ioapic_ptr.ptr, reg);
    pointer_cast_t reg_ptr;
    reg_ptr.val = ioapic_ptr.val + 0x10;
    return mmio_read32(reg_ptr.ptr);
}

/* Configuring I/O APIC interrupt routing */
void ioapic_add(ioapic_routing_t *routing)
{
    uint32_t ioredtbl = (uint32_t)(0x10 + (uint32_t)(routing->irq * 2));
    uint64_t redirect = routing->vector;
    redirect |= lapic_id() << 56;
    ioapic_write(ioredtbl, (uint32_t)redirect);
    ioapic_write(ioredtbl + 1, (uint32_t)(redirect >> 32));
}

/* Mask an I/O APIC interrupt routing entry (pair of ioapic_add) */
void ioapic_remove(ioapic_routing_t *routing)
{
    uint32_t ioredtbl = (uint32_t)(0x10 + (uint32_t)(routing->irq * 2));
    uint64_t redirect = ioapic_read(ioredtbl) | ((uint64_t)ioapic_read(ioredtbl + 1) << 32);
    redirect |= 0x10000ULL; // Interrupt Mask bit
    ioapic_write(ioredtbl, (uint32_t)redirect);
    ioapic_write(ioredtbl + 1, (uint32_t)(redirect >> 32));
}

/* Check whether an I/O APIC input is reserved for scheduler ticks. */
int ioapic_timer_reserved(uint32_t pin)
{
    return timer_pin >= 0 && pin == (uint32_t)timer_pin;
}

/* Route an unused timer input to the boot CPU and leave it masked. */
static int ioapic_timer_route(uint32_t gsi, uint16_t flags)
{
    uint32_t pin, reg, low, dest;

    if (!ioapic_available() || gsi < ioapic_gsi_base || timer_pin >= 0) return -ENODEV;
    pin = gsi - ioapic_gsi_base;
    if (pin > ((ioapic_read(1) >> 16) & 0xff) || 0x10 + (2ULL * pin) + 1 > UINT8_MAX) return -ENODEV;
    dest = lapic_id();
    if (dest >= 0xff) return -ENODEV;
    reg = 0x10 + (2 * pin);
    if (!(ioapic_read(reg) & IOAPIC_MASKED)) return -EBUSY;
    low = IRQ_0 | IOAPIC_MASKED;

    if ((flags & 3) == 3) low |= IOAPIC_ACTIVE_LOW;
    if ((flags & 12) == 12) low |= IOAPIC_LEVEL;
    ioapic_write(reg + 1, dest << 24);
    ioapic_write(reg, low);
    if ((ioapic_read(reg) & 0xff) != IRQ_0 || (ioapic_read(reg + 1) >> 24) != dest) return -ENODEV;
    timer_pin = (int)pin;

    return 0;
}

/* Reserve a non-ISA interrupt from the HPET comparator's route mask. */
int ioapic_route_hpet(uint32_t routes)
{
    for (int gsi = 31; gsi >= 16; gsi--) {
        if ((routes & (1U << gsi)) && !ioapic_timer_route(gsi, 0)) return gsi;
    }
    return -ENODEV;
}

/* Reserve the PIT interrupt using the firmware IRQ 0 override. */
int ioapic_route_pit(void)
{
    return ioapic_timer_route(pit_gsi, pit_flags);
}

/* Mask or unmask the selected global timer input. */
void ioapic_timer_mask(int masked)
{
    uint32_t reg, low;

    if (timer_pin < 0) return;
    reg = 0x10 + (2 * timer_pin);
    low = ioapic_read(reg);
    ioapic_write(reg, masked ? low | IOAPIC_MASKED : low & ~IOAPIC_MASKED);
}

/* Write local APIC register */
void lapic_write(uint32_t reg, uint32_t value)
{
    if (x2apic_mode > 0) {
        wrmsr(0x800 + (reg >> 4), value);
        return;
    }
    pointer_cast_t reg_ptr;
    reg_ptr.val = (lapic_ptr.val + reg);
    mmio_write32(reg_ptr.ptr, value);
}

/* Read local APIC register */
uint32_t lapic_read(uint32_t reg)
{
    if (x2apic_mode > 0) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    pointer_cast_t reg_ptr;
    reg_ptr.val = lapic_ptr.val + reg;
    return mmio_read32(reg_ptr.ptr);
}

/* Get the local APIC ID of the current processor */
uint64_t lapic_id(void)
{
    if (x2apic_mode > 0) return rdmsr(0x800 + (LAPIC_REG_ID >> 4));

    /* Must be shifted to the right by 24 bits (refer to the Intel SDM Vol.3 Chapter.12.4.6) */
    return lapic_read(LAPIC_REG_ID) >> 24;
}

/* Detect the local APIC mode and resolve the xAPIC register mapping. */
static int lapic_detect(void)
{
    uint32_t eax, ebx, ecx, edx;
    uint64_t base;
    bool     x2apic;

    cpuid(1, &eax, &ebx, &ecx, &edx);
    if (!(edx & CPUID_FEAT_EDX_APIC)) return -ENODEV;

    base   = rdmsr(MSR_IA32_APIC_BASE);
    x2apic = (ecx & CPUID_FEAT_ECX_X2APIC) && (base & APIC_BASE_X2APIC);
    if (!x2apic && !lapic_ptr.ptr) {
        if (!(base & APIC_BASE_ADDR_MASK)) return -ENODEV;
        lapic_ptr.ptr = phys_to_virt(base & APIC_BASE_ADDR_MASK);
        plogk("apic: Local APIC mapped at %p (base address from CPU register)\n", lapic_ptr.ptr);
    }
    if (!(base & APIC_BASE_ENABLED)) wrmsr(MSR_IA32_APIC_BASE, base | APIC_BASE_ENABLED);

    x2apic_mode        = x2apic;
    deadline_supported = (ecx & (1U << 24)) != 0;
    plogk("apic: Local APIC: %s\n", x2apic_mode ? "x2APIC" : "xAPIC");
    return 0;
}

/* Enable the local APIC on the calling CPU. */
void local_apic_init(void)
{
    lapic_write(LAPIC_REG_SPURIOUS, 0xff | 1 << 8);

    /*
     * Mask the external LVT entries (LINT0=0x350, LINT1=0x370).  On reset
     * LINT1 is programmed for NMI delivery; if the pin floats or a device
     * asserts it, a spurious NMI fires (observed as a "Kernel fatal error:
     * NMI" panic as soon as userspace starts and devices go active).  The
     * TLB-shootdown NMI used by flush_tlb_all() is delivered through the
     * ICR, not these pins, so masking them is safe.
     */
    lapic_write(0x350, 1U << 16); // LVT LINT0: masked
    lapic_write(0x370, 1U << 16); // LVT LINT1: masked

    /* Mask timer interrupts until the tick vector is installed. */
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_MASKED);
}

/* Set the TSC deadline for the next scheduler tick. */
static void deadline_rearm(void)
{
    wrmsr(MSR_IA32_TSC_DEADLINE, rdtsc_serialized() + deadline_ticks);
}

/* Enable TSC-deadline mode and arm the first tick. */
static void deadline_start(void)
{
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_TSC_DEADLINE);

    /* Order the xAPIC MMIO mode change before the deadline MSR write. */
    if (!x2apic_mode) __asm__ volatile("mfence" ::: "memory");
    deadline_rearm();
}

/* Cancel the TSC deadline and mask the local timer interrupt. */
static void deadline_stop(void)
{
    wrmsr(MSR_IA32_TSC_DEADLINE, 0);
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_TSC_DEADLINE | APIC_LVT_MASKED);
}

/* Start the periodic LAPIC timer with the calibrated reload count. */
static void periodic_start(void)
{
    lapic_write(LAPIC_REG_TIMER_DIV, periodic_divider);
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_PERIODIC);
    lapic_write(LAPIC_REG_TIMER_INITCNT, periodic_count);
}

/* Stop the LAPIC down-counter and mask its interrupt. */
static void periodic_stop(void)
{
    lapic_write(LAPIC_REG_TIMER_INITCNT, 0);
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_MASKED);
}

/* Return elapsed LAPIC timer cycles since the calibration counter started. */
static uint64_t lapic_elapsed(void)
{
    return UINT32_MAX - lapic_read(LAPIC_REG_TIMER_CURCNT);
}

/* Calibrate the periodic LAPIC down-counter at two divider settings. */
static bool periodic_prepare(void)
{
    lapic_write(LAPIC_REG_TIMER, IRQ_0 | APIC_LVT_MASKED);
    for (unsigned i = 0; i < 2; i++) {
        uint64_t hz, count;

        /* Include the PIT as a final reference when retrying at a lower rate. */
        if (i) pit_register_clocksource();
        periodic_divider = i ? LAPIC_DIVIDE_16 : LAPIC_DIVIDE_1;
        lapic_write(LAPIC_REG_TIMER_DIV, periodic_divider);
        lapic_write(LAPIC_REG_TIMER_INITCNT, UINT32_MAX);
        hz = clocksource_calibrate("lapic", lapic_elapsed);
        periodic_stop();

        count = (hz + CONFIG_TIMER_HZ / 2) / CONFIG_TIMER_HZ;
        if (!count || count > UINT32_MAX) continue;
        periodic_count = (uint32_t)count;
        return true;
    }
    return false;
}

/* Register the local timer modes supported by the boot CPU. */
void lapic_timer_init(void)
{
    deadline_ticks = tsc_deadline_frequency() / CONFIG_TIMER_HZ;
    if (deadline_supported && deadline_ticks) clockevent_register(&lapic_deadline_event);
    clockevent_register(&lapic_periodic_event);
}

/* Initialize I/O APIC */
void io_apic_init(void)
{
    ioapic_routing_t *ioapic_router[] = {
        /* Global timer routes are installed only for the selected clockevent. */
        &(ioapic_routing_t) {IRQ_1,  1 }, // Keyboard IRQ_1 = 33
        &(ioapic_routing_t) {IRQ_3,  3 }, // Serial COM2/COM4 IRQ_3 = 35
        &(ioapic_routing_t) {IRQ_4,  4 }, // Serial COM1/COM3 IRQ_4 = 36
        &(ioapic_routing_t) {IRQ_6,  6 }, // Floppy disk controller IRQ_6 = 38
        &(ioapic_routing_t) {IRQ_12, 12}, // Mouse IRQ_12 = 44
        &(ioapic_routing_t) {IRQ_14, 14}, // IDE0 IRQ_14 = 46
        &(ioapic_routing_t) {IRQ_15, 15}, // IDE1 IRQ_15 = 47
        0,
    };
    ioapic_routing_t **routing = ioapic_router;

    while (*routing != 0) {
        ioapic_add(*routing);
        plogk("apic: IOAPIC has set up routing from Vector %03d --> IRQ %03d\n", (*routing)->vector, (*routing)->irq);
        routing++;
    }
}

/* Send EOI signal */
void send_eoi(void)
{
    lapic_write(0xb0, 0);
}

/* Send interrupt handling instruction */
void send_ipi(uint32_t apic_id, uint32_t command)
{
    /*
     * xAPIC's destination and command live in two separate ICR MMIO
     * registers.  An interrupt nested between those writes can issue a
     * second IPI on this CPU and pair the first destination with the second
     * command.  That becomes frequent with reschedule and TLB-shootdown IPIs
     * on larger systems.  The ICR is per-local-APIC, so local IRQ exclusion
     * is sufficient and avoids a global cross-CPU lock.
     */
    uint64_t rflags = get_rflags();
    disable_intr();

    if (x2apic_mode > 0) {
        /*
         * IA32_X2APIC_ICR carries the complete 32-bit destination in
         * bits 63:32.  Limiting it to four bits routes an IPI for APIC IDs
         * 16, 32, ... to the wrong logical CPU (or to nobody), which makes
         * the TLB shootdown wait forever on larger SMP machines.
         */
        wrmsr(0x800 + (APIC_ICR_LOW >> 4), ((uint64_t)apic_id << 32) | command);
    } else {
        lapic_write(APIC_ICR_HIGH, apic_id << 24);
        lapic_write(APIC_ICR_LOW, command);
    }

    int tout = 1000000;
    while (lapic_read(APIC_ICR_LOW) & (1 << 12)) {
        if (--tout <= 0) {
            plogk("apic: IPI to APIC %u still pending (ICR=0x%x)\n", apic_id, command);
            break;
        }
    }
    if (rflags & X86_EFLAGS_IF) enable_intr();
}

/* Discover local and I/O APIC mappings from the MADT. */
void apic_madt(madt_t *madt)
{
    uint8_t *entries_base;
    size_t   entries_len, current = 0;

    if (!madt || madt->header.length < offsetof(madt_t, entries)) return;
    pit_gsi = 0; // ISA IRQ 0 uses GSI 0 unless the MADT overrides it.

    if (madt->local_apic_address) lapic_ptr.ptr = phys_to_virt(madt->local_apic_address);
    deferlog_write(&apic_log, "apic: Local APIC base %p\n", lapic_ptr.ptr);

    /*
     * Entries start right after the fixed 44-byte MADT header; the fake
     * `void *entries` member is only there to anchor them, so never use
     * sizeof(madt_t) (52) or the last entry would be skipped.
     */
    entries_base = (uint8_t *)&madt->entries;
    entries_len  = madt->header.length - offsetof(madt_t, entries);
    while (entries_len - current >= sizeof(madt_header_t)) {
        madt_header_t *header = (madt_header_t *)(entries_base + current);
        if (header->length < sizeof(*header) || header->length > entries_len - current) break;
        switch (header->entry_type) {
            case MADT_APIC_LOCAL_CPU : {
                madt_local_apic_t *cpu = (madt_local_apic_t *)header;
                if (header->length < sizeof(*cpu)) break;
                deferlog_write(&apic_log, "apic: Local APIC id %03u, ACPI processor uid %03u, Flags %x\n", cpu->local_apic_id, cpu->acpi_processor_uid, cpu->flags);
                break;
            }
            case MADT_APIC_IO : {
                madt_io_apic_t *ioapic = (madt_io_apic_t *)header;
                if (header->length < sizeof(*ioapic) || !ioapic->address) break;
                if (!ioapic_ptr.ptr || ioapic->gsib < ioapic_gsi_base) {
                    ioapic_ptr.ptr  = phys_to_virt(ioapic->address);
                    ioapic_gsi_base = ioapic->gsib;
                }
                deferlog_write(&apic_log, "apic: IOAPIC found at %p\n", phys_to_virt(ioapic->address));
                break;
            }
            case MADT_APIC_LOCAL_ADDR : {
                madt_local_apic_addr_t *addr = (madt_local_apic_addr_t *)header;
                if (header->length < sizeof(*addr) || !addr->address) break;
                lapic_ptr.ptr = phys_to_virt(addr->address);
                deferlog_write(&apic_log, "apic: Local APIC base is overwritten as %p\n", lapic_ptr.ptr);
                break;
            }
            case MADT_APIC_LOCAL_X2_CPU : {
                madt_local_x2_cpu_t *x2cpu = (madt_local_x2_cpu_t *)header;
                if (header->length < sizeof(*x2cpu)) break;
                deferlog_write(&apic_log, "apic: Local X2 APIC id %03u, ACPI processor uid %03u, Flags %x\n", x2cpu->local_x2_apic_id, x2cpu->acpi_processor_uid, x2cpu->flags);
                break;
            }
            case MADT_APIC_IO_INT : {
                madt_io_apic_int_t *int_override = (madt_io_apic_int_t *)header;
                if (header->length < sizeof(*int_override)) break;
                if (!int_override->bus && !int_override->source) {
                    pit_gsi   = int_override->global_system_interrupt;
                    pit_flags = int_override->flags;
                }
                deferlog_write(&apic_log, "apic: IO/APIC interrupt source override: bus %u, source %u -> GSI %u, flags %x\n", int_override->bus, int_override->source,
                               int_override->global_system_interrupt, int_override->flags);
                break;
            }
            case MADT_APIC_IO_NMI : {
                madt_io_apic_nmi_t *nmi = (madt_io_apic_nmi_t *)header;
                if (header->length < sizeof(*nmi)) break;
                deferlog_write(&apic_log, "apic: IO/APIC NMI: ACPI processor uid %u, flags %x, LINT %u\n", nmi->acpi_processor_uid, nmi->flags, nmi->lint);
                break;
            }
            default :
                /* Unhandled MADT entry type (Maybe it's reserved) */
                break;
        }
        current += header->length;
    }
}

/* Initialize the boot CPU's local APIC and configure I/O APIC routing. */
void apic_init(void)
{
    bool legacy = !lapic_ptr.ptr && !ioapic_ptr.ptr;

    deferlog_print(&apic_log);
    if (lapic_detect() < 0) panic("apic: no local APIC available.");

    disable_pic();
    local_apic_init();

    /* Check the PC-compatible I/O APIC version and redirection table size. */
    if (legacy) {
        uint32_t version;
        ioapic_ptr.ptr = phys_to_virt(IOAPIC_DEFAULT_BASE);
        version        = ioapic_read(1);
        if (!(version & 0xff) || (version & 0xff) == 0xff || ((version >> 16) & 0xff) < 15) ioapic_ptr.ptr = NULL;
    }
    if (ioapic_available())
        io_apic_init();
    else
        plogk("apic: IOAPIC not found, legacy IRQ routing unavailable.\n");
}
