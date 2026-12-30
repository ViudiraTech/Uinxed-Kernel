/*
 *
 *      acpi.c
 *      Advanced configuration and power management interface
 *
 *      2025/2/16 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <boot/limine.h>
#include <drivers/firmware/acpi.h>
#include <drivers/firmware/apic.h>
#include <drivers/firmware/bgrt.h>
#include <drivers/firmware/event.h>
#include <drivers/firmware/facp.h>
#include <drivers/firmware/hpet.h>
#include <drivers/firmware/mcfg.h>
#include <kernel/debug/printk.h>
#include <kernel/uinxed.h>
#include <mem/hhdm.h>

xsdt_t *xsdt = 0;
rsdt_t *rsdt = 0;

/* Resolve the RSDT/XSDT from the RSDP if it has not been mapped yet. */
static int acpi_map_sdt(void)
{
    if (xsdt || rsdt) return 0;
    if (!rsdp_request.response || !rsdp_request.response->address) return -1;

    rsdp_t *rsdp = (rsdp_t *)rsdp_request.response->address;
    if (rsdp->revision >= 2) {
        if (!rsdp->xsdt_address) return -1;
        pointer_cast_t xsdt_ptr = {.val = rsdp->xsdt_address};
        xsdt                    = (xsdt_t *)phys_to_virt(xsdt_ptr.val);
    } else {
        if (!rsdp->rsdt_address) return -1;
        pointer_cast_t rsdt_ptr = {.val = rsdp->rsdt_address};
        rsdt                    = (rsdt_t *)phys_to_virt(rsdt_ptr.val);
    }
    return 0;
}

/* Find an ACPI table by signature in the RSDT or XSDT. */
void *find_table(const char *name)
{
    if (acpi_map_sdt() != 0) {
        plogk("acpi: No RSDT/XSDT available.\n");
        return 0;
    }

    int      use_xsdt = xsdt != 0;
    uint32_t len      = use_xsdt ? xsdt->header.length : rsdt->header.length;
    if (len < sizeof(acpi_sdt_header_t)) {
        plogk("acpi: Bogus SDT length %u\n", len);
        return 0;
    }

    const uint32_t entry_size  = use_xsdt ? 8 : 4;
    const uint32_t entry_count = (len - sizeof(acpi_sdt_header_t)) / entry_size;
    const char    *entry_base  = (char *)(use_xsdt ? (void *)xsdt : (void *)rsdt) + sizeof(acpi_sdt_header_t);
    const uint32_t target_sig  = *(const uint32_t *)name;

    for (uint32_t i = 0; i < entry_count; i++) {
        uint64_t           phys_addr = (entry_size == 8) ? ((const uint64_t *)entry_base)[i] : ((const uint32_t *)entry_base)[i];
        acpi_sdt_header_t *header    = (acpi_sdt_header_t *)phys_to_virt(phys_addr);
        if (*(const uint32_t *)header->signature == target_sig) return header;
    }
    return 0;
}

/* List all ACPI tables in the RSDT/XSDT along with their headers. */
static void list_acpi_tables(void)
{
    int use_xsdt = xsdt != 0;
    if (!use_xsdt && !rsdt) {
        plogk("acpi: No RSDT/XSDT available.\n");
        return;
    }

    uint32_t len = use_xsdt ? xsdt->header.length : rsdt->header.length;
    if (len < sizeof(acpi_sdt_header_t)) {
        plogk("acpi: Bogus SDT length %u\n", len);
        return;
    }

    const uint32_t entry_size  = use_xsdt ? 8 : 4;
    const uint32_t entry_count = (len - sizeof(acpi_sdt_header_t)) / entry_size;
    const char    *entry_base  = (char *)(use_xsdt ? (void *)xsdt : (void *)rsdt) + sizeof(acpi_sdt_header_t);

    for (uint32_t i = 0; i < entry_count; i++) {
        uint64_t           phys_addr  = (entry_size == 8) ? ((const uint64_t *)entry_base)[i] : ((const uint32_t *)entry_base)[i];
        acpi_sdt_header_t *header     = (acpi_sdt_header_t *)phys_to_virt(phys_addr);
        char               sig[5]     = {0};
        char               oem_id[7]  = {0};
        char               oem_tab[9] = {0};

        for (int j = 0; j < 4; j++) sig[j] = header->signature[j];
        for (int j = 0; j < 6; j++) oem_id[j] = header->oem_id[j];
        for (int j = 0; j < 8; j++) oem_tab[j] = header->oem_table_id[j];

        plogk("acpi: Table %s at %p (v%02u %-6s %-8s %08u)\n", sig, header, header->revision, oem_id, oem_tab, header->oem_revision);
    }
}

/* Initialize ACPI */
void acpi_init(void)
{
    if (!rsdp_request.response || !rsdp_request.response->address) {
        plogk("acpi: RSDP not found.\n");
        return;
    }
    rsdp_t *rsdp = (rsdp_t *)rsdp_request.response->address;

    plogk("acpi: Version %s\n", rsdp->revision ? "2.0+" : "1.0");
    plogk("acpi: RSDP found at %p\n", rsdp);

    if (rsdp->revision >= 2) {
        if (!rsdp->xsdt_address) {
            plogk("acpi: XSDT pointer in RSDP is null.\n");
            return;
        }
        pointer_cast_t xsdt_ptr = {.val = rsdp->xsdt_address};
        xsdt                    = (xsdt_t *)phys_to_virt(xsdt_ptr.val);
        plogk("acpi: XSDT found at %p\n", xsdt);
    } else {
        if (!rsdp->rsdt_address) {
            plogk("acpi: RSDT pointer in RSDP is null.\n");
            return;
        }
        pointer_cast_t rsdt_ptr = {.val = rsdp->rsdt_address};
        rsdt                    = (rsdt_t *)phys_to_virt(rsdt_ptr.val);
        plogk("acpi: RSDT found at %p\n", rsdt);
    }

    list_acpi_tables();
    load_table(HPET, hpet_init);
    load_table(APIC, apic_init);
    load_table(FACP, facp_init);
    load_table(MCFG, mcfg_init);
    load_table(BGRT, bgrt_init);
    acpi_event_init();
}
