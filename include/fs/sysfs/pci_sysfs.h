/*
 *
 *      pci_sysfs.h
 *      PCI bus and device sysfs integration header
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_PCI_SYSFS_H_
#define INCLUDE_PCI_SYSFS_H_

#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

/* Register /sys/bus/pci/ and /sys/devices/pci* topology. */
#if CONFIG_SYSFS
struct device;
void           pci_sysfs_init(void);
struct device *pci_sysfs_find_device(uint16_t domain, uint8_t bus, uint8_t dev, uint8_t func);
#else
static inline void           pci_sysfs_init(void) {}
static inline struct device *pci_sysfs_find_device(uint16_t domain, uint8_t bus, uint8_t dev, uint8_t func)
{
    (void)domain;
    (void)bus;
    (void)dev;
    (void)func;
    return NULL;
}
#endif

#endif // INCLUDE_PCI_SYSFS_H_
