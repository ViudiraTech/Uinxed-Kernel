/*
 *
 *      agp.c
 *      Accelerated Graphics Port bus enumeration and link management
 *
 *      2026/12/31 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/bus/agp/agp_internal.h>
#include <kernel/debug/printk.h>
#include <libs/std/errno.h>
#include <mem/heap.h>
#include <sync/spin_lock.h>

static const agp_device_t *agp_device_list;
static spinlock_t          agp_link_lock;
static int                 agp_initialized;

/* Return the list of AGP devices discovered at boot. */
const agp_device_t *agp_devices(void)
{
    return agp_device_list;
}

/* Use the same role names in boot logs and sysfs, with "other" for unrecognized roles. */
const char *agp_role_name(agp_role_t role)
{
    if (role == AGP_MASTER) return "master";
    if (role == AGP_TARGET) return "target";
    return "other";
}

/* Look up an AGP device by its PCI cache entry. */
const agp_device_t *agp_find(const pci_device_cache_t *pci)
{
    for (const agp_device_t *dev = agp_device_list; dev; dev = dev->next)
        if (dev->pci == pci) return dev;
    return 0;
}

/* Read a dword relative to the AGP capability. */
static uint32_t agp_read_config(const agp_device_t *dev, unsigned offset)
{
    return read_pci((pci_device_reg_t) {dev->pci, dev->capability + offset});
}

/* In AGP 3 mode, bits 0 and 1 encode 4x and 8x instead of 1x and 2x. */
static unsigned agp_decode_rates(int mode3, uint32_t value)
{
    return mode3 ? (value & 3u) << 2 : value & 7u;
}

/* RQ encodes 1 to 256 outstanding requests as 0 to 255. */
static unsigned agp_queue_depth(uint32_t value)
{
    return (value >> 24) + 1;
}

/* Return the fastest AGP_RATE_* bit in the mask, or zero if none is set. */
static unsigned agp_max_rate(unsigned rates)
{
    unsigned rate = AGP_RATE_8X;
    while (rate && !(rates & rate)) rate >>= 1;
    return rate;
}

/* Format a single AGP_RATE_* bit. Missing or conflicting rates yield "unknown". */
static const char *agp_rate_name(unsigned rate)
{
    if (rate == AGP_RATE_1X) return "1x";
    if (rate == AGP_RATE_2X) return "2x";
    if (rate == AGP_RATE_4X) return "4x";
    if (rate == AGP_RATE_8X) return "8x";
    return "unknown";
}

/* Report the firmware-selected link state and the device's maximum rate before driver probing. */
static void agp_log_device(const agp_device_t *dev)
{
    if (!CONFIG_KERNEL_LOG) return;
    const pci_device_t *id   = dev->pci->device;
    const char         *link = "unknown";
    uint32_t            cmd;

    /* Disabled devices can retain stale rate and feature bits. */
    if (!agp_read_command(dev, &cmd)) {
        if (!(cmd & AGP_ENABLE))
            link = "disabled";
        else if (!(dev->mode3 && (cmd & 4u)))
            link = agp_rate_name(agp_decode_rates(dev->mode3, cmd));
    }

    plogk("agp: %04x:%02x:%02x.%01x: [0x%04x:0x%04x] AGP %u.%u %s, %s (max %s)\n", id->domain, id->bus, id->slot, id->func, dev->pci->vendor_id, dev->pci->device_id, dev->major, dev->minor,
          agp_role_name(dev->role), link, agp_rate_name(agp_max_rate(dev->rates)));
}

