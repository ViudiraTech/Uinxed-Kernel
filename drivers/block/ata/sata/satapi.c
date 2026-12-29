/*
 *
 *      satapi.c
 *      AHCI SATAPI (ATAPI over AHCI) driver
 *
 *      2026/7/23 By Rainy101112
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <arch/misc/common.h>
#include <drivers/block/ata/pata/atapi.h>
#include <drivers/block/ata/pata/ide.h>
#include <drivers/block/ata/sata/ahci.h>
#include <drivers/block/ata/sata/satapi.h>
#include <kernel/debug/printk.h>
#include <kernel/timer/timer.h>
#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/byteorder.h>

#if CONFIG_ATA

#    define SATAPI_CDB_LEN     16
#    define SATAPI_READ_BYTES  (8u * 4096u)
#    define SATAPI_INQUIRY_LEN 36

ahci_satapi_device_t ahci_satapi_devices[AHCI_MAX_DEVICES];
int                  ahci_satapi_device_count = 0;

/* Restart the port engine to release a failed command's PxCI bit. */
static void satapi_port_recover(ahci_port_state_t *port)
{
    volatile uint8_t *p = port->port_mmio;
    int               tout;

    ahci_write32(p, PORT_CMD, ahci_read32(p, PORT_CMD) & ~PORT_CMD_ST);

    tout = 500000;
    while (ahci_read32(p, PORT_CMD) & PORT_CMD_CR)
        if (--tout <= 0) return;

    ahci_write32(p, PORT_CMD, ahci_read32(p, PORT_CMD) | PORT_CMD_ST);

    tout = 500000;
    while (!(ahci_read32(p, PORT_CMD) & PORT_CMD_CR))
        if (--tout <= 0) return;
}

/* Issue an ATAPI packet command via AHCI */
static int satapi_issue_packet(ahci_port_state_t *port, int slot, const uint8_t *cdb, uint16_t cdb_len, uint8_t direction, int is_dma, uint64_t buf_phys, uint32_t byte_count)
{
    (void)direction;
    volatile hba_cmd_header_t *hdr = &port->cmd_list[slot];
    volatile uint8_t          *p   = port->port_mmio;
    int                        tout;

    memset((void *)port->cmd_tbl->acmd, 0, 16);
    memcpy((void *)port->cmd_tbl->acmd, cdb, (cdb_len < 16) ? cdb_len : 16);

    fis_reg_h2d_t cfis;
    memset(&cfis, 0, sizeof(cfis));
    cfis.fis_type = FIS_TYPE_REG_H2D;
    cfis.c        = 1;
    cfis.command  = ATA_CMD_PACKET;
    cfis.featurel = is_dma ? 1 : 0;

    /* The FIS limits a PIO phase. The PRDT covers the entire command. */
    uint16_t phase_limit = byte_count > 0xfffe ? 32768 : byte_count;
    cfis.lba1            = (uint8_t)phase_limit;
    cfis.lba2            = phase_limit >> 8;
    cfis.device          = 0;
    memcpy((void *)port->cmd_tbl->cfis, &cfis, 5 * sizeof(uint32_t));

    hdr->cfl = CFL_DWORDS;
    hdr->a   = 1;

    /*
     * For ATAPI, w=0 means device-to-host (read), w=1 means host-to-device
     * (write).  The direction follows the SCSI command opcode, so a write CDB
     * sets the bit here instead of the transfer being assumed read-only.
     */
    hdr->w     = (ahci_satapi_cmd_type(cdb[0]) == ATAPI_WRITE) ? 1 : 0;
    hdr->prdtl = byte_count ? 1 : 0;
    hdr->prdbc = 0;
    hdr->p     = 1;

    if (byte_count) {
        volatile hba_prdt_entry_t *prdt = &port->cmd_tbl->prdt_entry[0];
        prdt->dba                       = (uint32_t)(buf_phys & 0xFFFFFFFFULL);
        prdt->dbau                      = (uint32_t)(buf_phys >> 32);
        prdt->dbc                       = byte_count - 1;
        prdt->i                         = 1;
    }

    hdr->ctba  = (uint32_t)(port->ct_phys & 0xFFFFFFFFULL);
    hdr->ctbau = (uint32_t)(port->ct_phys >> 32);

    tout = 1000000;
    while (ahci_read32(p, PORT_TFDATA) & 0x80)
        if (--tout <= 0) return -ETIMEDOUT;

    ahci_write32(p, PORT_IRQ_STAT, 0xFFFFFFFF);
    dma_write_barrier();
    ahci_write32(p, PORT_CI, (uint32_t)(1 << slot));

    uint64_t deadline = timer_monotonic_ns() + ((hdr->w || cdb[0] == GPCMD_FLUSH_CACHE) ? 30000000000ULL : 2000000000ULL);
    while (1) {
        if (!(ahci_read32(p, PORT_CI) & (uint32_t)(1 << slot))) break;
        if (ahci_read32(p, PORT_IRQ_STAT) & PORT_IRQ_TF_ERR) {
            ahci_write32(p, PORT_IRQ_STAT, PORT_IRQ_TF_ERR);
            satapi_port_recover(port);
            return -EIO;
        }
        if (timer_monotonic_ns() >= deadline) {
            satapi_port_recover(port);
            return -ETIMEDOUT;
        }
    }

    if (ahci_read32(p, PORT_TFDATA) & 0x01) {
        satapi_port_recover(port);
        return -EIO;
    }

    dma_read_barrier();
    if (byte_count && hdr->prdbc != byte_count) return -EIO;
    return 0;
}

