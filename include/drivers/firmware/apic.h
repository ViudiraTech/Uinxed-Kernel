/*
 *
 *      apic.h
 *      Advanced programmable interrupt controller header files
 *
 *      2025/2/17 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_APIC_H_
#define INCLUDE_APIC_H_

#include <drivers/firmware/acpi.h>

#define IOAPIC_DEFAULT_BASE 0xfec00000U

#define IOAPIC_ACTIVE_LOW (1U << 13)
#define IOAPIC_LEVEL      (1U << 15)
#define IOAPIC_MASKED     (1U << 16)

#define MSR_IA32_APIC_BASE  0x1b
#define APIC_BASE_ENABLED   (1ULL << 11)
#define APIC_BASE_X2APIC    (1ULL << 10)
#define APIC_BASE_ADDR_MASK 0x000ffffffffff000ULL

#define MADT_APIC_LOCAL_CPU    0x00
#define MADT_APIC_IO           0x01
#define MADT_APIC_IO_INT       0x02
#define MADT_APIC_IO_NMI       0x03
#define MADT_APIC_LOCAL_NMI    0x04
#define MADT_APIC_LOCAL_ADDR   0x05
#define MADT_APIC_LOCAL_X2_CPU 0x09

#define LAPIC_REG_ID            0x20
#define LAPIC_REG_TIMER_CURCNT  0x390
#define LAPIC_REG_TIMER_INITCNT 0x380
#define LAPIC_REG_TIMER         0x320
#define LAPIC_REG_SPURIOUS      0xf0
#define LAPIC_REG_TIMER_DIV     0x3e0

#define LAPIC_DIVIDE_1  0x0b
#define LAPIC_DIVIDE_16 0x03

#define APIC_LVT_MASKED       (1U << 16)
#define APIC_LVT_PERIODIC     (1U << 17)
#define APIC_LVT_TSC_DEADLINE (1U << 18)

#define MSR_IA32_TSC_DEADLINE 0x6e0

#define APIC_ICR_LOW  0x300
#define APIC_ICR_HIGH 0x310

#define IPI_RESCHEDULE    0x52
#define IPI_HALT          0x53
#define IPI_TLB_SHOOTDOWN 0x54
#define IPI_PANIC         0x55

#define IPI_FIXED         0x0
#define IPI_LOWEST        0x100
#define IPI_SMI           0x200
#define IPI_NMI           0x400
#define IPI_REMOTE        0x4000
#define IPI_EDGE          0x8000
#define IPI_DEASSERT      0x0
#define IPI_ASSERT        0x4000
#define IPI_PHYSICAL      0x0
#define IPI_LOGICAL       0x800
#define APIC_ICR_INIT     0x4500
#define APIC_ICR_STARTUP  0x4600
#define APIC_ICR_PHYSICAL 0x0

typedef struct {
        acpi_sdt_header_t header;
        uint32_t          local_apic_address;
        uint32_t          flags;
        void             *entries;
} __attribute__((packed)) madt_t;

typedef struct {
        uint8_t entry_type;
        uint8_t length;
} __attribute__((packed)) madt_header_t;

typedef struct {
        madt_header_t header;
        uint8_t       apic_id;
        uint8_t       reserved;
        uint32_t      address;
        uint32_t      gsib;
} __attribute__((packed)) madt_io_apic_t;

typedef struct {
        madt_header_t header;
        uint8_t       acpi_processor_uid;
        uint8_t       local_apic_id;
        uint32_t      flags;
} __attribute__((packed)) madt_local_apic_t;

typedef struct {
        madt_header_t header;
        uint16_t      reserved;
        uint64_t      address;
} __attribute__((packed)) madt_local_apic_addr_t;

typedef struct {
        madt_header_t header;
        uint16_t      reserved;
        uint32_t      local_x2_apic_id;
        uint32_t      flags;
        uint32_t      acpi_processor_uid;
} __attribute__((packed)) madt_local_x2_cpu_t;

typedef struct {
        madt_header_t header;
        uint8_t       bus;
        uint8_t       source;
        uint32_t      global_system_interrupt;
        uint16_t      flags;
} __attribute__((packed)) madt_io_apic_int_t;

typedef struct {
        madt_header_t header;
        uint8_t       acpi_processor_uid;
        uint16_t      flags;
        uint8_t       lint;
} __attribute__((packed)) madt_io_apic_nmi_t;

typedef struct {
        uint8_t  vector;
        uint32_t irq;
} ioapic_routing_t;

/* Turn off PIC */
void disable_pic(void);

/* Check whether the I/O APIC can route legacy interrupts. */
int ioapic_available(void);

/* Write I/O APIC register */
void ioapic_write(uint32_t reg, uint32_t value);

/* Read I/O APIC registers */
uint32_t ioapic_read(uint32_t reg);

/* Configuring I/O APIC interrupt routing */
void ioapic_add(ioapic_routing_t *routing);

/* Mask an I/O APIC interrupt routing entry (pair of ioapic_add) */
void ioapic_remove(ioapic_routing_t *routing);

/* Check whether an I/O APIC input is reserved for scheduler ticks. */
int ioapic_timer_reserved(uint32_t pin);

/* Reserve a non-ISA interrupt from the HPET comparator's route mask. */
int ioapic_route_hpet(uint32_t routes);

/* Reserve the PIT interrupt using the firmware IRQ 0 override. */
int ioapic_route_pit(void);

/* Mask or unmask the selected global timer input. */
void ioapic_timer_mask(int masked);

/* Write local APIC register */
void lapic_write(uint32_t reg, uint32_t value);

/* Read local APIC register */
uint32_t lapic_read(uint32_t reg);

/* Get the local APIC ID of the current processor */
uint64_t lapic_id(void);

/* Enable the local APIC on the calling CPU. */
void local_apic_init(void);

/* Register the local timer modes supported by the boot CPU. */
void lapic_timer_init(void);

/* Initialize I/O APIC */
void io_apic_init(void);

/* Send EOI signal */
void send_eoi(void);

/* Send interrupt handling instruction */
void send_ipi(uint32_t apic_id, uint32_t command);

/* Discover local and I/O APIC mappings from the MADT. */
void apic_madt(madt_t *madt);

/* Initialize the boot CPU's local APIC and configure I/O APIC routing. */
void apic_init(void);

#endif // INCLUDE_APIC_H_