/* Called once after PCI discovery, before consumers start. Never alter firmware state here. */
void agp_init(void)
{
    if (agp_initialized) return;
    agp_initialized = 1;

    for (pci_device_cache_t *pci = pci_get_devices_cache()->head; pci; pci = pci->next) {
        if ((pci->header_type & PCI_HEADER_TYPE_MASK) > HEADER_TYPE_BRIDGE) continue;
        unsigned class_code = pci->class_code >> 8;
        unsigned id_type    = AGP_CAP_ID;
        int      cap        = pci_find_capability(pci, id_type);

        /* PCI-to-PCI bridges may advertise the alternate AGP bridge capability. */
        if (!cap && class_code == 0x0604) {
            id_type = AGP_BRIDGE_CAP_ID;
            cap     = pci_find_capability(pci, id_type);
        }

        /* The aligned header, STATUS and COMMAND must all fit in the first 256 bytes. */
        if (cap < 0x40 || cap > 0xf4 || (cap & 3)) continue;

        agp_device_t dev    = {.pci = pci, .capability = cap, .next = agp_device_list};
        uint32_t     header = agp_read_config(&dev, 0);
        dev.major           = (header >> 20) & 15;
        dev.minor           = (header >> 16) & 15;
        dev.status          = agp_read_config(&dev, AGP_STATUS_OFFSET);

        if ((header & 255) != id_type || !dev.major || dev.major > 3 || dev.status == 0xffffffffu) continue;

        /* A version 3 device can still be operating in legacy mode. */
        dev.mode3 = dev.major == 3 && (dev.status & AGP_MODE3);
        dev.rates = agp_decode_rates(dev.mode3, dev.status);

        if (class_code == 0x0600 || class_code == 0x0604)
            dev.role = AGP_TARGET;
        else if ((pci->header_type & PCI_HEADER_TYPE_MASK) == HEADER_TYPE_GENERAL)
            dev.role = AGP_MASTER;

        agp_endpoint_t *ep = malloc(sizeof(*ep));
        if (!ep) {
            plogk("agp: out of memory during enumeration.\n");
            continue;
        }

        *ep             = (agp_endpoint_t) {.info = dev};
        agp_device_list = &ep->info;
        agp_log_device(&ep->info);
    }
    agp_reprobe();
}

/* Select a common transfer rate and queue depth without programming the link. */
int agp_negotiate(const agp_device_t *target, const agp_device_t *master, const agp_policy_t *policy, agp_mode_t *out)
{
    if (!target || !master || !policy || !out) return -EINVAL;
    if (!policy->rates || (policy->rates & ~AGP_RATE_ALL) || policy->queue_limit > 256) return -EINVAL;
    if (target->role != AGP_TARGET || master->role != AGP_MASTER) return -EINVAL;
    if (!target->pci || !master->pci || !target->pci->device || !master->pci->device) return -EINVAL;
    if (target->pci->device->domain != master->pci->device->domain) return -EINVAL;

    unsigned rates = target->rates & master->rates & policy->rates;
    if (!rates || target->mode3 != master->mode3) return -EOPNOTSUPP;
    unsigned rate = agp_max_rate(rates);

    uint32_t target_status = target->status;
    uint32_t master_status = master->status;
    uint32_t common        = target_status & master_status;
    unsigned depth         = agp_queue_depth(target_status);
    if (depth > agp_queue_depth(master_status)) depth = agp_queue_depth(master_status);
    if (policy->queue_limit && depth > policy->queue_limit) depth = policy->queue_limit;

    uint32_t cmd = ((depth - 1u) << 24) | AGP_ENABLE;
    if (target->mode3) {
        /*
         * AGP 3 mode requires sideband addressing. Use the shorter calibration
         * interval and the larger asynchronous request size of the pair.
         */
        if (!(common & AGP_SBA)) return -EOPNOTSUPP;
        cmd |= AGP_SBA | (rate >> 2);
        cmd |= (target_status & AGP_CAL) < (master_status & AGP_CAL) ? target_status & AGP_CAL : master_status & AGP_CAL;
        cmd |= (target_status & AGP_ARQSZ) > (master_status & AGP_ARQSZ) ? target_status & AGP_ARQSZ : master_status & AGP_ARQSZ;
    } else {
        cmd |= rate;
        if (policy->sideband) cmd |= common & AGP_SBA;
    }
    if (policy->fast_write && rate != AGP_RATE_1X) cmd |= common & AGP_FAST_WRITE;

    *out = (agp_mode_t) {
        .command     = cmd,
        .queue_depth = depth,
        .rate        = rate,
        .mode3       = target->mode3,
        .sideband    = !!(cmd & AGP_SBA),
        .fast_write  = !!(cmd & AGP_FAST_WRITE),
    };
    return 0;
}

