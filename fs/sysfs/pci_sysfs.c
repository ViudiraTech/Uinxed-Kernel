/*
 *
 *      pci_sysfs.c
 *      PCI bus and device sysfs integration
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/base/device.h>
#include <drivers/bus/pci.h>
#include <fs/sysfs/pci_sysfs.h>
#include <libs/std/errno.h>
#include <libs/std/stdlib.h>
#include <libs/util/byteorder.h>
#include <mem/heap.h>

#if CONFIG_SYSFS

/* Per-device private data */
typedef struct pci_sysfs_dev {
        pci_device_cache_t           *cache;
        struct bin_attribute          config;
        struct bin_attribute         *config_attrs[2];
        struct attribute_group        config_group;
        const struct attribute_group *groups[3];
} pci_sysfs_dev_t;

typedef struct pci_sysfs_entry {
        uint16_t                domain;
        uint8_t                 bus;
        uint8_t                 slot;
        uint8_t                 func;
        struct device          *dev;
        struct pci_sysfs_entry *next;
} pci_sysfs_entry_t;

static pci_sysfs_entry_t *pci_sysfs_entries;

/* Expose raw little-endian bytes, including unaligned pread() requests. */
static ssize_t pci_config_read(struct kobject *kobj, struct bin_attribute *attr, char *buffer, int64_t pos, size_t count)
{
    struct device   *dev = container_of(kobj, struct device, kobj);
    pci_sysfs_dev_t *psd = dev->driver_data;
    if (!psd || !psd->cache) return -ENODEV;
    if (pos < 0) return -EINVAL;
    if ((uint64_t)pos >= attr->size) return 0;
    size_t offset = (size_t)pos;
    count         = MIN(count, attr->size - offset);

    size_t copied = 0;
    while (copied < count) {
        pci_device_reg_t reg   = {.parent = psd->cache, .offset = (uint32_t)(offset & ~(size_t)3)};
        uint32_t         value = read_pci(reg);
        size_t           byte  = offset & 3;
        size_t           chunk = MIN(count - copied, 4 - byte);
        if (chunk == 4) {
            store_le32(buffer + copied, value);
        } else {
            for (size_t i = 0; i < chunk; i++) buffer[copied + i] = (char)(value >> ((byte + i) * 8));
        }
        copied += chunk;
        offset += chunk;
    }
    return (ssize_t)copied;
}

/* Split arbitrary pwrite() requests into naturally aligned hardware accesses. */
static ssize_t pci_config_write(struct kobject *kobj, struct bin_attribute *attr, char *buffer, int64_t pos, size_t count)
{
    struct device   *dev = container_of(kobj, struct device, kobj);
    pci_sysfs_dev_t *psd = dev->driver_data;
    if (!psd || !psd->cache) return -ENODEV;
    if (pos < 0) return -EINVAL;
    if ((uint64_t)pos >= attr->size) return 0;
    size_t offset = (size_t)pos;
    count         = MIN(count, attr->size - offset);

    size_t copied = 0;
    while (copied < count) {
        size_t  remaining = count - copied;
        uint8_t size      = 4;
        if ((offset & 1) || remaining == 1)
            size = 1;
        else if ((offset & 3) || remaining < 4)
            size = 2;
        uint32_t value;
        if (size == 1)
            value = (uint8_t)buffer[copied];
        else if (size == 2)
            value = load_le16(buffer + copied);
        else
            value = load_le32(buffer + copied);
        pci_device_reg_t reg    = {.parent = psd->cache, .offset = (uint32_t)offset};
        int              result = pci_write_config(reg, value, size);
        if (result != EOK) return copied ? (ssize_t)copied : result;
        copied += size;
        offset += size;
    }
    return (ssize_t)copied;
}

