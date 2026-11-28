/*
 *
 *      virtgpu_drv.h
 *      VirtIO-GPU DRM driver - main header
 *
 *      2026/7/23 By JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_VIRTGPU_DRV_H_
#define INCLUDE_VIRTGPU_DRV_H_

#include <drivers/bus/virtpci.h>
#include <drivers/gpu/drm/drm_device.h>
#include <drivers/gpu/drm/drm_fence.h>
#include <drivers/gpu/drm/drm_fourcc.h>
#include <drivers/gpu/drm/drm_print.h>
#include <drivers/gpu/drm/virtio/virtgpu_format.h>
#include <drivers/gpu/drm/virtio/virtgpu_gem.h>
#include <drivers/gpu/drm/virtio/virtgpu_kms.h>
#include <drivers/gpu/drm/virtio/virtgpu_vq.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <mem/heap.h>
#include <mem/hhdm.h>
#include <process/sched.h>
#include <process/uaccess.h>
#include <sync/mutex.h>

/* VirtIO GPU feature bits */

#define VIRTIO_GPU_F_VIRGL         0
#define VIRTIO_GPU_F_EDID          1
#define VIRTIO_GPU_F_RESOURCE_UUID 2
#define VIRTIO_GPU_F_RESOURCE_BLOB 3
#define VIRTIO_GPU_F_CONTEXT_INIT  4

/* VirtIO GPU pixel formats (byte-order in memory, little-endian) */

#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM 4
#define VIRTIO_GPU_FORMAT_B5G6R5_UNORM   7
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM 67
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM 68
#define VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM 121
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM 134

#define VIRTIO_GPU_FLAG_FENCE         (1U << 0)
#define VIRTIO_GPU_FLAG_INFO_RING_IDX (1U << 1)

/* Blob memory types */
#define VIRTIO_GPU_BLOB_MEM_GUEST        1
#define VIRTIO_GPU_BLOB_MEM_HOST3D       2
#define VIRTIO_GPU_BLOB_MEM_HOST3D_GUEST 3

/* Blob flags */
#define VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE     (1 << 0)
#define VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE    (1 << 1)
#define VIRTIO_GPU_BLOB_FLAG_USE_CROSS_DEVICE (1 << 2)

/* Blob shared memory region IDs */
#define VIRTIO_GPU_SHM_ID_UNDEFINED    0
#define VIRTIO_GPU_SHM_ID_HOST_VISIBLE 1

/* Blob map cache attributes (VIRTIO_GPU_RESP_OK_MAP_INFO) */
#define VIRTIO_GPU_MAP_CACHE_MASK     0x0f
#define VIRTIO_GPU_MAP_CACHE_NONE     0x00
#define VIRTIO_GPU_MAP_CACHE_CACHED   0x01
#define VIRTIO_GPU_MAP_CACHE_UNCACHED 0x02
#define VIRTIO_GPU_MAP_CACHE_WC       0x03

/* DRM UAPI ioctl codes. */

#define DRM_VIRTGPU_MAP                  0x01
#define DRM_VIRTGPU_EXECBUFFER           0x02
#define DRM_VIRTGPU_GETPARAM             0x03
#define DRM_VIRTGPU_RESOURCE_CREATE      0x04
#define DRM_VIRTGPU_RESOURCE_INFO        0x05
#define DRM_VIRTGPU_TRANSFER_FROM_HOST   0x06
#define DRM_VIRTGPU_TRANSFER_TO_HOST     0x07
#define DRM_VIRTGPU_WAIT                 0x08
#define DRM_VIRTGPU_GET_CAPS             0x09
#define DRM_VIRTGPU_RESOURCE_CREATE_BLOB 0x0a
#define DRM_VIRTGPU_CONTEXT_INIT         0x0b

#define DRM_IOCTL_VIRTGPU_MAP                  DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_MAP, struct drm_virtgpu_map)
#define DRM_IOCTL_VIRTGPU_EXECBUFFER           DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_EXECBUFFER, struct drm_virtgpu_execbuffer)
#define DRM_IOCTL_VIRTGPU_GETPARAM             DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GETPARAM, struct drm_virtgpu_getparam)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE      DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE, struct drm_virtgpu_resource_create)
#define DRM_IOCTL_VIRTGPU_RESOURCE_INFO        DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_INFO, struct drm_virtgpu_resource_info)
#define DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST   DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_FROM_HOST, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST     DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_TO_HOST, struct drm_virtgpu_3d_transfer)
#define DRM_IOCTL_VIRTGPU_WAIT                 DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_WAIT, struct drm_virtgpu_3d_wait)
#define DRM_IOCTL_VIRTGPU_GET_CAPS             DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GET_CAPS, struct drm_virtgpu_get_caps)
#define DRM_IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE_BLOB, struct drm_virtgpu_resource_create_blob)
#define DRM_IOCTL_VIRTGPU_CONTEXT_INIT         DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_CONTEXT_INIT, struct drm_virtgpu_context_init)