/* Return the private endpoint for a registered AGP device. */
agp_endpoint_t *agp_endpoint(const agp_device_t *dev)
{
    for (const agp_device_t *it = agp_device_list; it; it = it->next)
        if (it == dev) return (agp_endpoint_t *)it;
    return 0;
}

/* Prefer the direct upstream bridge, then the only host bridge in the PCI domain. */
const agp_device_t *agp_find_target(const agp_device_t *master)
{
    if (!agp_endpoint(master) || master->role != AGP_MASTER) return 0;
    pci_device_t       *id   = master->pci->device;
    const agp_device_t *host = 0, *bridge = 0;
    unsigned            hosts = 0;
    for (const agp_device_t *dev = agp_device_list; dev; dev = dev->next) {
        if (dev->role != AGP_TARGET || dev->pci->device->domain != id->domain) continue;
        if ((dev->pci->class_code >> 8) == 0x0600) {
            host = dev;
            hosts++;
        } else if (id->bus && (read_pci((pci_device_reg_t) {dev->pci, 0x19}) & 255) == id->bus) {
            if (bridge) return 0;
            bridge = dev;
        }
    }
    if (bridge) return bridge;
    return hosts == 1 ? host : 0;
}

/* Read the current AGP command register. */
int agp_read_command(const agp_device_t *dev, uint32_t *command)
{
    if (!command || !agp_endpoint(dev)) return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&agp_link_lock);

    if (agp_is_frozen()) {
        spin_unlock_irqrestore(&agp_link_lock, flags);
        return -EBUSY;
    }
    uint32_t value = agp_read_config(dev, AGP_COMMAND_OFFSET);

    spin_unlock_irqrestore(&agp_link_lock, flags);
    if (value == 0xffffffffu) return -EIO;
    *command = value;
    return 0;
}

/* Program the negotiated command and verify the writable bits. */
static int agp_write_command(agp_endpoint_t *ep, uint32_t value)
{
    const agp_device_t *dev = &ep->info;
    pci_device_reg_t    reg = {dev->pci, dev->capability + AGP_COMMAND_OFFSET};
    int                 ret = pci_write_config(reg, value, 4);
    if (ret) return ret;
    uint32_t actual = read_pci(reg);

    /* Queue depth is programmed on the master, and may be read-only on the target. */
    uint32_t mask = AGP_ENABLE | AGP_SBA | AGP_FAST_WRITE | 7u;
    if (dev->role == AGP_MASTER) mask |= AGP_QUEUE;
    if (dev->mode3) mask |= dev->role == AGP_MASTER ? AGP_ARQSZ : (AGP_CAL | 0x80u);
    return actual == 0xffffffffu || ((actual ^ value) & mask) ? -EIO : 0;
}

/* Write and verify the isochronous transfer settings. */
static int agp_write_ni_command(agp_endpoint_t *ep, uint16_t value)
{
    pci_device_reg_t reg = {ep->info.pci, ep->info.capability + AGP_NI_COMMAND};
    int              ret = pci_write_config(reg, value, 2);
    if (ret) return ret;
    return (read_pci(reg) & 0xffff) == value ? 0 : -EIO;
}

/* A failed readback may still mean the write reached hardware. */
static int agp_activate_ni(agp_endpoint_t *ep)
{
    ep->ni_dirty = 1;
    return agp_write_ni_command(ep, ep->ni_active);
}

/* Mark the link command for rollback before writing it. */
static int agp_activate_command(agp_endpoint_t *ep)
{
    ep->command_dirty = 1;
    return agp_write_command(ep, ep->active);
}

