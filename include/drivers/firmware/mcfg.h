/*
 *
 *      mcfg.h
 *      Memory-mapped configuration table header file
 *
 *      2025/5/25 By W9pi3cZ1
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_MCFG_H_
#define INCLUDE_MCFG_H_

#include <drivers/firmware/acpi.h>

typedef struct {
        uint64_t base_addr;
        uint16_t segment;
        uint8_t  start_bus;
        uint8_t  end_bus;
        uint32_t reserved;
} __attribute__((packed)) mcfg_entry_t;

typedef struct {
        acpi_sdt_header_t header;
        char              reserved[8];
        mcfg_entry_t      entries[]; // Length is dynamic
} __attribute__((packed)) mcfg_info_t;

typedef struct {
        mcfg_info_t *mcfg;
        size_t       count;
        int          enabled;
} mcfg_t;

/* MCFG initialization */
void mcfg_init(mcfg_info_t *mcfg);

/* Get the MCFG structure */
mcfg_info_t *get_acpi_mcfg(void);

#endif // INCLUDE_MCFG_H_
