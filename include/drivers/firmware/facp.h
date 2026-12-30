/*
 *
 *      facp.h
 *      Fixed ACPI description table header file
 *
 *      2025/2/16 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_FACP_H_
#define INCLUDE_FACP_H_

#include <drivers/firmware/acpi.h>

typedef struct {
        uint8_t  signature[4];
        uint32_t length;
        uint8_t  revision;
        uint8_t  checksum;
        uint8_t  oem_id[6];
        uint8_t  oem_tableid[8];
        uint32_t oem_revision;
        uint32_t creator_id;
        uint8_t  definition_block;
} __attribute__((packed)) dsdt_table_t;

typedef struct {
        acpi_sdt_header_t header;
        uint32_t          firmware_ctrl;
        uint32_t          dsdt;
        uint8_t           reserved;
        uint8_t           preferred_pm_profile;
        uint16_t          sci_int;
        uint32_t          smi_cmd;
        uint8_t           acpi_enable;
        uint8_t           acpi_disable;
        uint8_t           s4bios_req;
        uint8_t           pstate_cnt;
        uint32_t          pm1a_evt_blk;
        uint32_t          pm1b_evt_blk;
        uint32_t          pm1a_cnt_blk;
        uint32_t          pm1b_cnt_blk;
        uint32_t          pm2_cnt_blk;
        uint32_t          pm_tmr_blk;
        uint32_t          gpe0_blk;
        uint32_t          gpe1_blk;
        uint8_t           pm1_evt_len;
        uint8_t           pm1_cnt_len;
        uint8_t           pm2_cnt_len;
        uint8_t           pm_tmr_len;
        uint8_t           gpe0_blk_len;
        uint8_t           gpe1_blk_len;
        uint8_t           gpe1_base;
        uint8_t           cst_cnt;
        uint16_t          p_lvl2_lat;
        uint16_t          p_lvl3_lat;
        uint16_t          flush_size;
        uint16_t          flush_stride;
        uint8_t           duty_offset;
        uint8_t           duty_width;
        uint8_t           day_alrm;
        uint8_t           mon_alrm;
        uint8_t           century;
        uint16_t          iapc_boot_arch;
        uint8_t           reserved2;
        uint32_t          flags;
        generic_address_t reset_reg;
        uint8_t           reset_value;
        uint8_t           reserved3[3];
        uint64_t          x_firmware_ctrl;
        uint64_t          x_dsdt;
        generic_address_t x_pm1a_evt_blk;
        generic_address_t x_pm1b_evt_blk;
        generic_address_t x_pm1a_cnt_blk;
        generic_address_t x_pm1b_cnt_blk;
        generic_address_t x_pm2_cnt_blk;
        generic_address_t x_pm_tmr_blk;
        generic_address_t x_gpe0_blk;
        generic_address_t x_gpe1_blk;
} __attribute__((packed)) acpi_facp_t;

/* Initialize facp */
void facp_init(acpi_facp_t *facp0);

/* Get the FACP structure */
acpi_facp_t *get_acpi_facp(void);

/* Reboot via ACPI reset register, with 8042/0xCF9 fallbacks; never returns */
__attribute__((noreturn)) void power_reset(void);

/* Power off via ACPI S5 sleep state; never returns (halts if ACPI is unusable) */
__attribute__((noreturn)) void power_off(void);

/* Obtain ACPI major version */
uint8_t get_acpi_version_major(void);

/* Obtain ACPI minor version */
uint16_t get_acpi_version_minor(void);

#endif // INCLUDE_FACP_H_
