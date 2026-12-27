/*
 *
 *      cpio.h
 *      newc CPIO archive reader
 *
 *      2025/11/2 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#ifndef INCLUDE_CPIO_H_
#define INCLUDE_CPIO_H_

#include <libs/std/stdbool.h>
#include <libs/std/stddef.h>
#include <libs/std/stdint.h>

#define CPIO_NAME_MAX    4096
#define CPIO_MODE_IFMT   0170000
#define CPIO_MODE_IFIFO  0010000
#define CPIO_MODE_IFCHR  0020000
#define CPIO_MODE_IFDIR  0040000
#define CPIO_MODE_IFBLK  0060000
#define CPIO_MODE_IFREG  0100000
#define CPIO_MODE_IFLNK  0120000
#define CPIO_MODE_IFSOCK 0140000

#define CPIO_HEADER_SIZE    110
#define CPIO_NEWC_MAGIC     "070701"
#define CPIO_NEWC_CRC_MAGIC "070702"
#define CPIO_NEWC_END       1

/* On-disk layout of a newc archive header.  Numeric fields are fixed-width ASCII hexadecimal. */
typedef struct {
        char c_magic[6];
        char c_ino[8];
        char c_mode[8];
        char c_uid[8];
        char c_gid[8];
        char c_nlink[8];
        char c_mtime[8];
        char c_filesize[8];
        char c_devmajor[8];
        char c_devminor[8];
        char c_rdevmajor[8];
        char c_rdevminor[8];
        char c_namesize[8];
        char c_check[8];
} cpio_newc_header_t;

_Static_assert(sizeof(cpio_newc_header_t) == CPIO_HEADER_SIZE, "newc header layout mismatch");

/* One decoded newc archive entry.  name is a NUL-terminated archive name that the reader does not normalize. */
typedef struct {
        const char    *name;
        size_t         name_length;
        const uint8_t *data;
        size_t         data_size;
        uint32_t       mode;
        uint32_t       uid;
        uint32_t       gid;
        uint32_t       mtime;
} cpio_newc_entry_t;

/* Reader state for a newc archive held in memory. */
typedef struct {
        const uint8_t *data;
        size_t         size;
        size_t         offset;
        bool           finished;
} cpio_newc_reader_t;

/* Prepare a reader for a raw newc archive. */
void cpio_newc_reader_init(cpio_newc_reader_t *reader, const void *archive, size_t size);

/* Decode the next entry.  Returns EOK, CPIO_NEWC_END, or a negative errno. */
int cpio_newc_next(cpio_newc_reader_t *reader, cpio_newc_entry_t *entry);

#endif // INCLUDE_CPIO_H_