/* Param IDs */
#define DRM_VIRTGPU_PARAM_3D_FEATURES          1
#define DRM_VIRTGPU_PARAM_CAPSET_QUERY_FIX     2
#define DRM_VIRTGPU_PARAM_RESOURCE_BLOB        3
#define DRM_VIRTGPU_PARAM_HOST_VISIBLE         4
#define DRM_VIRTGPU_PARAM_CROSS_DEVICE         5
#define DRM_VIRTGPU_PARAM_CONTEXT_INIT         6
#define DRM_VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define DRM_VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME  8
#define DRM_VIRTGPU_PARAM_BLOB_ALIGNMENT       9

#define VIRTGPU_EXECBUF_FENCE_FD_IN  0x01
#define VIRTGPU_EXECBUF_FENCE_FD_OUT 0x02
#define VIRTGPU_EXECBUF_RING_IDX     0x04
#define VIRTGPU_EXECBUF_FLAGS        (VIRTGPU_EXECBUF_FENCE_FD_IN | VIRTGPU_EXECBUF_FENCE_FD_OUT | VIRTGPU_EXECBUF_RING_IDX)

#define VIRTGPU_EXECBUF_SYNCOBJ_RESET 0x01

#define VIRTGPU_WAIT_NOWAIT 0x01

#define DRM_VIRTGPU_BLOB_FLAG_HINT_DEFER_MAPPING 0x0001

#define VIRTGPU_CONTEXT_PARAM_CAPSET_ID       0x0001
#define VIRTGPU_CONTEXT_PARAM_NUM_RINGS       0x0002
#define VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK 0x0003
#define VIRTGPU_CONTEXT_PARAM_DEBUG_NAME      0x0004

#define VIRTGPU_EVENT_FENCE_SIGNALED 0x90000000

/* Capset IDs (matches virgl/drm virtgpu) */
#define VIRTGPU_CAPSET_VIRGL            1
#define VIRTGPU_CAPSET_VIRGL2           2
#define VIRTGPU_CAPSET_GFXSTREAM_VULKAN 3
#define VIRTGPU_CAPSET_VENUS            4
#define VIRTGPU_CAPSET_CROSS_DOMAIN     5
#define VIRTGPU_CAPSET_DRM              6

/* Per-context blob flags (kernel internal) */
#define VIRTGPU_CONTEXT_INIT_CAPSET_ID_MASK  0xff
#define VIRTGPU_CONTEXT_INIT_CAPSET_ID_SHIFT 0

/* Maximum resource ID managed by host */
#define VIRTGPU_RESOURCE_ID_INVALID 0

#define VIRTGPU_MAX_CONTEXT_RINGS 64
#define VIRTGPU_MAX_EDID_MODES    64 // EDID modes kept for the boot fallback chain
#define VIRTGPU_DEBUG_NAME_MAX    64

/* Largest command batch submitted to the control queue in one kick. */
#define VIRTGPU_DIRTY_MAX_RECTS 16
#define VIRTGPU_CTRLQ_MAX_BATCH (VIRTGPU_DIRTY_MAX_RECTS + 1)

/* VirtIO GPU protocol: command types (8-bit) */
enum virtio_gpu_ctrl_type {
    /* 2D commands */
    VIRTIO_GPU_CMD_GET_DISPLAY_INFO        = 0x0100,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      = 0x0101,
    VIRTIO_GPU_CMD_RESOURCE_UNREF          = 0x0102,
    VIRTIO_GPU_CMD_SET_SCANOUT             = 0x0103,
    VIRTIO_GPU_CMD_RESOURCE_FLUSH          = 0x0104,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     = 0x0105,
    VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING = 0x0106,
    VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING = 0x0107,
    VIRTIO_GPU_CMD_GET_CAPSET_INFO         = 0x0108,
    VIRTIO_GPU_CMD_GET_CAPSET              = 0x0109,
    VIRTIO_GPU_CMD_GET_EDID                = 0x010a,
    VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID    = 0x010b,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB    = 0x010c,
    VIRTIO_GPU_CMD_SET_SCANOUT_BLOB        = 0x010d,

    /* 3D (virgl) commands */
    VIRTIO_GPU_CMD_CTX_CREATE            = 0x0200,
    VIRTIO_GPU_CMD_CTX_DESTROY           = 0x0201,
    VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE   = 0x0202,
    VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE   = 0x0203,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_3D    = 0x0204,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D   = 0x0205,
    VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D = 0x0206,
    VIRTIO_GPU_CMD_SUBMIT_3D             = 0x0207,
    VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB     = 0x0208,
    VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB   = 0x0209,

    VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
    VIRTIO_GPU_CMD_MOVE_CURSOR   = 0x0301,

    /* Responses */
    VIRTIO_GPU_RESP_OK_NODATA               = 0x1100,
    VIRTIO_GPU_RESP_OK_DISPLAY_INFO         = 0x1101,
    VIRTIO_GPU_RESP_OK_CAPSET_INFO          = 0x1102,
    VIRTIO_GPU_RESP_OK_CAPSET               = 0x1103,
    VIRTIO_GPU_RESP_OK_EDID                 = 0x1104,
    VIRTIO_GPU_RESP_OK_RESOURCE_UUID        = 0x1105,
    VIRTIO_GPU_RESP_OK_MAP_INFO             = 0x1106,
    VIRTIO_GPU_RESP_ERR_UNSPEC              = 0x1200,
    VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY       = 0x1201,
    VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID  = 0x1202,
    VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID = 0x1203,
    VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID  = 0x1204,
    VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER   = 0x1205,
};

/* VirtIO GPU protocol structures (wire format, little-endian) */

struct virtio_gpu_ctrl_hdr {
        uint32_t type;
        uint32_t flags;
        uint64_t fence_id;
        uint32_t ctx_id;
        uint8_t  ring_idx;
        uint8_t  padding[3];
};

struct virtio_gpu_config {
        uint32_t events_read;
        uint32_t events_clear;
        uint32_t num_scanouts;
        uint32_t num_capsets;
};

/* One synchronous control-queue request.  Multiple requests can be published together and completed after a single device notification. */
struct virtgpu_vq_command {
        void *cmd;
        int   cmd_size;
        void *resp;
        int   resp_size;
};

struct virtio_gpu_rect {
        uint32_t x;
        uint32_t y;
        uint32_t width;
        uint32_t height;
};

struct virtio_gpu_box {
        uint32_t x;
        uint32_t y;
        uint32_t z;
        uint32_t w;
        uint32_t h;
        uint32_t d;
};

struct virtio_gpu_display_one {
        struct virtio_gpu_rect r;
        uint32_t               enabled;
        uint32_t               flags;
};

struct virtio_gpu_resp_display_info {
        struct virtio_gpu_ctrl_hdr    hdr;
        struct virtio_gpu_display_one pmodes[16];
};

struct virtio_gpu_create_resource_2d {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   format;
        uint32_t                   width;
        uint32_t                   height;
};

struct virtio_gpu_unref {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   padding;
};

struct virtio_gpu_set_scanout {
        struct virtio_gpu_ctrl_hdr hdr;
        struct virtio_gpu_rect     r;
        uint32_t                   scanout_id;
        uint32_t                   resource_id;
};

struct virtio_gpu_resource_flush {
        struct virtio_gpu_ctrl_hdr hdr;
        struct virtio_gpu_rect     r;
        uint32_t                   resource_id;
        uint32_t                   padding;
};

struct virtio_gpu_transfer_to_host_2d {
        struct virtio_gpu_ctrl_hdr hdr;
        struct virtio_gpu_rect     r;
        uint64_t                   offset;
        uint32_t                   resource_id;
        uint32_t                   padding;
};

struct virtio_gpu_mem_entry {
        uint64_t addr;
        uint32_t length;
        uint32_t padding;
};

struct virtio_gpu_resource_attach_backing {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   nr_entries;
};

struct virtio_gpu_get_capset_info {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   capset_index;
        uint32_t                   padding;
};

struct virtio_gpu_resp_capset_info {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   capset_id;
        uint32_t                   capset_max_version;
        uint32_t                   capset_max_size;
        uint32_t                   padding;
};

struct virtio_gpu_get_capset {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   capset_id;
        uint32_t                   capset_version;
};

struct virtio_gpu_resp_capset {
        struct virtio_gpu_ctrl_hdr hdr;
        uint8_t                    capset_data[];
};

struct virtio_gpu_get_edid {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   scanout_id;
        uint32_t                   padding;
};

struct virtio_gpu_resp_edid {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   size;
        uint32_t                   padding;
        uint8_t                    edid[1024];
};

/* 3D commands */

struct virtio_gpu_ctx_create {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   nlen;
        uint32_t                   context_init;
        char                       debug_name[64];
};

struct virtio_gpu_ctx_destroy {
        struct virtio_gpu_ctrl_hdr hdr;
};