/* Register SATAPI devices discovered by the AHCI probe. */
void ahci_satapi_init(void)
{
    ahci_satapi_device_count = 0;
    uint8_t sr_idx           = 0;

    for (uint8_t d = 0; d < 4; d++)
        if (atapi_devices[d].reserved && atapi_devices[d].type == IDE_ATAPI) sr_idx++;
    for (int i = 0; i < AHCI_MAX_DEVICES; i++) {
        if (!ahci_devices[i].reserved || ahci_devices[i].type != AHCI_DEV_SATAPI) continue;

        uint8_t port_idx = ahci_devices[i].port;
        uint8_t hw_port  = ahci_ports[port_idx].port_no;

        ahci_satapi_device_t *sdev = &ahci_satapi_devices[i];
        memset(sdev, 0, sizeof(*sdev));
        sdev->reserved   = 1;
        sdev->port_idx   = port_idx;
        sdev->device_idx = (uint8_t)i;

        uint32_t lba_sz = 0, blk_sz = 0;
        uint8_t  cap_ret = ahci_satapi_read_capacity((uint8_t)i, &lba_sz, &blk_sz);
        if (cap_ret == 0) {
            sdev->lba_size              = lba_sz;
            sdev->blk_size              = blk_sz;
            ahci_devices[i].size        = lba_sz;
            ahci_devices[i].sector_size = blk_sz;
        }

        (void)ahci_satapi_inquiry((uint8_t)i, ahci_devices[i].model, sizeof(ahci_devices[i].model));
        plogk("ahci-satapi: Registered sr%u on AHCI port %u (%u blocks x %u bytes, \"%s\")\n", sr_idx, hw_port, sdev->lba_size, sdev->blk_size, ahci_devices[i].model);

        sr_idx++;
        ahci_satapi_device_count++;
    }
}

/* Read sectors from a SATAPI device via READ(12). */
int ahci_satapi_read_sectors(uint8_t drive, uint8_t numsects, uint32_t lba, void *buffer)
{
    if (drive >= AHCI_MAX_DEVICES || !ahci_satapi_devices[drive].reserved) return -ENODEV;

    ahci_port_state_t *port     = &ahci_ports[ahci_satapi_devices[drive].port_idx];
    uint32_t           blk_size = ahci_satapi_devices[drive].blk_size;
    if (blk_size == 0) blk_size = 2048;

    uint8_t *out        = buffer;
    uint8_t  left       = numsects;
    uint8_t  max_blocks = (uint8_t)(SATAPI_READ_BYTES / blk_size);
    if (!max_blocks) return -E2BIG;

    /* Serialise with concurrent I/O on the same port (shared cmd_tbl/dma_buf). */
    spin_lock(&port->lock);
    while (left) {
        uint8_t  chunk       = left > max_blocks ? max_blocks : left;
        uint32_t total_bytes = (uint32_t)chunk * blk_size;
        uint8_t  cdb[SATAPI_CDB_LEN];

        memset(cdb, 0, sizeof(cdb));
        cdb[0] = GPCMD_READ_12;
        cdb[2] = (lba >> 24) & 0xFF;
        cdb[3] = (lba >> 16) & 0xFF;
        cdb[4] = (lba >> 8) & 0xFF;
        cdb[5] = lba & 0xFF;
        cdb[6] = (chunk >> 24) & 0xFF;
        cdb[7] = (chunk >> 16) & 0xFF;
        cdb[8] = (chunk >> 8) & 0xFF;
        cdb[9] = chunk & 0xFF;

        int slot = ahci_find_slot(port);
        if (slot < 0) {
            static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
            if (ratelimit_allow(&ratelimit)) plogk("ahci-satapi: drive %u: no free command slot for read at LBA %u\n", drive, lba);
            spin_unlock(&port->lock);
            return -EBUSY;
        }

        int ret = satapi_issue_packet(port, slot, cdb, 12, SATAPI_PROT_PIO, 0, port->dma_buf_phys, total_bytes);
        if (ret != 0) {
            static DEFINE_RATELIMIT_STATE(ratelimit, PRINTK_RATELIMIT_TICKS, PRINTK_RATELIMIT_BURST);
            if (ratelimit_allow(&ratelimit)) plogk("ahci-satapi: drive %u: read error at LBA %u: %d\n", drive, lba, ret);
            spin_unlock(&port->lock);
            return ret;
        }
        memcpy(out, port->dma_buf, total_bytes);
        out += total_bytes;
        lba += chunk;
        left -= chunk;
    }
    spin_unlock(&port->lock);
    return 0;
}

