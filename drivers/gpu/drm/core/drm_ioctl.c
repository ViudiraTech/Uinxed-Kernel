/*
 *
 *      drm_ioctl.c
 *      DRM ioctl dispatch
 *
 *      2026/7/22 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <drivers/gpu/drm/drm_device.h>
#include <drivers/gpu/drm/drm_print.h>
#include <drivers/gpu/drm/drm_syncobj.h>
#include <libs/std/errno.h>
#include <libs/std/stdlib.h>
#include <libs/std/string.h>
#include <mem/alloc.h>
#include <process/uaccess.h>

#if CONFIG_DRM

/* True when the open DRM handle targets a /dev/dri/renderD* node. */
static bool drm_is_render_client(const struct drm_file *file_priv)
{
    return file_priv && file_priv->minor && file_priv->minor->type == DRM_MINOR_RENDER;
}

/* drm_ioctl_permit - check auth / master / render flags against file_priv */
int drm_ioctl_permit(unsigned int flags, struct drm_file *file_priv)
{
    if (!file_priv) return -EACCES;

    /* DRM_ROOT_ONLY - no root concept in freestanding kernel; always deny for safety. */
    if (flags & DRM_ROOT_ONLY) return -EACCES;

    if (drm_is_render_client(file_priv)) return (flags & DRM_RENDER_ALLOW) ? 0 : -EACCES;

    if (flags & DRM_AUTH)
        if (!file_priv->authenticated) return -EACCES;

    if (flags & DRM_MASTER) {
        /*
         * No device-level master bookkeeping exists yet, and userspace
         * (weston via libseat's noop launcher) never issues SET_MASTER.
         * Any authenticated primary client is granted master.
         */
        if (!file_priv->authenticated) return -EACCES;
    }

    return 0;
}

/* drm_get_cap / drm_set_client_cap - handlers */
int drm_get_cap(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_get_cap *cap = (struct drm_get_cap *)data;
    (void)file_priv;

    if (!dev || !cap) return -EINVAL;

    switch (cap->capability) {
        case DRM_CAP_DUMB_BUFFER :
        case DRM_CAP_VBLANK_HIGH_CRTC :
            cap->value = 1;
            break;
        case DRM_CAP_DUMB_PREFERRED_DEPTH :
            cap->value = 32;
            break;
        case DRM_CAP_DUMB_PREFER_SHADOW :
            cap->value = 0;
            break;
        case DRM_CAP_PRIME :
            cap->value = (dev->driver->driver_features & DRIVER_PRIME) ? (DRM_PRIME_CAP_EXPORT | DRM_PRIME_CAP_IMPORT) : 0;
            break;
        case DRM_CAP_TIMESTAMP_MONOTONIC :
            cap->value = 1;
            break;
        case DRM_CAP_ASYNC_PAGE_FLIP :
            cap->value = dev->mode_config.async_page_flip ? 1 : 0;
            break;
        case DRM_CAP_CURSOR_WIDTH :
            cap->value = dev->mode_config.cursor_width;
            break;
        case DRM_CAP_CURSOR_HEIGHT :
            cap->value = dev->mode_config.cursor_height;
            break;
        case DRM_CAP_ADDFB2_MODIFIERS :
        case DRM_CAP_PAGE_FLIP_TARGET :
            cap->value = 0;
            break;
        case DRM_CAP_CRTC_IN_VBLANK_EVENT :
            cap->value = 1;
            break;
        case DRM_CAP_SYNCOBJ :
            cap->value = (dev->driver->driver_features & DRIVER_SYNCOBJ) ? 1 : 0;
            break;
        case DRM_CAP_SYNCOBJ_TIMELINE :
            cap->value = (dev->driver->driver_features & DRIVER_SYNCOBJ_TIMELINE) ? 1 : 0;
            break;
        case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP :
        default :
            cap->value = 0;
            break;
    }

    return 0;
}

/* Handle DRM_IOCTL_SET_CLIENT_CAP. */
int drm_set_client_cap(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_set_client_cap *cap = (struct drm_set_client_cap *)data;
    (void)dev;

    if (!data || !file_priv) return -EINVAL;

    switch (cap->capability) {
        case DRM_CLIENT_CAP_STEREO_3D :
            break;
        case DRM_CLIENT_CAP_UNIVERSAL_PLANES :
            if (cap->value > 1) return -EINVAL;
            file_priv->universal_planes = (cap->value != 0);
            break;
        case DRM_CLIENT_CAP_ATOMIC :
            if (cap->value > 1 || !(dev->driver->driver_features & DRIVER_ATOMIC)) return -EINVAL;
            file_priv->atomic = (cap->value != 0);
            if (cap->value) file_priv->universal_planes = true;
            break;
        case DRM_CLIENT_CAP_ASPECT_RATIO :
            file_priv->aspect_ratio_allowed = (cap->value != 0);
            break;
        case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS :
        case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT :
            /* Accepted for compatibility; no driver state to track. */
            break;
        default :
            return -EINVAL;
    }

    return 0;
}

