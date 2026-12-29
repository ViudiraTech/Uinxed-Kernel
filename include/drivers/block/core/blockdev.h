/*
 *
 *      blockdev.h
 *      Block device abstraction layer
 *
 *      2026/7/23 By Rainy101112 & JiTianYu391
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_BLOCKDEV_H_
#define INCLUDE_BLOCKDEV_H_

#include <libs/std/stdbool.h>
#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

/* Sector size assumed by the block layer */
#define BLOCKDEV_SECTOR_SIZE 512

/* Linux block-device ioctls used by storage probing tools and QEMU. */
#define BLKROGET             0x125e
#define BLKGETSIZE           0x1260
#define BLKSSZGET            0x1268
#define BLKGETSIZE64         0x80081272
#define BLKPBSZGET           0x127b
#define CDROM_GET_CAPABILITY 0x5331
#define CDROM_NEXT_WRITABLE  0x5394

/* Ops dispatch macro - mirrors VFS callbackof() */
#define blk_ops(dev, _name_) (blk_ops_table[(dev)->ops_id]->_name_)

/* Drive encoding; bit 4 is also a drive-index bit, so the floppy flag is tested last. */
#define BLKDEV_AHCI_FLAG   0x80
#define BLKDEV_ATAPI_FLAG  0x20
#define BLKDEV_NVME_FLAG   0x40
#define BLKDEV_FLOPPY_FLAG 0x10
#define BLKDEV_DRIVE_MASK  0x1F

/* Forward declaration */
struct blockdev_device;

/* Block device operations callback table */
typedef struct blockdev_ops {
        int (*read_sectors)(const struct blockdev_device *dev, uint64_t lba, uint32_t count, void *buf);
        int (*write_sectors)(const struct blockdev_device *dev, uint64_t lba, uint32_t count, const void *buf);
        int (*flush)(const struct blockdev_device *dev);
        void (*retain)(const struct blockdev_device *dev);
        void (*release)(const struct blockdev_device *dev);
        int (*revalidate)(struct blockdev_device *dev);
} *blockdev_ops_t;

typedef struct blockdev_device {
        uint8_t  ops_id;
        void    *backend_data;
        uint8_t  drive;
        uint32_t sector_size;
        uint64_t base_lba;
        uint64_t sector_count;
        bool     read_only;
        bool     optical;
        uint32_t next_writable;
        bool     sequential; // optical writes must start at the next writable address
} blockdev_device_t;

/* Global ops table - populated by driver init */
extern blockdev_ops_t *blk_ops_table;

/* Register a block device backend. Returns type id (>=1), or negative errno. */
int blockdev_register_type(blockdev_ops_t ops);

/* Open an IDE disk (drive 0-3) */
int blockdev_open_ide(uint8_t drive, blockdev_device_t *device);

/* Open an NVMe namespace. `ns` is an opaque pointer to an nvme_namespace_t. */
int blockdev_open_nvme(void *ns, blockdev_device_t *device);

/* Open an ATAPI CD/DVD drive */
int blockdev_open_atapi(uint8_t drive, blockdev_device_t *device);

/* Open an AHCI SATA (ATA) drive by raw index */
int blockdev_open_ahci(uint8_t drive, blockdev_device_t *device);

/* Open an AHCI SATAPI (CD/DVD) drive by raw index */
int blockdev_open_ahci_atapi(uint8_t drive, blockdev_device_t *device);

/* Open a drive by encoded ID (see BLKDEV_AHCI_FLAG / BLKDEV_ATAPI_FLAG) */
int blockdev_open_drive(uint8_t drive, blockdev_device_t *device);

/* Parse a drive name ("hda", "sda", "sr0", "nvme0n1", ...) into an encoded drive ID */
int blockdev_parse_drive(const char *name, uint8_t *drive);

/* Parse disk and partition names. A partition value of zero names the whole disk. */
int blockdev_parse_name(const char *name, uint8_t *drive, uint32_t *partition);

/* Format a SCSI-style disk name (sda ... sdz, sdaa ...). */
int blockdev_format_disk_name(char *buffer, size_t size, uint32_t index);

/* Open a whole disk or a numbered MBR/GPT partition by its disk name. */
int blockdev_open_name(const char *name, blockdev_device_t *device);

/* Create a partition view of a parent block device. Copies the parent's ops_id and wraps base_lba/sector_count. */
int blockdev_open_partition(const blockdev_device_t *parent, uint64_t first_lba, uint64_t sector_count, blockdev_device_t *device);

/* Read `count` sectors starting at `lba` into `buffer` */
int blockdev_read_sectors(const blockdev_device_t *device, uint64_t lba, uint32_t count, void *buffer);

/* Write `count` sectors starting at `lba` from `buffer` */
int blockdev_write_sectors(blockdev_device_t *device, uint64_t lba, uint32_t count, const void *buffer);

/* Commit volatile device write caches, if the backend provides one. */
int blockdev_flush(const blockdev_device_t *device);

/* Refresh removable-media geometry; fixed disks pass through unchanged. */
int blockdev_revalidate(blockdev_device_t *device);

/* True when the descriptor's sector geometry can address storage. */
bool blockdev_geometry_valid(const blockdev_device_t *device);

/* Hold/drop a backend reference for copied blockdev descriptors. */
void blockdev_retain(const blockdev_device_t *device);
void blockdev_release(const blockdev_device_t *device);

/* Byte-granularity read (handles partial sectors internally) */
int blockdev_read_bytes(const blockdev_device_t *device, uint64_t offset, void *buffer, size_t size);

/* Byte-granularity write (read-modify-write for partial sectors) */
int blockdev_write_bytes(blockdev_device_t *device, uint64_t offset, const void *buffer, size_t size);

#endif // INCLUDE_BLOCKDEV_H_