/* Send a raw ATAPI packet command over AHCI. */
uint8_t ahci_satapi_send_packet(uint8_t drive, const uint8_t *cdb, uint32_t byte_limit, uint8_t direction, void *buf, size_t *xfer_len)
{
    if (drive >= AHCI_MAX_DEVICES || !ahci_satapi_devices[drive].reserved || !cdb || byte_limit > SATAPI_DMA_PAGES * 4096U) return 0xFF;
    bool write = ahci_satapi_cmd_type(cdb[0]) == ATAPI_WRITE;
    if (write && (direction == SATAPI_PROT_NODATA || !buf || !xfer_len || !byte_limit || *xfer_len != byte_limit)) return 0xFF;
    ahci_port_state_t *port = &ahci_ports[ahci_satapi_devices[drive].port_idx];

    spin_lock(&port->lock);
    int slot = ahci_find_slot(port);
    if (slot < 0) {
        spin_unlock(&port->lock);
        return 0xFE;
    }

    int ret;
    if (direction == SATAPI_PROT_NODATA) {
        ret = satapi_issue_packet(port, slot, cdb, 12, direction, 0, 0, 0);
    } else {
        uint32_t bytes = byte_limit;
        if (write) memcpy(port->dma_buf, buf, bytes);
        ret = satapi_issue_packet(port, slot, cdb, 12, direction, 0, port->dma_buf_phys, bytes);
        if (ret == 0 && !write && buf && xfer_len) {
            size_t copy_len = (*xfer_len < bytes) ? *xfer_len : bytes;
            memcpy(buf, port->dma_buf, copy_len);
            *xfer_len = copy_len;
        }
    }
    spin_unlock(&port->lock);
    return (uint8_t)(ret != 0 ? 0xFF : 0);
}

/* Select the ATA packet protocol locally for SCSI multimedia commands. */
uint8_t ahci_satapi_mmc_packet(uint8_t drive, const uint8_t *cdb, uint32_t bytes, void *buffer, size_t *length)
{
    return ahci_satapi_send_packet(drive, cdb, bytes, bytes ? SATAPI_PROT_PIO : SATAPI_PROT_NODATA, buffer, length);
}

/* TEST UNIT READY */
uint8_t ahci_satapi_test_unit_ready(uint8_t drive)
{
    uint8_t cdb[SATAPI_CDB_LEN] = {GPCMD_TEST_UNIT_READY, 0, 0, 0, 0, 0};
    return ahci_satapi_send_packet(drive, cdb, 0, SATAPI_PROT_NODATA, NULL, NULL);
}

