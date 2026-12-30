/*
 *
 *      acpi.h
 *      Advanced configuration and power management interface header file
 *
 *      2025/2/16 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_ACPI_H_
#define INCLUDE_ACPI_H_

#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

#define load_table(tblname, func)                          \
    do {                                                   \
        void *tblname##_ptr = find_table(#tblname);        \
        if ((tblname##_ptr) != 0) (func)((tblname##_ptr)); \
    } while (0)

typedef struct {
        char     signature[4];
        uint32_t length;
        uint8_t  revision;
        uint8_t  checksum;
        char     oem_id[6];
        char     oem_table_id[8];
        uint32_t oem_revision;
        uint32_t creator_id;
        uint32_t creator_revision;
} acpi_sdt_header_t;

typedef struct {
        char     signature[8];      // Sign
        uint8_t  checksum;          // Checksum
        char     oem_id[6];         // OEM ID
        uint8_t  revision;          // Version
        uint32_t rsdt_address;      // V1: RSDT address (32-bit)
        uint32_t length;            // Structure length
        uint64_t xsdt_address;      // V2: XSDT address (64-bit)
        uint8_t  extended_checksum; // Extended Checksum
        uint8_t  reserved[3];       // Reserved Fields
} __attribute__((packed)) rsdp_t;

typedef struct {
        acpi_sdt_header_t header;
        uint32_t          PointerToOtherSDT;
} __attribute__((packed)) rsdt_t;

typedef struct {
        acpi_sdt_header_t header;
        uint64_t          PointerToOtherSDT;
} __attribute__((packed)) xsdt_t;

typedef struct {
        uint8_t  address_space;
        uint8_t  bit_width;
        uint8_t  bit_offset;
        uint8_t  access_size;
        uint64_t address;
} __attribute__((packed)) generic_address_t;

/* Find the corresponding ACPI table in SDT */
void *find_table(const char *name);

/* Initialize ACPI */
void acpi_init(void);

#endif // INCLUDE_ACPI_H_