struct virtio_gpu_set_scanout_blob {
        struct virtio_gpu_ctrl_hdr hdr;
        struct virtio_gpu_rect     r;
        uint32_t                   scanout_id;
        uint32_t                   resource_id;
        uint32_t                   width;
        uint32_t                   height;
        uint32_t                   format;
        uint32_t                   padding;
        uint32_t                   strides[4];
        uint32_t                   offsets[4];
};

struct virtio_gpu_cursor_pos {
        uint32_t scanout_id;
        uint32_t x;
        uint32_t y;
        uint32_t padding;
};

struct virtio_gpu_update_cursor {
        struct virtio_gpu_ctrl_hdr   hdr;
        struct virtio_gpu_cursor_pos pos;
        uint32_t                     resource_id;
        uint32_t                     hot_x;
        uint32_t                     hot_y;
        uint32_t                     padding;
};

struct virtio_gpu_ctx_resource {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   padding;
};

struct virtio_gpu_resource_create_3d {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   target;
        uint32_t                   format;
        uint32_t                   bind;
        uint32_t                   width;
        uint32_t                   height;
        uint32_t                   depth;
        uint32_t                   array_size;
        uint32_t                   last_level;
        uint32_t                   nr_samples;
        uint32_t                   flags;
        uint32_t                   padding;
};

struct virtio_gpu_transfer_3d {
        struct virtio_gpu_ctrl_hdr hdr;
        struct virtio_gpu_box      box;
        uint64_t                   offset;
        uint32_t                   resource_id;
        uint32_t                   level;
        uint32_t                   stride;
        uint32_t                   layer_stride;
};

struct virtio_gpu_submit_3d {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   size; // size of command buffer
        uint32_t                   padding;
};

/* Blob commands */

struct virtio_gpu_resource_create_blob {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   blob_mem;
        uint32_t                   blob_flags;
        uint32_t                   nr_entries;
        uint64_t                   blob_id;
        uint64_t                   size;
};

struct virtio_gpu_resource_map_blob {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   padding;
        uint64_t                   offset;
};

struct virtio_gpu_resp_map_info {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   map_info;
        uint32_t                   padding;
};

struct virtio_gpu_resource_unmap_blob {
        struct virtio_gpu_ctrl_hdr hdr;
        uint32_t                   resource_id;
        uint32_t                   padding;
};

/* DRM UAPI structs (fixed-width for x86-64 compat) */

struct drm_virtgpu_map {
        uint64_t offset; // mmap offset (in) / virtual addr (out)
        uint32_t handle;
        uint32_t pad;
};

struct drm_virtgpu_execbuffer {
        uint32_t flags;
        uint32_t size;
        uint64_t command;    // pointer to command buffer
        uint64_t bo_handles; // pointer to BO handle array
        uint32_t num_bo_handles;
        int32_t  fence_fd;
        uint32_t ring_idx;
        uint32_t syncobj_stride;
        uint32_t num_in_syncobjs;
        uint32_t num_out_syncobjs;
        uint64_t in_syncobjs;
        uint64_t out_syncobjs;
};

struct drm_virtgpu_getparam {
        uint64_t param;
        uint64_t value;
};

struct drm_virtgpu_resource_create {
        uint32_t target;
        uint32_t format;
        uint32_t bind;
        uint32_t width;
        uint32_t height;
        uint32_t depth;
        uint32_t array_size;
        uint32_t last_level;
        uint32_t nr_samples;
        uint32_t flags;
        uint32_t bo_handle;
        uint32_t res_handle;
        uint32_t size;
        uint32_t stride;
};

struct drm_virtgpu_execbuffer_syncobj {
        uint32_t handle;
        uint32_t flags;
        uint64_t point;
};

struct drm_virtgpu_resource_info {
        uint32_t bo_handle;
        uint32_t res_handle;
        uint32_t size;
        uint32_t blob_mem;
};

struct drm_virtgpu_3d_transfer {
        uint32_t bo_handle;
        struct {
                uint32_t x;
                uint32_t y;
                uint32_t z;
                uint32_t w;
                uint32_t h;
                uint32_t d;
        } box;
        uint32_t level;
        uint32_t offset;
        uint32_t stride;
        uint32_t layer_stride;
};

struct drm_virtgpu_3d_wait {
        uint32_t handle;
        uint32_t flags;
};

struct drm_virtgpu_get_caps {
        uint32_t cap_set_id;
        uint32_t cap_set_ver;
        uint64_t addr; // user-space pointer for capset data
        uint32_t size;
        uint32_t pad;
};

struct drm_virtgpu_resource_create_blob {
        uint32_t blob_mem;
        uint32_t blob_flags;
        uint32_t bo_handle;
        uint32_t res_handle;
        uint64_t size;
        uint32_t pad;
        uint32_t cmd_size;
        uint64_t cmd;
        uint64_t blob_id;
        uint32_t blob_hints;
        uint32_t pad2;
};