/* READ CAPACITY */
uint8_t ahci_satapi_read_capacity(uint8_t drive, uint32_t *lba_size, uint32_t *blk_size)
{
    uint8_t cdb[SATAPI_CDB_LEN] = {GPCMD_READ_CAPACITY, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t cap_buf[8]          = {0};
    size_t  len                 = 8;
    uint8_t err;

    if (!lba_size || !blk_size) return 0xFF;
    err = ahci_satapi_send_packet(drive, cdb, 8, SATAPI_PROT_PIO, cap_buf, &len);
    if (err) return err;

    *lba_size = load_be32(cap_buf) + 1;
    *blk_size = load_be32(cap_buf + 4);

    return 0;
}

/* Fetch sense data after a failed packet command. */
static int satapi_request_sense(uint8_t drive, uint8_t *sense_key, uint8_t *asc)
{
    uint8_t cdb[SATAPI_CDB_LEN] = {GPCMD_REQUEST_SENSE, 0, 0, 0, SCSI_SENSE_BUFFER_SIZE, 0};
    uint8_t sense[SCSI_SENSE_BUFFER_SIZE];
    size_t  len = sizeof(sense);

    memset(sense, 0, sizeof(sense));
    if (ahci_satapi_send_packet(drive, cdb, SCSI_SENSE_BUFFER_SIZE, SATAPI_PROT_PIO, sense, &len)) return -EIO;

    *sense_key = sense[2] & 0x0F;
    *asc       = sense[12];
    return 0;
}

/* Refresh capacity after a possible disc change. */
int ahci_satapi_revalidate(uint8_t drive, uint32_t *lba_size, uint32_t *blk_size)
{
    uint32_t lba = 0;
    uint32_t blk = 0;

    if (drive >= AHCI_MAX_DEVICES || !ahci_satapi_devices[drive].reserved) return -ENODEV;
    if (!lba_size || !blk_size) return -EINVAL;

    for (int attempt = 0; attempt < 20; attempt++) {
        uint8_t key = 0;
        uint8_t asc = 0;
        uint8_t retryable;

        if (ahci_satapi_read_capacity(drive, &lba, &blk) == 0) {
            if (lba == 0 || blk == 0 || blk > 4096) {
                ahci_satapi_devices[drive].lba_size = 0;
                ahci_devices[drive].size            = 0;
                return -ENOMEDIUM;
            }
            ahci_satapi_devices[drive].lba_size = lba;
            ahci_satapi_devices[drive].blk_size = blk;
            ahci_devices[drive].size            = lba;
            ahci_devices[drive].sector_size     = blk;
            *lba_size                           = lba;
            *blk_size                           = blk;
            return EOK;
        }
        lba = 0;
        blk = 0;

        /*
         * A new disc reports unit attention or becoming ready; 0x3A also means empty,
         * so it gets only two quick retries; REQUEST SENSE clears the unit attention.
         */
        retryable = 0;
        if (satapi_request_sense(drive, &key, &asc) == 0) {
            if ((key == 6 && asc == 0x28) || (key == 2 && asc == 0x3a)) __atomic_store_n(&ahci_satapi_devices[drive].write_protected, 0, __ATOMIC_RELEASE);
            if ((key == 6 && asc == 0x28) || (key == 2 && (asc == 0x04 || asc == 0x11))) {
                retryable = 2;
            } else if (key == 2 && asc == 0x3A && attempt < 2) {
                retryable = 1;
            }
        }
        if (!retryable) break;
        if (retryable == 2) msleep(50);
    }

    ahci_satapi_devices[drive].lba_size = 0;
    ahci_devices[drive].size            = 0;

    return -ENOMEDIUM;
}

/* Send INQUIRY, writing the vendor and product identification into model */
uint8_t ahci_satapi_inquiry(uint8_t drive, char *model, size_t model_size)
{
    uint8_t cdb[SATAPI_CDB_LEN] = {GPCMD_INQUIRY, 0, 0, 0, SATAPI_INQUIRY_LEN, 0, 0, 0, 0, 0};
    uint8_t inquiry[SATAPI_INQUIRY_LEN];
    size_t  len = sizeof(inquiry);
    uint8_t err;
    size_t  out = 0;

    if (!model || !model_size) return 0xFF;
    memset(inquiry, 0, sizeof(inquiry));
    err = ahci_satapi_send_packet(drive, cdb, (uint16_t)sizeof(inquiry), SATAPI_PROT_PIO, inquiry, &len);
    if (err) return err;

    /* Vendor is 8 bytes at offset 8, product 16 at offset 16, both space padded. */
    for (uint8_t field = 0; field < 2; field++) {
        const uint8_t *src  = inquiry + (field ? 16 : 8);
        size_t         size = field ? 16 : 8;

        while (size && src[size - 1] == ' ') size--;
        if (!size) continue;
        if (out && out + 1 < model_size) model[out++] = ' ';
        for (size_t k = 0; k < size && out + 1 < model_size; k++) model[out++] = (char)src[k];
    }
    model[out] = 0;
    return 0;
}

/* Classify an ATAPI opcode by its data-transfer type. */
int ahci_satapi_cmd_type(uint8_t opcode)
{
    switch (opcode) {
        case GPCMD_READ_10 :
        case GPCMD_READ_12 :
            return ATAPI_READ;
        case GPCMD_WRITE_10 :
        case GPCMD_WRITE_12 :
            return ATAPI_WRITE;
        case GPCMD_READ_CD :
            return ATAPI_READ_CD;
        default :
            return ATAPI_MISC;
    }
}

#endif