/* Dispatch dumb buffer creation through driver hook or core GEM fallback. */
static int drm_mode_create_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_mode_create_dumb *args = data;
    return dev->driver->dumb_create ? dev->driver->dumb_create(file_priv, dev, args) : drm_gem_dumb_create(file_priv, dev, args);
}

/* Dispatch dumb buffer mmap offset lookup. */
static int drm_mode_map_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_mode_map_dumb *args = data;
    return dev->driver->dumb_map_offset ? dev->driver->dumb_map_offset(file_priv, dev, args->handle, &args->offset) : drm_gem_dumb_map_offset(file_priv, dev, args->handle, &args->offset);
}

/* Dispatch dumb buffer destruction. */
static int drm_mode_destroy_dumb_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_mode_destroy_dumb *args = data;
    return dev->driver->dumb_destroy ? dev->driver->dumb_destroy(file_priv, dev, args->handle) : drm_gem_dumb_destroy(file_priv, dev, args->handle);
}

/* Export a GEM handle to a PRIME dma-buf fd. */
static int drm_prime_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_prime_handle *args = data;
    if (!(dev->driver->driver_features & DRIVER_PRIME)) return -EOPNOTSUPP;
    return dev->driver->prime_handle_to_fd ? dev->driver->prime_handle_to_fd(dev, file_priv, args->handle, args->flags, &args->fd) :
                                             drm_gem_prime_handle_to_fd(dev, file_priv, args->handle, args->flags, &args->fd);
}

/* Import a PRIME dma-buf fd as a GEM handle. */
static int drm_prime_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_prime_handle *args = data;
    if (!(dev->driver->driver_features & DRIVER_PRIME)) return -EOPNOTSUPP;
    return dev->driver->prime_fd_to_handle ? dev->driver->prime_fd_to_handle(dev, file_priv, args->fd, &args->handle) : drm_gem_prime_fd_to_handle(dev, file_priv, args->fd, &args->handle);
}