struct drm_virtgpu_context_set_param {
        uint64_t param;
        uint64_t value;
};

struct drm_virtgpu_context_init {
        uint32_t num_params;
        uint32_t pad;
        uint64_t ctx_set_params;
};

/* Pipelined control-queue command buffer (each slot owns one 4K DMA page). */
#define VIRTGPU_VBUF_CMD_MAX        3072U
#define VIRTGPU_VBUF_RESP_MAX       1024U
#define VIRTGPU_VBUF_POOL_SIZE      128U
#define VIRTGPU_VBUF_RESERVED_SLOTS 8U

struct virtio_gpu_device;
struct virtio_gpu_vbuf;
typedef void (*virtgpu_vbuf_cb_t)(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf);

/* Fence timeline driver (one default device timeline + optional per-ring timelines). */
struct virtio_gpu_fence_drv {
        spinlock_t   lock;
        uint64_t     context;
        uint64_t     last_fence_id;
        uint64_t     current_fence_id;
        ilist_node_t fences;
        bool         initialized;
};

/* VirtIO-GPU DMA fence wrapping dma_fence for sync_file / drm_syncobj / WAIT. */
struct virtio_gpu_fence {
        struct dma_fence             f;
        struct virtio_gpu_fence_drv *drv;
        uint64_t                     fence_id;
        uint32_t                     ring_idx;
        bool                         use_ring_idx;
        ilist_node_t                 node;
};

struct virtio_gpu_vbuf {
        uint64_t dma_page_phys;
        uint8_t *dma_page;

        uint32_t cmd_size;
        uint32_t resp_size;

        uint64_t *extra_out_pages;
        size_t    extra_out_count;
        uint32_t  extra_out_last_len;

        uint64_t *extra_in_pages;
        size_t    extra_in_count;
        uint32_t  extra_in_last_len;

        void    *user_resp;
        uint32_t user_resp_size;

        struct virtio_gpu_fence *fence;
        struct drm_gem_object  **objs;
        uint32_t                 num_objs;
        virtgpu_vbuf_cb_t        resp_cb;
        void                    *cb_data;

        int          error;
        bool         done;
        bool         async;
        wait_queue_t waitq;
        ilist_node_t pool_node;
};

struct virtio_gpu_fpriv {
        uint32_t                     ctx_id;
        uint32_t                     context_init;
        uint32_t                     num_rings;
        uint64_t                     ring_idx_mask;
        bool                         context_created;
        bool                         explicit_debug_name;
        char                         debug_name[VIRTGPU_DEBUG_NAME_MAX];
        spinlock_t                   context_lock;
        struct virtio_gpu_fence_drv *ring_fences[VIRTGPU_MAX_CONTEXT_RINGS];
};

struct virtio_gpu_context_attachment {
        struct virtio_gpu_context_attachment *next;
        uint32_t                              ctx_id;
};

/* One free interval of the host-visible shared memory region. */

struct virtgpu_vram_range {
        uint64_t                   start;
        uint64_t                   end;
        struct virtgpu_vram_range *next;
};

/* GEM object wrapper (virtio-gpu specific) */

struct virtio_gpu_object {
        struct drm_gem_object base;
        uint32_t              hw_res_handle; // host-side resource ID
        uint32_t              format;
        uint32_t              width;
        uint32_t              height;
        uint32_t              stride;
        uint32_t              depth;
        uint32_t              array_size;

        bool     dumb;
        bool     created_3d;
        bool     created_blob;
        uint32_t blob_mem;
        uint32_t blob_flags;
        uint64_t blob_id;
        uint32_t ctx_id;
        bool     backing_attached;
        bool     backing_contiguous;

        /* Host-visible (VRAM) blob mapping state */
        bool     is_vram_blob;
        bool     vram_mapped;
        uint64_t vram_offset;
        uint64_t vram_size;
        uint32_t map_info;
        mutex_t  vram_lock;

        spinlock_t                            context_lock;
        struct virtio_gpu_context_attachment *context_attachments;

        /* Backing memory for guest-allocated resources (SG 4K pages or contiguous console_fb) */
        uint64_t                     backing_phys;
        uint64_t                    *backing_pages;
        size_t                       backing_page_count;
        uint32_t                     num_entries;
        struct virtio_gpu_mem_entry *entries;

        /* Latest fence referencing this GEM object */
        spinlock_t        fence_lock;
        struct dma_fence *last_fence;
};

/* Display mode from host */

struct virtio_gpu_display_mode {
        int                    width;
        int                    height;
        int                    vrefresh;
        bool                   enabled;
        struct virtio_gpu_rect rect;
};