/* Save the original registers before changing the link. */
static int agp_save_endpoint(agp_endpoint_t *ep, int iso)
{
    if (ep->peer) return -EBUSY;
    ep->saved = agp_read_config(&ep->info, AGP_COMMAND_OFFSET);
    if (ep->saved == 0xffffffffu) return -EIO;
    if (ep->saved & AGP_ENABLE) return -EBUSY;
    ep->iso = iso;
    if (!iso) return 0;
    const agp_device_t *dev = &ep->info;
    if (!dev->mode3 || dev->minor < 5 || dev->capability > 0xdc || !(dev->status & AGP_ISO_SUPPORT)) return -EOPNOTSUPP;
    ep->ni_saved = agp_read_config(dev, AGP_NI_COMMAND) & 0xffff;
    if (ep->ni_saved == 0xffff) return -EIO;
    ep->ni_active = ep->ni_saved;
    return 0;
}

/* Set the payload size (Y) first so the target recalculates its transaction limit (N). */
static int agp_allocate_group(agp_endpoint_t *target_ep, agp_request_t *requests, size_t count, agp_mode_t common)
{
    unsigned total = 0, y = 0, capacity = 0;
    if (target_ep->iso) {
        uint32_t ni_status = agp_read_config(&target_ep->info, AGP_NI_STATUS);
        if (ni_status == 0xffffffffu) return -EIO;
        capacity = (ni_status >> 16) & 255;
        y        = (ni_status >> 6) & 3;
        for (size_t i = 0; i < count; i++) {
            if (!requests[i].bandwidth) continue;
            ni_status = agp_read_config(requests[i].master, AGP_NI_STATUS);
            if (ni_status == 0xffffffffu) return -EIO;
            if (((ni_status >> 16) & 255) && requests[i].bandwidth > ((ni_status >> 16) & 255)) return -ENOSPC;
            unsigned minimum = (ni_status >> 6) & 3;
            if (y < minimum) y = minimum;
            total += requests[i].bandwidth;
        }
        if (capacity && total > capacity) return -ENOSPC;
        target_ep->ni_active = (target_ep->ni_saved & ~0xc0u) | (y << 6);
        int ret              = agp_activate_ni(target_ep);
        if (ret) return ret;
        ni_status = agp_read_config(&target_ep->info, AGP_NI_STATUS);
        if (ni_status == 0xffffffffu) return -EIO;
        capacity = (ni_status >> 8) & 255;
    }

    unsigned remaining = agp_queue_depth(target_ep->info.status);
    unsigned used      = 0;
    for (size_t i = 0; i < count; i++) {
        unsigned n     = (requests[i].bandwidth + (1u << y) - 1) >> y;
        unsigned depth = n * (y > 1 ? 1u << (y - 1) : 1u);
        if (!depth) depth = 1;
        if (depth > requests[i].mode.queue_depth || depth > remaining || (used += n) > capacity) return -ENOSPC;
        remaining -= depth;
        requests[i].transactions     = n;
        requests[i].payload          = y;
        requests[i].mode.queue_depth = depth;
    }

    /* Round-robin distribution respects each master's own request limit. */
    while (remaining) {
        unsigned before = remaining;
        for (size_t i = 0; i < count && remaining; i++) {
            unsigned limit = agp_queue_depth(requests[i].master->status);
            if (requests[i].mode.queue_depth >= limit || (requests[i].mode.queue_depth >= common.queue_depth)) continue;
            requests[i].mode.queue_depth++;
            remaining--;
        }
        if (before == remaining) break;
    }
    target_ep->active = common.command & ~(AGP_QUEUE | AGP_ARQSZ);

    if (target_ep->info.mode3) target_ep->active |= target_ep->saved & 0x80u;
    for (size_t i = 0; i < count; i++) {
        agp_endpoint_t *master_ep    = agp_endpoint(requests[i].master);
        unsigned        depth        = requests[i].mode.queue_depth;
        requests[i].mode             = common;
        requests[i].mode.queue_depth = depth;
        master_ep->active = requests[i].mode.command = (common.command & ~(AGP_QUEUE | AGP_CAL)) | ((depth - 1u) << 24);
        if (master_ep->iso) master_ep->ni_active = (master_ep->ni_saved & 0x3f) | (requests[i].transactions << 8) | (y << 6);
    }
    return 0;
}

