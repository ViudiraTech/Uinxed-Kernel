/*
 *
 *      agp_sysfs.c
 *      AGP bus sysfs integration
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/base/device.h>
#include <drivers/bus/agp/agp.h>
#include <fs/sysfs/agp_sysfs.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <mem/heap.h>

#if CONFIG_SYSFS

/* AGP bus type */
static struct bus_type agp_bus_type = {
    .name     = "agp",
    .dev_name = "agp",
};

/* Show the AGP version. */
static ssize_t agp_version_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    const agp_device_t *agp_dev = dev->driver_data;
    (void)attr;
    return sysfs_emit(buf, "%u.%u\n", agp_dev->major, agp_dev->minor);
}

/* Show the device role. */
static ssize_t agp_role_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    const agp_device_t *agp_dev = dev->driver_data;
    (void)attr;
    if (agp_dev->role == AGP_MASTER) return sysfs_emit(buf, "master\n");
    if (agp_dev->role == AGP_TARGET) return sysfs_emit(buf, "target\n");
    return sysfs_emit(buf, "other\n");
}

/* Show the AGP status register. */
static ssize_t agp_status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    const agp_device_t *agp_dev = dev->driver_data;
    (void)attr;
    return sysfs_emit(buf, "0x%08x\n", agp_dev->status);
}

/* Show the current AGP command. */
static ssize_t agp_command_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    uint32_t value;
    (void)attr;

    int ret = agp_read_command(dev->driver_data, &value);
    if (ret) return ret;
    return sysfs_emit(buf, "0x%08x\n", value);
}

/* Show the bound driver name. */
static ssize_t agp_binding_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    char name[128];
    (void)attr;

    int ret = agp_driver_name(dev->driver_data, name, sizeof(name));
    if (ret) return ret;
    return sysfs_emit(buf, "%s\n", name);
}

/* Show the aperture base, size and available space. */
static ssize_t agp_aperture_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    const agp_device_t *agp_dev = dev->driver_data;
    (void)attr;
    if (agp_dev->role != AGP_TARGET) return sysfs_emit(buf, "none\n");

    uint64_t base, size, free_bytes;
    int      ret = agp_aperture_info(agp_dev, &base, &size, &free_bytes);
    if (!ret) return sysfs_emit(buf, "0x%llx %llu %llu\n", base, size, free_bytes);
    if (ret != -ENODEV) return ret;

    /* Fall back to the PCI aperture when no GART driver is registered. */
    ret = agp_read_aperture(agp_dev, &base, &size);
    if (ret == -EOPNOTSUPP || ret == -ERANGE) return sysfs_emit(buf, "unknown\n");
    if (ret) return ret;
    return sysfs_emit(buf, "0x%llx %llu unmanaged\n", base, size);
}

/* AGP device attributes */
static DEVICE_ATTR(version, 0444, agp_version_show, NULL);
static DEVICE_ATTR(role, 0444, agp_role_show, NULL);
static DEVICE_ATTR(status, 0444, agp_status_show, NULL);
static DEVICE_ATTR(command, 0444, agp_command_show, NULL);
static DEVICE_ATTR(binding, 0444, agp_binding_show, NULL);
static DEVICE_ATTR(aperture, 0444, agp_aperture_show, NULL);

/* AGP device attribute group */
static struct attribute *agp_dev_attrs[] = {
    &dev_attr_version.attr, &dev_attr_role.attr, &dev_attr_status.attr, &dev_attr_command.attr, &dev_attr_binding.attr, &dev_attr_aperture.attr, NULL,
};

/* AGP device attribute group */
static struct attribute_group agp_dev_attr_group = {
    .attrs = agp_dev_attrs,
};

/* AGP device attribute groups */
static const struct attribute_group *agp_dev_groups[] = {
    &agp_dev_attr_group,
    NULL,
};

/* Release the AGP sysfs device. */
static void agp_dev_release(struct device *dev)
{
    free(dev);
}

/* Register the AGP bus and publish its devices under /sys/bus/agp. */
void agp_sysfs_init(void)
{
    const agp_device_t *agp_dev;
    int                 ret;
    int                 dev_count = 0;

    ret = bus_register(&agp_bus_type);
    if (ret) {
        plogk("agp_sysfs: Bus_register(agp) failed: %d\n", ret);
        return;
    }

    for (agp_dev = agp_devices(); agp_dev; agp_dev = agp_dev->next) {
        pci_device_t  *id  = agp_dev->pci->device;
        struct device *dev = calloc(1, sizeof(*dev));
        if (!dev) break;

        dev->bus         = &agp_bus_type;
        dev->driver_data = (void *)agp_dev;
        dev->release     = agp_dev_release;
        dev->groups      = agp_dev_groups;
        dev->devid       = ((uint64_t)id->domain << 16) | (id->bus << 8) | (id->slot << 3) | id->func;

        if (kobject_set_name(&dev->kobj, "agp-%04x:%02x:%02x.%x", id->domain, id->bus, id->slot, id->func)) {
            free(dev);
            continue;
        }

        ret = device_register(dev);
        if (ret) {
            plogk("agp_sysfs: Device_register(%s) failed: %d\n", dev_name(dev), ret);
            kobject_put(&dev->kobj);
            continue;
        }
        dev_count++;
    }
    plogk("agp_sysfs: exported %d AGP device(s) to /sys/bus/agp\n", dev_count);
}

#endif