struct virtio_gpu_capset_cache {
        uint32_t id;
        uint32_t max_version;
        uint32_t max_size;
        uint32_t cached_version;
        void    *data;
};

/* VirtIO-GPU device instance */

struct virtio_gpu_device {
        struct vp_device  *vp_dev;
        struct drm_device *drm_dev;

        /* Virtqueues: ctrlq (0), cursorq (1) */
        struct vp_virtqueue ctrlq;
        struct vp_virtqueue cursorq;
        spinlock_t          ctrlq_lock; // protects ctrlq descriptor enqueue/pop only
        mutex_t             cursorq_cmd_lock;
        wait_queue_t        cursorq_complete_wait;
        int                 irq_vector;
        bool                irq_enabled;
        pci_irq_state_t     irq_state;

        /* Pipelined control-queue vbuf pool & completion worker */
        spinlock_t              vbuf_pool_lock;
        ilist_node_t            vbuf_free_list;
        uint32_t                vbuf_free_count;
        struct virtio_gpu_vbuf *vbuf_pool;
        wait_queue_t            vbuf_pool_wq;
        wait_queue_t            ctrlq_irq_wq;
        task_t                 *vq_worker_task;
        bool                    vq_worker_running;
        bool                    shutting_down;
        uint64_t                cursorq_dma_cmd_phys;
        void                   *cursorq_dma_cmd;

        /* Feature flags negotiated */
        bool has_virgl;
        bool has_edid;
        bool has_resource_blob;
        bool has_context_init;

        /* Host-visible shared memory (VRAM) allocator */
        bool                       has_host_visible;
        uint64_t                   host_visible_phys;
        uint64_t                   host_visible_size;
        spinlock_t                 vram_alloc_lock;
        struct virtgpu_vram_range *vram_free_list;

        uint32_t                       num_capsets;
        uint64_t                       capset_id_mask;
        spinlock_t                     capset_lock;
        struct virtio_gpu_capset_cache capsets[64];

        /* Display info from host */
        int                            num_scanouts;
        struct virtio_gpu_display_mode scanouts[16];
        bool                           modes_probed; // EDID/scanout probed once

        /* EDID modes of the last connector probe, for the boot fallback chain. */
        struct drm_display_mode *edid_modes[VIRTGPU_MAX_EDID_MODES];
        int                      edid_mode_count;

        /* Resource ID allocator (monotonic) */
        spinlock_t resource_idr_lock;
        uint32_t   next_resource_id;
        spinlock_t context_idr_lock;
        uint32_t   next_context_id;

        /* Fence tracking */
        struct virtio_gpu_fence_drv fence_drv;

        /* Current framebuffer for scanout */
        struct drm_framebuffer   *current_fb;
        struct drm_framebuffer   *console_fb; // console scanout, pinned until teardown
        struct virtio_gpu_object *current_scanout_obj;
        uint32_t                  current_scanout_width;
        uint32_t                  current_scanout_height;
        uint32_t                  current_scanout_stride;
        uint32_t                  current_scanout_offset;
        struct drm_plane         *kms_primary;
        struct drm_crtc          *kms_crtc;
        struct drm_encoder       *kms_encoder;
        struct drm_connector     *kms_connector;
};

/* Framebuffer functions provided by the KMS driver. */
extern const struct drm_framebuffer_funcs virtgpu_fb_funcs;

/* virtgpu.c - driver init / ioctls */
int virtio_gpu_driver_init(bool *display_owned);

/* virtgpu_fence.c - fence timeline helpers */
void                         virtgpu_fence_drv_init(struct virtio_gpu_fence_drv *drv, uint64_t context);
void                         virtgpu_fence_drv_fini(struct virtio_gpu_fence_drv *drv);
struct virtio_gpu_fence_drv *virtgpu_fpriv_get_fence_drv(struct virtio_gpu_device *vgdev, struct virtio_gpu_fpriv *vfpriv, uint32_t ring_idx, bool use_ring_idx);
struct virtio_gpu_fence     *virtgpu_fence_alloc(struct virtio_gpu_fence_drv *drv, uint32_t ring_idx, bool use_ring_idx);
void                         virtgpu_fence_emit(struct virtio_gpu_fence *fence, struct virtio_gpu_ctrl_hdr *hdr);
void                         virtgpu_fence_signal_one(struct virtio_gpu_fence *fence, int error);
void                         virtgpu_object_fence_update(struct virtio_gpu_object *obj, struct dma_fence *fence);
struct dma_fence            *virtgpu_object_fence_get(struct virtio_gpu_object *obj);