/* Enable the target and its bus masters. */
static int agp_start_group(agp_endpoint_t *target_ep)
{
    int ret = agp_activate_command(target_ep);
    for (agp_endpoint_t *master_ep = target_ep->peer; master_ep && !ret; master_ep = master_ep->sibling) {
        if (master_ep->iso) ret = agp_activate_ni(master_ep);
        if (!ret) ret = agp_activate_command(master_ep);
    }
    return ret;
}

/* Restore registers changed during link setup. */
static int agp_restore_endpoint(agp_endpoint_t *ep)
{
    if (ep->command_dirty) {
        int ret = agp_write_command(ep, ep->saved);
        if (ret) return ret;
        ep->command_dirty = 0;
    }
    if (ep->ni_dirty) {
        int ret = agp_write_ni_command(ep, ep->ni_saved);
        if (ret) return ret;
        ep->ni_dirty = 0;
    }
    return 0;
}

/* Keep the chain intact until every restore succeeds. */
static int agp_stop_group(agp_endpoint_t *target_ep, int release)
{
    for (agp_endpoint_t *master_ep = target_ep->peer; master_ep; master_ep = master_ep->sibling) {
        int ret = agp_restore_endpoint(master_ep);
        if (ret) return ret;
    }

    int ret = agp_restore_endpoint(target_ep);
    if (ret) return ret;
    if (release) {
        while (target_ep->peer) {
            agp_endpoint_t *master_ep = target_ep->peer;
            target_ep->peer           = master_ep->sibling;
            master_ep->peer = master_ep->sibling = 0;
        }
        target_ep->ready = target_ep->paused = 0;
    }
    return 0;
}

/* Negotiate and enable all masters sharing a target. */
int agp_enable_group(const agp_device_t *target, agp_request_t *requests, size_t count, const agp_policy_t *policy)
{
    agp_endpoint_t *target_ep = agp_endpoint(target);
    if (!target_ep || !requests || !count || count > 256 || !policy || target->role != AGP_TARGET) return -EINVAL;
    if (agp_is_frozen()) return -EBUSY;
    if (count > agp_queue_depth(target->status)) return -ENOSPC;

    /* Masters have individual queue limits but share one transfer rate and feature set. */
    agp_device_t aggregate = {.role = AGP_MASTER, .pci = target->pci, .mode3 = target->mode3, .rates = target->rates, .status = target->status};
    int          iso       = 0;
    for (size_t i = 0; i < count; i++) {
        const agp_device_t *dev = requests[i].master;
        if (!agp_endpoint(dev) || agp_find_target(dev) != target) return -ENODEV;
        for (size_t j = 0; j < i; j++)
            if (requests[j].master == dev) return -EINVAL;
        int ret = agp_negotiate(target, dev, policy, &requests[i].mode);
        if (ret) return ret;
        aggregate.rates &= dev->rates;
        aggregate.status &= dev->status | ~(AGP_SBA | AGP_FAST_WRITE);
        if ((dev->status & AGP_CAL) < (aggregate.status & AGP_CAL)) aggregate.status = (aggregate.status & ~AGP_CAL) | (dev->status & AGP_CAL);
        if ((dev->status & AGP_ARQSZ) > (aggregate.status & AGP_ARQSZ)) aggregate.status = (aggregate.status & ~AGP_ARQSZ) | (dev->status & AGP_ARQSZ);
        iso |= !!requests[i].bandwidth;
    }

    agp_mode_t common;
    int        ret = agp_negotiate(target, &aggregate, policy, &common);
    if (ret) return ret;
    if (iso && common.rate != AGP_RATE_8X) return -EOPNOTSUPP;

    uint64_t flags = spin_lock_irqsave(&agp_link_lock);
    if (agp_is_frozen()) {
        ret = -EBUSY;
        goto done;
    }

    ret = agp_save_endpoint(target_ep, iso);
    if (ret) goto done;
    for (size_t i = 0; i < count; i++) {
        ret = agp_save_endpoint(agp_endpoint(requests[i].master), iso && requests[i].bandwidth);
        if (ret) goto done;
    }

    /* A firmware-owned sibling shares the same link and queue budget. */
    for (const agp_device_t *dev = agp_device_list; dev; dev = dev->next) {
        if (dev->role != AGP_MASTER || agp_find_target(dev) != target) continue;
        size_t i = 0;
        while (i < count && requests[i].master != dev) i++;
        if (i < count) continue;
        uint32_t cmd = agp_read_config(dev, AGP_COMMAND_OFFSET);
        if (cmd & AGP_ENABLE) {
            ret = cmd == 0xffffffffu ? -EIO : -EBUSY;
            goto done;
        }
    }
    for (size_t i = count; i--;) {
        agp_endpoint_t *master_ep = agp_endpoint(requests[i].master);
        master_ep->peer           = target_ep;
        master_ep->sibling        = target_ep->peer;
        target_ep->peer           = master_ep;
    }

    ret = agp_allocate_group(target_ep, requests, count, common);
    if (!ret) ret = agp_start_group(target_ep);
    if (ret) {
        if (agp_stop_group(target_ep, 1)) ret = -EIO;
    } else
        target_ep->ready = 1;
done:
    spin_unlock_irqrestore(&agp_link_lock, flags);
    return ret;
}

