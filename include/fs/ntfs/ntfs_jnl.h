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

/* LFS 1.1 page layout and record types. */
#define NTFS_LFS_PAGE_SIZE   4096U
#define NTFS_LFS_DATA_OFFSET 64U
#define NTFS_LFS_HEADER_SIZE 48U
#define NTFS_LFS_RECORD      1U
#define NTFS_LFS_RESTART     2U

/* Restart area and record flags. */
#define NTFS_LFS_CLEAN   2U
#define NTFS_LFS_MULTI   1U
#define NTFS_LFS_NO_REDO 2U
#define NTFS_LFS_NO_UNDO 4U

/* NTFS client record layout. */
#define NTFS_JNL_TX_ID          24U
#define NTFS_JNL_OAT_ENTRY_SIZE 40U
#define NTFS_JNL_RESTART_SIZE   112U
#define NTFS_JNL_FORGET_SIZE    40U
#define NTFS_JNL_REF_MASK       0xffffffffffffULL

/* Bounds for staging and replay. */
#define NTFS_JNL_MAX_RUNS    256
#define NTFS_JNL_MAX_LCNS    8U
#define NTFS_JNL_MAX_ATTRS   16U
#define NTFS_JNL_MAX_UPDATES 32768U
#define NTFS_JNL_MAX_PAGES   4096U
#define NTFS_JNL_MAX_RECORDS 65536U

/* NTFS client operations supported by the journal. */
enum ntfs_jnl_operation {
    NTFS_JNL_INITIALIZE_FILE    = 2,
    NTFS_JNL_DEALLOCATE_FILE    = 3,
    NTFS_JNL_UPDATE_NONRESIDENT = 8,
    NTFS_JNL_FORGET             = 27,
    NTFS_JNL_OPEN_ATTRIBUTE     = 28,
};

/* Identify a metadata stream by its file reference and attribute type. */
typedef struct ntfs_jnl_stream {
        uint64_t ref;
        uint32_t type;
} ntfs_jnl_stream_t;

/* A staged stream range with its new bytes followed by optional undo data. */
typedef struct ntfs_jnl_update {
        struct ntfs_jnl_update *next;
        uint64_t                offset;
        uint64_t                lcn[NTFS_JNL_MAX_LCNS];
        uint16_t                count;
        uint16_t                stream;
        uint16_t                size;
        uint16_t                undo;
        bool                    reclaimed;
        uint8_t                 data[];
} ntfs_jnl_update_t;

/* Decoded LFS restart area and NTFS client state. */
typedef struct ntfs_jnl_restart {
        uint64_t current;
        uint64_t restart;
        uint64_t oldest;
        uint32_t revision;
        uint16_t client;
        uint16_t flags;
        uint16_t usn;
} ntfs_jnl_restart_t;

/* Per-mount journal state shared by the writer and recovery code. */
typedef struct ntfs_journal {
        struct ntfs_mount *mnt;

        /* $LogFile runlist and LSN geometry. */
        int                runs;
        int64_t            vcn[NTFS_JNL_MAX_RUNS];
        int64_t            lcn[NTFS_JNL_MAX_RUNS];
        int64_t            run[NTFS_JNL_MAX_RUNS];
        uint32_t           size;
        uint32_t           bits;
        uint32_t           first;
        uint32_t           preferred;
        uint32_t           next_tail;
        uint32_t           update_count;
        ntfs_jnl_restart_t state;

        /* Open attributes and pending updates for one transaction. */
        uint64_t           mft_ref;
        uint64_t           bitmap_ref;
        ntfs_jnl_stream_t  streams[NTFS_JNL_MAX_ATTRS];
        unsigned int       nstreams;
        ntfs_jnl_update_t *head;
        ntfs_jnl_update_t *tail;

        /* Packed page buffer and record chain position. */
        uint8_t  page[NTFS_LFS_PAGE_SIZE];
        uint32_t pos;
        uint32_t used;
        uint32_t pages_left;
        uint32_t last_len;
        uint32_t page_count;
        uint32_t page_index;
        uint64_t sequence;
        uint64_t previous;
        uint64_t last;
} ntfs_journal_t;

/* Open the volume's $LogFile and inspect its restart state. */
int ntfs_jnl_open(struct ntfs_mount *mnt, ntfs_journal_t **out);

/* Release the journal and any pending updates. */
void ntfs_jnl_close(ntfs_journal_t *journal);

/* Capture a stream update before fs_txn splits it into sectors. */
int ntfs_jnl_stage(ntfs_journal_t *journal, uint64_t ref, uint32_t type, uint64_t offset, const uint8_t *data, size_t size, int count, const int64_t *vcn, const int64_t *lcn, const int64_t *run);

/* Return the NTFS transaction backend. */
const fs_txn_backend_ops_t *ntfs_jnl_backend_ops(void);

#endif // INCLUDE_NTFS_JNL_H_
