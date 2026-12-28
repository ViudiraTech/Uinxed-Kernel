/*
 *
 *      cpio.c
 *      newc CPIO archive parser
 *
 *      2025/11/2 By MicroFish
 *      Copyright (C) 2020 ViudiraTech, based on the Apache 2.0 license.
 *
 */

#include <libs/std/errno.h>
#include <libs/std/string.h>
#include <libs/util/cpio.h>

/* Parse a fixed-width hexadecimal field from a newc header. */
static bool cpio_newc_read_hex(const char *text, size_t count, uint32_t *result)
{
    uint32_t value = 0;

    if (!text || !result || count > 8) return false;
    for (size_t i = 0; i < count; i++) {
        unsigned digit;
        if (text[i] >= '0' && text[i] <= '9') {
            digit = (unsigned)(text[i] - '0');
        } else if (text[i] >= 'a' && text[i] <= 'f') {
            digit = (unsigned)(text[i] - 'a' + 10);
        } else if (text[i] >= 'A' && text[i] <= 'F') {
            digit = (unsigned)(text[i] - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4) | digit;
    }

    *result = value;
    return true;
}

/* Consume an entry field and advance the reader to the next 4-byte boundary. */
static bool cpio_newc_advance(cpio_newc_reader_t *reader, size_t amount)
{
    size_t next;

    if (reader->offset > reader->size || amount > reader->size - reader->offset) return false;
    next = reader->offset + amount;
    if (next > SIZE_MAX - 3) return false;
    next = (next + 3) & ~(size_t)3;
    if (next > reader->size) return false;
    reader->offset = next;

    return true;
}

/* Sum the data bytes for the newc CRC variant. */
static uint32_t cpio_newc_checksum(const uint8_t *data, size_t size)
{
    uint32_t checksum = 0;
    for (size_t i = 0; i < size; i++) checksum += data[i];
    return checksum;
}

/* Prepare a reader over a raw newc archive in memory. */
void cpio_newc_reader_init(cpio_newc_reader_t *reader, const void *archive, size_t size)
{
    if (!reader) return;
    reader->data     = archive;
    reader->size     = size;
    reader->offset   = 0;
    reader->finished = false;
}

/* Decode the next newc entry. */
int cpio_newc_next(cpio_newc_reader_t *reader, cpio_newc_entry_t *entry)
{
    cpio_newc_header_t header;
    uint32_t           namesize, filesize, mode, uid, gid, mtime, expected_checksum;
    bool               crc;

    if (!reader || !entry) return -EINVAL;
    if (!reader->data && reader->size) return -EINVAL;
    if (reader->finished) return CPIO_NEWC_END;
    if (reader->offset > reader->size || reader->size - reader->offset < sizeof(header)) return -EBADMSG;

    memcpy(&header, reader->data + reader->offset, sizeof(header));
    reader->offset += sizeof(header);

    crc = !memcmp(header.c_magic, CPIO_NEWC_CRC_MAGIC, 6);
    if (!crc && memcmp(header.c_magic, CPIO_NEWC_MAGIC, 6) != 0) return -EBADMSG;
    if (!cpio_newc_read_hex(header.c_namesize, 8, &namesize) || !cpio_newc_read_hex(header.c_filesize, 8, &filesize) || !cpio_newc_read_hex(header.c_mode, 8, &mode)
        || !cpio_newc_read_hex(header.c_uid, 8, &uid) || !cpio_newc_read_hex(header.c_gid, 8, &gid) || !cpio_newc_read_hex(header.c_mtime, 8, &mtime)
        || !cpio_newc_read_hex(header.c_check, 8, &expected_checksum)) {
        return -EBADMSG;
    }
    if (!namesize || namesize > CPIO_NAME_MAX || namesize > reader->size - reader->offset) return -EBADMSG;

    const char *name = (const char *)(reader->data + reader->offset);
    if (name[namesize - 1] != '\0' || memchr(name, '\0', namesize - 1)) return -EBADMSG;
    if (!cpio_newc_advance(reader, namesize)) return -EBADMSG;
    if (filesize > reader->size - reader->offset) return -EBADMSG;

    const uint8_t *data = reader->data + reader->offset;
    if (crc && cpio_newc_checksum(data, filesize) != expected_checksum) return -EBADMSG;
    if (!cpio_newc_advance(reader, filesize)) return -EBADMSG;

    if (!strcmp(name, "TRAILER!!!")) {
        reader->finished = true;
        return CPIO_NEWC_END;
    }

    entry->name        = name;
    entry->name_length = namesize - 1;
    entry->data        = data;
    entry->data_size   = filesize;
    entry->mode        = mode;
    entry->uid         = uid;
    entry->gid         = gid;
    entry->mtime       = mtime;
    return EOK;
}
