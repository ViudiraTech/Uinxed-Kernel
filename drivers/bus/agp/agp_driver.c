/*
 *
 *      agp_driver.c
 *      AGP driver registration and power management
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/bus/agp/agp_internal.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>

static agp_registration_t *agp_drivers;
static unsigned char       agp_changing;
static int                 links_paused;
static int                 agp_frozen;

/* Fail rather than wait on recursive registration from a callback. */
static int agp_begin_change(void)
{
    return __atomic_test_and_set(&agp_changing, __ATOMIC_ACQUIRE) ? -EBUSY : 0;
}

/* Release the driver registry and return the operation status. */
static int agp_end_change(int result)
{
    __atomic_clear(&agp_changing, __ATOMIC_RELEASE);
    return result;
}

/* Check whether the AGP bus is frozen. */
int agp_is_frozen(void)
{
    return __atomic_load_n(&agp_frozen, __ATOMIC_SEQ_CST);
}

/* Probe targets first so master drivers can use the aperture during probe. */
static int agp_probe_devices(void)
{
    int first = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next) {
            if ((dev->role != AGP_TARGET) != pass) continue;
            agp_endpoint_t *ep = agp_endpoint(dev);
            if (ep->driver) continue;
            for (agp_registration_t *entry = agp_drivers; entry; entry = entry->next) {
                const agp_driver_t *drv = entry->driver;
                if (drv->match(dev) <= 0) continue;
                void *data = 0;
                int   ret  = drv->probe(dev, &data);

                /* Only -ENODEV lets another matching driver try this device. */
                if (ret == -ENODEV) continue;
                if (ret) {
                    if (!first) first = ret;
                } else {
                    ep->data   = data;
                    ep->driver = drv;
                }
                break;
            }
        }
    }
    return first;
}

/* Retry driver matching for unbound devices. */
int agp_reprobe(void)
{
    if (agp_begin_change()) return -EBUSY;
    return agp_end_change(agp_is_frozen() ? -EBUSY : agp_probe_devices());
}

/* Register a driver and probe matching devices. */
int agp_register_driver(const agp_driver_t *drv)
{
    if (!drv || !drv->name || !*drv->name || !drv->probe || !drv->match || !drv->remove || (!!drv->suspend != !!drv->resume)) return -EINVAL;
    if (agp_begin_change()) return -EBUSY;
    if (agp_is_frozen()) return agp_end_change(-EBUSY);

    agp_registration_t **slot = &agp_drivers;
    while (*slot) {
        if (!strcmp((*slot)->driver->name, drv->name)) return agp_end_change(-EEXIST);
        slot = &(*slot)->next;
    }

    agp_registration_t *entry = malloc(sizeof(*entry));
    if (!entry) return agp_end_change(-ENOMEM);
    *entry = (agp_registration_t) {.driver = drv};
    *slot  = entry;

    /* Registration succeeds independently of individual device probe errors. */
    agp_probe_devices();
    return agp_end_change(0);
}

/* Detach bound devices before removing the driver. */
int agp_unregister_driver(const agp_driver_t *drv)
{
    if (agp_begin_change()) return -EBUSY;
    if (agp_is_frozen()) return agp_end_change(-EBUSY);
    agp_registration_t **slot = &agp_drivers;

    while (*slot && (*slot)->driver != drv) slot = &(*slot)->next;
    if (!*slot) return agp_end_change(-ENOENT);
    for (int pass = 0; pass < 2; pass++) {
        for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next) {
            agp_endpoint_t *ep = agp_endpoint(dev);
            if (ep->driver != drv || (dev->role == AGP_TARGET) != pass) continue;
            int ret = drv->remove(dev, ep->data);
            if (ret) return agp_end_change(ret);
            ep->driver = 0;
            ep->data   = 0;
        }
    }
    agp_registration_t *old = *slot;

    *slot = old->next;
    free(old);
    agp_probe_devices();
    return agp_end_change(0);
}

/* Copy the name of the driver bound to a device. */
int agp_driver_name(const agp_device_t *dev, char *buf, size_t size)
{
    agp_endpoint_t *ep = agp_endpoint(dev);
    if (!ep || !buf || !size) return -EINVAL;
    if (agp_begin_change()) return -EBUSY;
    const char *name = ep->driver ? ep->driver->name : "unbound";

    size_t len = strlen(name);
    if (len >= size) return agp_end_change(-ENOSPC);
    memcpy(buf, name, len + 1);
    return agp_end_change(0);
}

/* Run power callbacks for targets or masters. */
static int agp_power_devices(int targets, int resume)
{
    for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next) {
        agp_endpoint_t *ep = agp_endpoint(dev);
        if ((dev->role == AGP_TARGET) != targets || ep->suspended != resume) continue;
        if (ep->driver && ep->driver->suspend) {
            int ret = resume ? ep->driver->resume(dev, ep->data) : ep->driver->suspend(dev, ep->data);
            if (ret) return ret;
        }
        ep->suspended = !resume;
    }
    return 0;
}

/* Restore targets, mappings and links before resuming masters. */
static int agp_resume_bus(void)
{
    int ret = agp_power_devices(1, 1);
    if (ret) return ret;
    if (links_paused) {
        for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next) {
            agp_endpoint_t *ep = agp_endpoint(dev);
            if (!ep->replay) continue;
            ret = agp_replay_maps(ep);
            if (ret) return ret;
            ep->replay = 0;
        }
        ret = agp_restore_links();
        if (ret) return ret;
        links_paused = 0;
    }

    ret = agp_power_devices(0, 1);
    if (!ret) __atomic_store_n(&agp_frozen, 0, __ATOMIC_SEQ_CST);
    return ret;
}

/* Suspend the bus and its bound devices. */
int agp_suspend(void)
{
    if (agp_begin_change()) return -EBUSY;
    if (agp_is_frozen()) return agp_end_change(-EBUSY);

    /*
     * Publish the freeze before checking busy. Aperture operations claim
     * busy first and then check the freeze, so one side will back out.
     */
    __atomic_store_n(&agp_frozen, 1, __ATOMIC_SEQ_CST);
    for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next) {
        if (__atomic_load_n(&agp_endpoint(dev)->busy, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&agp_frozen, 0, __ATOMIC_SEQ_CST);
            return agp_end_change(-EBUSY);
        }
    }

    int ret = agp_power_devices(0, 0);
    if (!ret) {
        links_paused = 1;
        ret          = agp_pause_links();
    }
    if (!ret) {
        for (const agp_device_t *dev = agp_devices(); dev; dev = dev->next)
            if (dev->role == AGP_TARGET) agp_endpoint(dev)->replay = 1;
        ret = agp_power_devices(1, 0);
    }
    if (ret && agp_resume_bus()) ret = -EIO;

    return agp_end_change(ret);
}

/* Resume the bus and its bound devices. */
int agp_resume(void)
{
    if (agp_begin_change()) return -EBUSY;
    return agp_end_change(agp_is_frozen() ? agp_resume_bus() : -EINVAL);
}