/* Emit PCI uevent environment variables. */
static int pci_device_uevent(struct device *dev, struct kobj_uevent_env *env)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    pci_device_reg_t reg;
    uint32_t         subsystem_vendor;
    uint32_t         subsystem_device;
    uint32_t         class_code;
    int              ret;

    if (!psd || !psd->cache) return -ENODEV;
    reg.parent       = psd->cache;
    reg.offset       = 0x2C;
    subsystem_vendor = read_pci(reg) & 0xFFFF;
    reg.offset       = 0x2E;
    subsystem_device = read_pci(reg) & 0xFFFF;
    class_code       = psd->cache->class_code;

    ret = add_uevent_var(env, "PCI_SLOT_NAME=%s", dev_name(dev));
    if (ret) return ret;
    return add_uevent_var(env, "MODALIAS=pci:v0000%04Xd0000%04Xsv0000%04Xsd0000%04Xbc%02Xsc%02Xi%02X", psd->cache->vendor_id, psd->cache->device_id, subsystem_vendor, subsystem_device,
                          (class_code >> 16) & 0xFF, (class_code >> 8) & 0xFF, class_code & 0xFF);
}

/* PCI bus type */
static struct bus_type pci_bus_type = {
    .name     = "pci",
    .dev_name = "0000",
    .uevent   = pci_device_uevent,
};

/* Show the PCI vendor id. */
static ssize_t pci_vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    return (ssize_t)sysfs_emit(buf, "0x%04x\n", psd->cache->vendor_id);
}

/* Show the PCI device id. */
static ssize_t pci_device_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    return (ssize_t)sysfs_emit(buf, "0x%04x\n", psd->cache->device_id);
}

/* Show the PCI class code. */
static ssize_t pci_class_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    return (ssize_t)sysfs_emit(buf, "0x%06x\n", psd->cache->class_code);
}

/* Show the PCI revision. */
static ssize_t pci_revision_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    pci_device_reg_t reg = {.parent = psd->cache, .offset = PCI_CONF_REVISION};
    uint32_t         rev = read_pci(reg) & 0xFF;
    return (ssize_t)sysfs_emit(buf, "0x%02x\n", rev);
}

/* Show the PCI subsystem vendor id. */
static ssize_t pci_subsystem_vendor_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    pci_device_reg_t reg = {.parent = psd->cache, .offset = 0x2C};
    uint32_t         val = read_pci(reg) & 0xFFFF;
    return (ssize_t)sysfs_emit(buf, "0x%04x\n", val);
}

/* Show the PCI subsystem device id. */
static ssize_t pci_subsystem_device_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    pci_device_reg_t reg = {.parent = psd->cache, .offset = 0x2E};
    uint32_t         val = read_pci(reg) & 0xFFFF;
    return (ssize_t)sysfs_emit(buf, "0x%04x\n", val);
}

/* Show the PCI header type. */
static ssize_t pci_header_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;
    return (ssize_t)sysfs_emit(buf, "0x%02x\n", psd->cache->header_type);
}

/* Show the PCI modalias string. */
static ssize_t pci_modalias_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    pci_device_reg_t reg;
    uint32_t         subsystem_vendor;
    uint32_t         subsystem_device;
    uint32_t         class_code;

    (void)attr;
    if (!psd || !psd->cache) return -ENODEV;

    reg.parent       = psd->cache;
    reg.offset       = 0x2C;
    subsystem_vendor = read_pci(reg) & 0xFFFF;
    reg.offset       = 0x2E;
    subsystem_device = read_pci(reg) & 0xFFFF;
    class_code       = psd->cache->class_code;

    return (ssize_t)sysfs_emit(buf, "pci:v0000%04Xd0000%04Xsv0000%04Xsd0000%04Xbc%02Xsc%02Xi%02X\n", psd->cache->vendor_id, psd->cache->device_id, subsystem_vendor, subsystem_device,
                               (class_code >> 16) & 0xFF, (class_code >> 8) & 0xFF, class_code & 0xFF);
}

/* Device attributes */

static DEVICE_ATTR(vendor, 0444, pci_vendor_show, NULL);
static DEVICE_ATTR(device, 0444, pci_device_show, NULL);
static DEVICE_ATTR(class, 0444, pci_class_show, NULL);
static DEVICE_ATTR(revision, 0444, pci_revision_show, NULL);
static DEVICE_ATTR(subsystem_vendor, 0444, pci_subsystem_vendor_show, NULL);
static DEVICE_ATTR(subsystem_device, 0444, pci_subsystem_device_show, NULL);
static DEVICE_ATTR(header_type, 0444, pci_header_type_show, NULL);
static DEVICE_ATTR(modalias, 0444, pci_modalias_show, NULL);