/* virtgpu_vq.c - virtqueue helpers */
int                     virtgpu_vq_init(struct virtio_gpu_device *vgdev);
void                    virtgpu_vq_fini(struct virtio_gpu_device *vgdev);
struct virtio_gpu_vbuf *virtgpu_vbuf_alloc(struct virtio_gpu_device *vgdev, bool emergency);
void                    virtgpu_vbuf_free(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf);
void                    virtgpu_vbuf_set_objs(struct virtio_gpu_vbuf *vbuf, struct drm_gem_object **objs, uint32_t num_objs);
int                     virtgpu_vbuf_submit_async(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf);
int                     virtgpu_vbuf_submit_sync(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuf *vbuf);
void                    virtgpu_vq_drain_ctrlq(struct virtio_gpu_device *vgdev);
int                     virtgpu_ctrl_cmd(struct virtio_gpu_device *vgdev, void *cmd, int cmd_size, void *resp, int resp_size, uint64_t *fence_id);
int                     virtgpu_ctrl_cmd_batch(struct virtio_gpu_device *vgdev, struct virtgpu_vq_command *commands, uint32_t count);
int                     virtgpu_cursor_cmd(struct virtio_gpu_device *vgdev, void *cmd, int cmd_size);

/* virtgpu_cmd.c - command encoding */
int virtgpu_cmd_get_display_info(struct virtio_gpu_device *vgdev);
int virtgpu_cmd_get_edid(struct virtio_gpu_device *vgdev, int scanout_id, void *edid, int *edid_size);
int virtgpu_cmd_create_resource_2d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj);
int virtgpu_cmd_create_resource_3d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, const struct drm_virtgpu_resource_create *rc);
int virtgpu_cmd_create_blob(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, const struct drm_virtgpu_resource_create_blob *blob);
int virtgpu_cmd_unref_resource(struct virtio_gpu_device *vgdev, uint32_t res_id);
int virtgpu_cmd_resource_map_blob(struct virtio_gpu_device *vgdev, uint32_t res_id, uint64_t offset, uint32_t *map_info_out);
int virtgpu_cmd_resource_unmap_blob(struct virtio_gpu_device *vgdev, uint32_t res_id);
int virtgpu_cmd_resource_unmap_blob_async(struct virtio_gpu_device *vgdev, uint32_t res_id, virtgpu_vbuf_cb_t cb, void *cb_data);
int virtgpu_cmd_attach_backing(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj);
int virtgpu_cmd_detach_backing(struct virtio_gpu_device *vgdev, uint32_t res_id);
int virtgpu_cmd_transfer_to_host_2d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint64_t offset);
int virtgpu_cmd_transfer_to_host_2d_rect(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, const struct drm_virtgpu_3d_transfer *xf);
int virtgpu_cmd_update_2d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, const struct virtio_gpu_rect *rect, uint64_t offset);
int virtgpu_cmd_update_2d_rects(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, const struct virtio_gpu_rect *rects, const uint64_t *offsets, uint32_t count,
                                const struct virtio_gpu_rect *flush_rect);

/* VirtIO GPU cmd update scanout 2d / 3d. */
int virtgpu_cmd_update_scanout_2d(struct virtio_gpu_device *vgdev, int scanout_id, struct virtio_gpu_object *obj, uint32_t width, uint32_t height, bool set_scanout);
int virtgpu_cmd_update_scanout_3d(struct virtio_gpu_device *vgdev, int scanout_id, struct virtio_gpu_object *obj, uint32_t width, uint32_t height, bool set_scanout);

/* VirtIO GPU cmd transfer 3d (async with fence). */
int virtgpu_cmd_transfer_3d(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint32_t ctx_id, const struct drm_virtgpu_3d_transfer *xf, bool to_host, struct virtio_gpu_fence *fence);

/* VirtIO GPU cmd resource flush. */
int virtgpu_cmd_resource_flush(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, struct virtio_gpu_rect *rect);

/* VirtIO GPU cmd set scanout. */
int virtgpu_cmd_set_scanout(struct virtio_gpu_device *vgdev, int scanout_id, struct virtio_gpu_object *obj);

/* VirtIO GPU cmd set scanout blob. */
int virtgpu_cmd_set_scanout_blob(struct virtio_gpu_device *vgdev, int scanout_id, struct virtio_gpu_object *obj);

/* VirtIO GPU cmd update cursor. */
int virtgpu_cmd_update_cursor(struct virtio_gpu_device *vgdev, uint32_t scanout_id, struct virtio_gpu_object *obj, int32_t x, int32_t y, int32_t hot_x, int32_t hot_y);

/* VirtIO GPU cmd move cursor. */
int virtgpu_cmd_move_cursor(struct virtio_gpu_device *vgdev, uint32_t scanout_id, int32_t x, int32_t y);

/* VirtIO GPU cmd ctx create. */
int virtgpu_cmd_ctx_create(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t context_init, const char *debug_name, uint32_t name_len);