/* Built-in core ioctls that are always available. */
static const struct drm_ioctl_desc drm_core_ioctls[] = {
    /* 0x00 - 0x0d: core / GEM / cap */
    {DRM_IOCTL_VERSION,                 drm_version,                       DRM_RENDER_ALLOW           },
    {DRM_IOCTL_GET_UNIQUE,              NULL,                              0                          },
    {DRM_IOCTL_GET_MAGIC,               drm_getmagic,                      DRM_AUTH                   },
    {DRM_IOCTL_SET_VERSION,             drm_setversion,                    DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODESET_CTL,             NULL,                              DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_SET_MASTER,              drm_setmaster,                     DRM_AUTH                   },
    {DRM_IOCTL_DROP_MASTER,             drm_dropmaster,                    DRM_AUTH                   },
    {DRM_IOCTL_AUTH_MAGIC,              drm_authmagic,                     DRM_AUTH                   },
    {DRM_IOCTL_GEM_CLOSE,               drm_gem_close_ioctl,               DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_GEM_FLINK,               drm_gem_flink_ioctl,               DRM_AUTH                   },
    {DRM_IOCTL_GEM_OPEN,                drm_gem_open_ioctl,                DRM_AUTH                   },
    {DRM_IOCTL_GET_CAP,                 drm_get_cap,                       DRM_RENDER_ALLOW           },
    {DRM_IOCTL_SET_CLIENT_CAP,          drm_set_client_cap,                0                          },

    /* 0x2d - 0x2e: PRIME */
    {DRM_IOCTL_PRIME_HANDLE_TO_FD,      drm_prime_handle_to_fd_ioctl,      DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_PRIME_FD_TO_HANDLE,      drm_prime_fd_to_handle_ioctl,      DRM_AUTH | DRM_RENDER_ALLOW},

    /* 0x3a: vblank */
    {DRM_IOCTL_WAIT_VBLANK,             drm_wait_vblank_ioctl,             0                          },

    /* 0xA0 - 0xBE: KMS */
    {DRM_IOCTL_MODE_GETRESOURCES,       drm_mode_getresources,             DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETCRTC,            drm_mode_getcrtc,                  DRM_AUTH                   },
    {DRM_IOCTL_MODE_SETCRTC,            drm_mode_setcrtc,                  DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_CURSOR,             drm_mode_cursor_ioctl,             DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETGAMMA,           drm_mode_gamma_get_ioctl,          DRM_AUTH                   },
    {DRM_IOCTL_MODE_SETGAMMA,           drm_mode_gamma_set_ioctl,          DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_GETENCODER,         drm_mode_getencoder,               DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETCONNECTOR,       drm_mode_getconnector,             DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETPROPERTY,        drm_mode_getproperty_ioctl,        DRM_AUTH                   },
    {DRM_IOCTL_MODE_SETPROPERTY,        drm_connector_property_set_ioctl,  DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_GETPROPBLOB,        drm_mode_getblob_ioctl,            DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETFB,              drm_mode_getfb,                    DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_ADDFB,              drm_mode_addfb,                    DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_RMFB,               drm_mode_rmfb,                     DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_PAGE_FLIP,          drm_mode_page_flip_ioctl,          DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_DIRTYFB,            drm_mode_dirtyfb,                  DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_CREATE_DUMB,        drm_mode_create_dumb_ioctl,        DRM_AUTH                   },
    {DRM_IOCTL_MODE_MAP_DUMB,           drm_mode_map_dumb_ioctl,           DRM_AUTH                   },
    {DRM_IOCTL_MODE_DESTROY_DUMB,       drm_mode_destroy_dumb_ioctl,       DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETPLANERESOURCES,  drm_mode_getplane_res,             DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETPLANE,           drm_mode_getplane,                 DRM_AUTH                   },
    {DRM_IOCTL_MODE_SETPLANE,           drm_mode_setplane,                 DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_ADDFB2,             drm_mode_addfb2,                   DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_OBJ_GETPROPERTIES,  drm_mode_obj_getproperties_ioctl,  DRM_AUTH                   },
    {DRM_IOCTL_MODE_OBJ_SETPROPERTY,    drm_mode_obj_setproperty_ioctl,    DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_CURSOR2,            drm_mode_cursor2_ioctl,            DRM_AUTH                   },
    {DRM_IOCTL_MODE_ATOMIC,             drm_mode_atomic_ioctl,             DRM_MASTER | DRM_AUTH      },
    {DRM_IOCTL_MODE_CREATEPROPBLOB,     drm_mode_createblob_ioctl,         DRM_AUTH                   },
    {DRM_IOCTL_MODE_DESTROYPROPBLOB,    drm_mode_destroyblob_ioctl,        DRM_AUTH                   },
    {DRM_IOCTL_MODE_GETFB2,             drm_mode_getfb2_ioctl,             DRM_MASTER | DRM_AUTH      },

    /* 0xBF - 0xCD: syncobj (binary & timeline) */
    {DRM_IOCTL_SYNCOBJ_CREATE,          drm_syncobj_create_ioctl,          DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_DESTROY,         drm_syncobj_destroy_ioctl,         DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,    drm_syncobj_handle_to_fd_ioctl,    DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE,    drm_syncobj_fd_to_handle_ioctl,    DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_WAIT,            drm_syncobj_wait_ioctl,            DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_RESET,           drm_syncobj_reset_ioctl,           DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_SIGNAL,          drm_syncobj_signal_ioctl,          DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT,   drm_syncobj_timeline_wait_ioctl,   DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_QUERY,           drm_syncobj_query_ioctl,           DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_TRANSFER,        drm_syncobj_transfer_ioctl,        DRM_AUTH | DRM_RENDER_ALLOW},
    {DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, drm_syncobj_timeline_signal_ioctl, DRM_AUTH | DRM_RENDER_ALLOW},
};

/* ioctl descriptor lookup by command number (_IOC_NR) for ABI struct-size compatibility. */
static const struct drm_ioctl_desc *find_ioctl_desc(unsigned int nr, const struct drm_ioctl_desc *table, int count)
{
    for (int i = 0; i < count; i++)
        if (_IOC_NR(table[i].cmd) == nr) return &table[i];
    return NULL;
}