/* Enable a single AGP master. */
int agp_enable(const agp_device_t *target, const agp_device_t *master, const agp_policy_t *policy, agp_mode_t *out)
{
    if (!out) return -EINVAL;
    agp_request_t req = {.master = master};
    int           ret = agp_enable_group(target, &req, 1, policy);
    if (!ret) *out = req.mode;
    return ret;
}

/* Check link ownership before restoring the original registers. */
static int agp_disable_link(const agp_device_t *target, const agp_device_t *master)
{
    agp_endpoint_t *target_ep = agp_endpoint(target);
    if (!target_ep || target->role != AGP_TARGET) return -EINVAL;

    uint64_t flags = spin_lock_irqsave(&agp_link_lock);
    int      ret   = -EBUSY;
    if (!agp_is_frozen()) {
        agp_endpoint_t *peer = target_ep->peer;
        if (!peer || (master && &peer->info != master)) {
            ret = -ENOENT;
        } else if (!master || !peer->sibling) {
            target_ep->ready = 0;
            ret              = agp_stop_group(target_ep, 1);
        }
    }

    spin_unlock_irqrestore(&agp_link_lock, flags);
    return ret;
}

/* Disable all masters sharing a target. */
int agp_disable_group(const agp_device_t *target)
{
    return agp_disable_link(target, 0);
}

/* Disable a single AGP master. */
int agp_disable(const agp_device_t *target, const agp_device_t *master)
{
    if (!agp_endpoint(master) || master->role != AGP_MASTER) return -EINVAL;
    return agp_disable_link(target, master);
}

/* Pause or restart all active AGP links. */
static int agp_change_links(int resume)
{
    uint64_t flags = spin_lock_irqsave(&agp_link_lock);
    int      ret   = 0;
    for (const agp_device_t *dev = agp_device_list; dev; dev = dev->next) {
        agp_endpoint_t *target_ep = agp_endpoint(dev);
        if (dev->role != AGP_TARGET || !target_ep->peer) continue;
        if (!target_ep->ready) {
            if (!resume) {
                ret = -EBUSY;
                break;
            }
            continue;
        }
        if (resume && target_ep->paused) {
            ret = target_ep->iso ? agp_activate_ni(target_ep) : 0;
            if (!ret) ret = agp_start_group(target_ep);
            if (!ret)
                target_ep->paused = 0;
            else if (agp_stop_group(target_ep, 0))
                ret = -EIO;
        } else if (!resume && !target_ep->paused) {
            target_ep->paused = 1;
            ret               = agp_stop_group(target_ep, 0);
        }
        if (ret) break;
    }
    spin_unlock_irqrestore(&agp_link_lock, flags);
    return ret;
}

/* Pause active links while retaining their negotiated settings. */
int agp_pause_links(void)
{
    return agp_change_links(0);
}

/* Restore the links paused during suspend. */
int agp_restore_links(void)
{
    return agp_change_links(1);
}