static struct attribute *pci_dev_attrs[] = {
    &dev_attr_vendor.attr,      &dev_attr_device.attr,           &dev_attr_class.attr,
    &dev_attr_revision.attr,    &dev_attr_subsystem_vendor.attr, &dev_attr_subsystem_device.attr,
    &dev_attr_header_type.attr, &dev_attr_modalias.attr,         NULL,
};

static struct attribute_group pci_dev_attr_group = {
    .attrs = pci_dev_attrs,
};

/* Release a PCI sysfs device and its private data. */
static void pci_dev_release(struct device *dev)
{
    pci_sysfs_dev_t *psd = dev->driver_data;
    if (psd) free(psd);
    free(dev);
}

/* Register the PCI bus type and publish every cached device. */
void pci_sysfs_init(void)
{
    pci_devices_cache_t *cache;
    pci_device_cache_t  *item;
    int                  ret;
    int                  dev_count = 0;

    /* Register the PCI bus type */
    ret = bus_register(&pci_bus_type);
    if (ret != EOK) {
        plogk("pci_sysfs: Bus_register(pci) failed: %d\n", ret);
        return;
    }

    /* Get the cached PCI devices */
    cache = pci_get_devices_cache();
    if (!cache || !cache->head) return;

    /* Iterate and register each device */
    for (item = cache->head; item; item = item->next) {
        pci_sysfs_dev_t *psd;
        struct device   *dev;
        char             name[32];

        if (!item->device) continue;

        psd = calloc(1, sizeof(*psd));
        if (!psd) continue;

        psd->cache  = item;
        psd->config = (struct bin_attribute) {
            .attr  = __ATTR(config, 0644),
            .size  = pci_config_size(item),
            .read  = pci_config_read,
            .write = pci_config_write,
        };
        psd->config_attrs[0]        = &psd->config;
        psd->config_group.bin_attrs = psd->config_attrs;
        psd->groups[0]              = &pci_dev_attr_group;
        psd->groups[1]              = &psd->config_group;

        /* Format: 0000:bb:dd.f (domain:bus:slot.func) */
        (void)snprintf(name, sizeof(name), "%04x:%02x:%02x.%01x", item->device->domain, item->device->bus, item->device->slot, item->device->func);

        dev = calloc(1, sizeof(struct device));
        if (!dev) {
            free(psd);
            continue;
        }

        dev->bus         = &pci_bus_type;
        dev->parent      = NULL;
        dev->driver_data = psd;
        dev->release     = pci_dev_release;
        dev->groups      = psd->groups;

        /* devid encodes the BDF for identification */
        dev->devid = ((uint64_t)item->device->bus << 8) | ((uint64_t)item->device->slot << 3) | ((uint64_t)item->device->func);

        ret = kobject_set_name(&dev->kobj, "%s", name);
        if (ret != EOK) {
            free(dev);
            free(psd);
            continue;
        }

        ret = device_register(dev);
        if (ret != EOK) {
            plogk("pci_sysfs: Device_register(%s) failed: %d\n", name, ret);
            kobject_put(&dev->kobj);
            continue;
        }

        pci_sysfs_entry_t *entry = calloc(1, sizeof(*entry));
        if (entry) {
            entry->domain     = item->device->domain;
            entry->bus        = item->device->bus;
            entry->slot       = item->device->slot;
            entry->func       = item->device->func;
            entry->dev        = dev;
            entry->next       = pci_sysfs_entries;
            pci_sysfs_entries = entry;
        }

        dev_count++;
    }

    plogk("pci_sysfs: exported %d PCI device(s) to /sys/bus/pci\n", dev_count);
}

/* Look up the sysfs device registered for a PCI BDF, or NULL if absent. */
struct device *pci_sysfs_find_device(uint16_t domain, uint8_t bus, uint8_t dev, uint8_t func)
{
    for (pci_sysfs_entry_t *e = pci_sysfs_entries; e; e = e->next)
        if (e->domain == domain && e->bus == bus && e->slot == dev && e->func == func) return e->dev;
    return NULL;
}

#endif