/* drm_ioctl - validated dispatch */
int drm_ioctl(struct drm_device *dev, unsigned int cmd, void *user_data, struct drm_file *file_priv)
{
    const struct drm_ioctl_desc *desc  = NULL;
    void                        *kdata = NULL;
    unsigned int                 dir;
    unsigned int                 usize;
    unsigned int                 ksize;
    unsigned int                 asize;
    int                          ret;

    if (!dev || !dev->driver || !file_priv) return -EINVAL;

    /* Validate DRM magic type byte. */
    if (_IOC_TYPE(cmd) != DRM_IOCTL_BASE) return -ENOTTY;

    /* Validate direction bits. */
    dir = _IOC_DIR(cmd);
    if (dir & ~(_IOC_READ | _IOC_WRITE)) return -EINVAL;

    /* Validate size is reasonable (max 16 KB). */
    usize = _IOC_SIZE(cmd);
    if (usize > 0x4000) return -EINVAL;

    /* Search driver ioctls first, then core ioctls by _IOC_NR. */
    unsigned int nr = _IOC_NR(cmd);
    if (dev->driver->ioctls && dev->driver->num_ioctls > 0) desc = find_ioctl_desc(nr, dev->driver->ioctls, dev->driver->num_ioctls);
    if (!desc) desc = find_ioctl_desc(nr, drm_core_ioctls, sizeof(drm_core_ioctls) / sizeof(drm_core_ioctls[0]));

    if (!desc) return -ENOTTY;

    /* Permission check before copying payload. */
    ret = drm_ioctl_permit(desc->flags, file_priv);
    if (ret) return ret;

    ksize = _IOC_SIZE(desc->cmd);
    asize = usize > ksize ? usize : ksize;
    if (asize > 0x4000) return -EINVAL;

    /* Allocate zeroed buffer covering max(user, kernel) and copy MIN(user, kernel). */
    if (asize > 0) {
        kdata = malloc(asize);
        if (!kdata) {
            DRM_ERROR("Ioctl 0x%x buffer allocation failed (%u bytes)\n", cmd, asize);
            return -ENOMEM;
        }
        memset(kdata, 0, asize);
        unsigned int in_size = MIN(usize, ksize);
        if ((dir & _IOC_WRITE) && in_size > 0) {
            if (copy_from_user(kdata, user_data, in_size)) {
                free(kdata);
                return -EFAULT;
            }
        }
    }

    if (!desc->func) {
        /* A NULL func means this ioctl is a no-op success. */
        ret = 0;
        goto copy_out;
    }

    ret = desc->func(dev, kdata, file_priv);
copy_out:
    /* Copy results back to user, keeping any oversized user tail zeroed. */
    if (ret == 0 && kdata && (dir & _IOC_READ) && usize > 0) {
        if (usize > ksize) memset((uint8_t *)kdata + ksize, 0, usize - ksize);
        if (copy_to_user(user_data, kdata, usize)) ret = -EFAULT;
    }
    free(kdata);
    return ret;
}

/* Copy a driver string into the user-provided version buffer. */
static int drm_version_copy_string(uint64_t user_ptr, uint64_t capacity, uint64_t *length, const char *value)
{
    size_t full_length;
    size_t copy_length;

    if (!length) return -EINVAL;
    if (!value) value = "";

    full_length = strlen(value);
    *length     = full_length;
    if (!user_ptr || !capacity) return 0;

    /* drmGetVersion() allocates exactly the reported length plus a NUL. */
    copy_length = capacity - 1 < full_length ? (size_t)capacity - 1 : full_length;
    if (copy_length && copy_to_user((void *)user_ptr, value, copy_length)) return -EFAULT;
    if (copy_to_user((void *)(user_ptr + copy_length), "\0", 1)) return -EFAULT;
    return 0;
}

/* Handle DRM_IOCTL_VERSION. */
int drm_version(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    struct drm_version *ver;
    uint64_t            name_ptr;
    uint64_t            name_capacity;
    uint64_t            date_ptr;
    uint64_t            date_capacity;
    uint64_t            desc_ptr;
    uint64_t            desc_capacity;
    int                 ret;
    (void)file_priv;

    if (!dev || !data) return -EINVAL;
    ver = (struct drm_version *)data;

    /* Preserve the user pointers while filling the result structure. */
    name_ptr      = ver->name;
    name_capacity = ver->name_len;
    date_ptr      = ver->date;
    date_capacity = ver->date_len;
    desc_ptr      = ver->desc;
    desc_capacity = ver->desc_len;
    memset(ver, 0, sizeof(*ver));
    ver->name = name_ptr;
    ver->date = date_ptr;
    ver->desc = desc_ptr;

    if (dev->driver) {
        ver->version_major      = dev->driver->major;
        ver->version_minor      = dev->driver->minor;
        ver->version_patchlevel = dev->driver->patchlevel;

        ret = drm_version_copy_string(name_ptr, name_capacity, &ver->name_len, dev->driver->name);
        if (ret) return ret;
        ret = drm_version_copy_string(date_ptr, date_capacity, &ver->date_len, dev->driver->date);
        if (ret) return ret;
        ret = drm_version_copy_string(desc_ptr, desc_capacity, &ver->desc_len, dev->driver->desc);
        if (ret) return ret;
    }

    return 0;
}

/* drm_setversion - handle DRM_IOCTL_SET_VERSION (accept any version) */
int drm_setversion(struct drm_device *dev, void *data, struct drm_file *file_priv)
{
    (void)dev;
    (void)data;
    (void)file_priv;
    return 0;
}

#endif
