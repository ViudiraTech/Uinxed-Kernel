/*
 *
 *      event.h
 *      ACPI event subsystem header file
 *
 *      2026/7/20 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_EVENT_H_
#define INCLUDE_EVENT_H_

#include <libs/std/stdint.h>

/* ACPI fixed event IDs */
#define ACPI_EVENT_POWER_BUTTON 0
#define ACPI_EVENT_SLEEP_BUTTON 1
#define ACPI_EVENT_RTC          2

/* PM1 status register bit definitions */
#define ACPI_PM1_STS_PWRBTN (1 << 8)
#define ACPI_PM1_STS_SLPBTN (1 << 9)
#define ACPI_PM1_STS_RTC    (1 << 10)

/* PM1 enable register bit definitions */
#define ACPI_PM1_EN_PWRBTN (1 << 8)
#define ACPI_PM1_EN_SLPBTN (1 << 9)
#define ACPI_PM1_EN_RTC    (1 << 10)

/* Generic ACPI event callback */
typedef void (*acpi_event_callback_t)(void *context);

/* Read PM1 status register */
uint16_t acpi_pm1_status(void);

/* Read PM1 enable register */
uint16_t acpi_pm1_enable(void);

/* Write PM1 status register (write-1-to-clear) */
void acpi_pm1_status_clear(uint16_t bits);

/* Write PM1 enable register */
void acpi_pm1_enable_set(uint16_t bits);

/* Initialize SCI interrupt handler and register fixed-event callbacks */
int acpi_sci_init(void);

/* Read GPE status register (returns raw 8-bit value at the given GPE block index) */
uint8_t acpi_gpe_status(uint8_t block_index);

/* Clear pending GPE by writing status bit */
void acpi_gpe_status_clear(uint8_t block_index, uint8_t bit);

/* Register a callback for a fixed ACPI event */
int acpi_register_fixed_event(uint8_t event, acpi_event_callback_t handler, void *context);

/* Register a callback for a GPE number (0-255) */
int acpi_register_gpe(uint8_t gpe_number, acpi_event_callback_t handler, void *context);

/* Poll for and dispatch pending ACPI events (can be called from idle) */
void acpi_event_poll(void);

/* Initialize ACPI event subsystem (SCI + GPE + power button) */
void acpi_event_init(void);

#endif // INCLUDE_EVENT_H_