/* VirtIO GPU cmd ctx destroy. */
int virtgpu_cmd_ctx_destroy(struct virtio_gpu_device *vgdev, uint32_t ctx_id);

/* VirtIO GPU cmd ctx attach resource. */
int virtgpu_cmd_ctx_attach_resource(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t resource_id);

/* VirtIO GPU cmd ctx detach resource. */
int virtgpu_cmd_ctx_detach_resource(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t resource_id);
int virtgpu_cmd_ctx_detach_resource_async(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t resource_id);

/* VirtIO GPU cmd unref resource with optional completion callback. */
int virtgpu_cmd_unref_resource_async(struct virtio_gpu_device *vgdev, uint32_t res_id, virtgpu_vbuf_cb_t cb, void *cb_data);

/* VirtIO GPU object attach context. */
int virtgpu_object_attach_context(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint32_t ctx_id);

/* VirtIO GPU object detach context. */
int virtgpu_object_detach_context(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj, uint32_t ctx_id);

/* VirtIO GPU cmd submit 3d (async userspace command submission with SG payload). */
int virtgpu_cmd_submit_3d(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t ring_idx, bool use_ring_idx, const void *cmd, uint32_t size, struct virtio_gpu_fence *fence);
int virtgpu_cmd_submit_3d_user(struct virtio_gpu_device *vgdev, uint32_t ctx_id, uint32_t ring_idx, bool use_ring_idx, uint64_t user_cmd, uint32_t size, struct virtio_gpu_fence *fence,
                               struct drm_gem_object **objs, uint32_t num_objs);

/* VirtIO GPU cmd get capset info. */
int virtgpu_cmd_get_capset_info(struct virtio_gpu_device *vgdev, uint32_t idx, uint32_t *capset_id, uint32_t *max_version, uint32_t *max_size);

/* VirtIO GPU cmd get capset. */
int virtgpu_cmd_get_capset(struct virtio_gpu_device *vgdev, uint32_t capset_id, uint32_t version, void *data, uint32_t max_size);

/* virtgpu_vram.c - host-visible blob VRAM manager */
int  virtgpu_vram_init(struct virtio_gpu_device *vgdev, uint64_t phys, uint64_t size);
void virtgpu_vram_fini(struct virtio_gpu_device *vgdev);
int  virtgpu_vram_alloc(struct virtio_gpu_device *vgdev, uint64_t size, uint64_t *offset_out);
void virtgpu_vram_free(struct virtio_gpu_device *vgdev, uint64_t offset, uint64_t size);
int  virtgpu_vram_map_object(struct virtio_gpu_device *vgdev, struct virtio_gpu_object *obj);

/* virtgpu_gem.c - GEM management */
struct virtio_gpu_object *virtgpu_gem_alloc_object(struct drm_device *dev, size_t size);
struct virtio_gpu_object *virtgpu_gem_alloc_object_ex(struct drm_device *dev, size_t size, bool contiguous);
void                      virtgpu_gem_free_object(struct drm_gem_object *obj);
int                       virtgpu_gem_mmap(struct drm_device *dev, struct drm_gem_object *gem, struct vm_area *vma, size_t obj_offset, size_t size, int flags);
int                       virtgpu_gem_dumb_create(struct drm_file *file_priv, struct drm_device *dev, struct drm_mode_create_dumb *args);
int                       virtgpu_gem_dumb_map_offset(struct drm_file *file_priv, struct drm_device *dev, uint32_t handle, uint64_t *offset);
int                       virtgpu_gem_prime_export(struct drm_device *dev, struct drm_gem_object *obj, int *prime_fd);
struct drm_gem_object    *virtgpu_gem_prime_import(struct drm_device *dev, void *dma_buf);

/* GPU probe callback - registered by drivers/gpu/gpu_drivers.c */
int   virtio_gpu_probe(bool *display_owned);
void  virtio_gpu_module_exit(void);
void *virtio_gpu_get_device(void);

/* virtgpu_kms.c - KMS display pipeline */
int  virtgpu_kms_init(struct virtio_gpu_device *vgdev);
void virtgpu_kms_fini(struct virtio_gpu_device *vgdev);

/* DRM fourcc -> VirtIO GPU format constant; 0 if unsupported. */
uint32_t virtgpu_drm_format_to_virtio(uint32_t drm_fourcc);

/* Resource ID management */
uint32_t virtgpu_resource_id_alloc(struct virtio_gpu_device *vgdev);

/* Page-flip helper used by the KMS atomic commit path. */
int virtgpu_page_flip(struct virtio_gpu_device *vgdev, struct drm_framebuffer *fb, struct drm_framebuffer *old_fb);

#endif // INCLUDE_VIRTGPU_DRV_H_
