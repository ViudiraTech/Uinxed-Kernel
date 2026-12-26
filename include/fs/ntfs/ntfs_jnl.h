/*
 *
 *      ntfs_jnl.h
 *      New Technology File System - write-ahead transaction log in $LogFile
 *
 *      2026/12/20 MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_NTFS_JNL_H_
#define INCLUDE_NTFS_JNL_H_

#include <fs/core/fs_txn.h>

#define NTFS_JNL_MAGIC_LEN 8

/* Header offsets (block 0). */
#define NTFS_JNL_HDR_VERSION      8
#define NTFS_JNL_HDR_BLOCK_SIZE   12
#define NTFS_JNL_HDR_TOTAL_BLOCKS 16
#define NTFS_JNL_HDR_SEQUENCE     20
#define NTFS_JNL_HDR_START        24
#define NTFS_JNL_HDR_HEAD         28
#define NTFS_JNL_HDR_CRC          36

/* Shared block prefix: magic[8], kind u32, sequence u32. */
#define NTFS_JNL_BLK_KIND     8
#define NTFS_JNL_BLK_SEQUENCE 12

/* TX descriptor. */
#define NTFS_JNL_TX_COUNT 16
#define NTFS_JNL_TX_CRC   24

/* CHUNK header. */
#define NTFS_JNL_CHUNK_INDEX   16
#define NTFS_JNL_CHUNK_PAYLOAD 20
#define NTFS_JNL_CHUNK_HOME    24
#define NTFS_JNL_CHUNK_CRC     32

/* COMMIT block. */
#define NTFS_JNL_COMMIT_COUNT 16
#define NTFS_JNL_COMMIT_TXCRC 20
#define NTFS_JNL_COMMIT_CRC   24

#define NTFS_JNL_VERSION     1U
#define NTFS_JNL_KIND_TX     1U
#define NTFS_JNL_KIND_COMMIT 2U
#define NTFS_JNL_KIND_CHUNK  3U

extern const uint8_t ntfs_jnl_magic[NTFS_JNL_MAGIC_LEN];

typedef struct ntfs_jnl_record {
        uint64_t                home_block;
        uint8_t                *data;
        struct ntfs_jnl_record *next;
} ntfs_jnl_record_t;

typedef struct ntfs_journal {
        struct ntfs_mount *mnt;
        uint32_t           block_size;
        uint32_t           total_blocks;
        uint32_t           ring_blocks;
        uint8_t           *header;
        uint64_t           data_size;
        int                run_count;
        int64_t            vcn[256];
        int64_t            lcn[256];
        int64_t            run[256];

        /* Committed ring state, mirrored in the header block. */
        uint32_t sequence;
        uint32_t start;
        uint32_t head;

        /* Current (not yet committed) transaction. */
        ntfs_jnl_record_t *records;
        ntfs_jnl_record_t *tail;
        uint32_t           record_count;
        uint32_t           tx_cursor;
        uint32_t           tx_sequence;
        uint32_t           next_cursor;
        int                in_commit;
        int                header_started;
} ntfs_journal_t;

/* Open the NTFS journal stored in $LogFile (MFT record 2). */
int ntfs_jnl_open(struct ntfs_mount *mnt, ntfs_journal_t **out);

/* Release a journal instance and all staged transaction records. */
void ntfs_jnl_close(ntfs_journal_t *journal);

/* Return the fs_txn backend operations driving the NTFS journal. */
const fs_txn_backend_ops_t *ntfs_jnl_backend_ops(void);

#endif // INCLUDE_NTFS_JNL_H_
