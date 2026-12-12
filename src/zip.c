/*
 * zip.c - reading ZIP archives: find the EOCD, walk the central directory,
 * and get each entry's data out.
 */

#include "zip.h"
#include "inflate.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EOCD_SIGNATURE          0x06054b50  /* "PK\5\6" */
#define CENTRAL_DIR_SIGNATURE   0x02014b50  /* "PK\1\2" */
#define LOCAL_HEADER_SIGNATURE  0x04034b50  /* "PK\3\4" */

/* Sizes of the fixed part of each record, before its names and comments. */
#define EOCD_SIZE          22
#define CENTRAL_DIR_SIZE   46
#define LOCAL_HEADER_SIZE  30

#define MAX_COMMENT_LEN    0xFFFF

#define FLAG_ENCRYPTED     0x0001

/*
 * ZIP stores numbers little-endian. Reading them byte by byte works on
 * any CPU and never reads unaligned memory.
 */
static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t read_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* CRC-32 as ZIP uses it: polynomial 0xEDB88320, one bit at a time. */
static uint32_t compute_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320 : crc >> 1;
    }
    return ~crc;
}

/* Read a whole file into a new buffer. */
static const char *read_file(const char *path, uint8_t **data, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return strerror(errno);

    long len = -1;
    if (fseek(f, 0, SEEK_END) == 0)
        len = ftell(f);
    if (len < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return "cannot get file size";
    }

    uint8_t *buf = malloc((size_t)len + 1);  /* +1 so an empty file still gets a buffer */
    if (!buf) {
        fclose(f);
        return "out of memory";
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) {
        free(buf);
        return "read error";
    }

    *data = buf;
    *size = (size_t)len;
    return NULL;
}

/*
 * The EOCD is the last record in the file, but a comment of up to 65535
 * bytes may follow it. So search backwards from the end for its signature,
 * and accept a match only if its comment fits in the rest of the file.
 */
static const uint8_t *find_eocd(const uint8_t *data, size_t size)
{
    if (size < EOCD_SIZE)
        return NULL;

    size_t pos = size - EOCD_SIZE;
    size_t lowest = 0;
    if (pos > MAX_COMMENT_LEN)
        lowest = pos - MAX_COMMENT_LEN;

    for (;;) {
        const uint8_t *p = data + pos;
        if (read_u32(p) == EOCD_SIGNATURE &&
            pos + EOCD_SIZE + read_u16(p + 20) <= size)
            return p;
        if (pos == lowest)
            return NULL;
        pos--;
    }
}

const char *zip_open(ZipArchive *zip, const char *path)
{
    memset(zip, 0, sizeof *zip);
    const char *err = read_file(path, &zip->data, &zip->size);
    if (err)
        return err;

    const uint8_t *eocd = find_eocd(zip->data, zip->size);
    if (!eocd) {
        zip_close(zip);
        return "not a ZIP file (no end of central directory record)";
    }

    /* EOCD layout (offsets in bytes):
          4 number of this disk           12 central directory size
          6 disk with central directory   16 central directory offset
         10 total number of entries       20 comment length */
    uint16_t this_disk   = read_u16(eocd + 4);
    uint16_t cd_disk     = read_u16(eocd + 6);
    uint16_t entry_count = read_u16(eocd + 10);
    uint32_t cd_size     = read_u32(eocd + 12);
    uint32_t cd_offset   = read_u32(eocd + 16);

    /* ZIP64 archives put 0xFFFF / 0xFFFFFFFF here and the real values elsewhere. */
    if (entry_count == 0xFFFF || cd_size == 0xFFFFFFFF || cd_offset == 0xFFFFFFFF) {
        zip_close(zip);
        return "ZIP64 archives are not supported";
    }
    if (this_disk != 0 || cd_disk != 0) {
        zip_close(zip);
        return "split archives are not supported";
    }
    if ((size_t)cd_offset + cd_size > (size_t)(eocd - zip->data)) {
        zip_close(zip);
        return "central directory is out of bounds";
    }

    zip->entry_count = entry_count;
    zip->central_dir_offset = cd_offset;
    return NULL;
}

void zip_close(ZipArchive *zip)
{
    free(zip->data);
    zip->data = NULL;
    zip->size = 0;
}

const char *zip_read_entry(const ZipArchive *zip, size_t *offset, ZipEntry *entry)
{
    size_t pos = *offset;
    if (pos > zip->size || zip->size - pos < CENTRAL_DIR_SIZE)
        return "central directory is truncated";

    const uint8_t *p = zip->data + pos;
    if (read_u32(p) != CENTRAL_DIR_SIGNATURE)
        return "bad central directory record";

    /* Central directory record layout (offsets in bytes):
          8 flags            20 compressed size     30 extra field length
         10 method           24 uncompressed size   32 comment length
         16 CRC-32           28 name length         42 local header offset
         46 name, then extra field, then comment */
    size_t name_len    = read_u16(p + 28);
    size_t extra_len   = read_u16(p + 30);
    size_t comment_len = read_u16(p + 32);
    size_t record_len  = CENTRAL_DIR_SIZE + name_len + extra_len + comment_len;
    if (zip->size - pos < record_len)
        return "central directory is truncated";
    if (name_len > ZIP_MAX_NAME)
        return "file name is too long";

    entry->flags               = read_u16(p + 8);
    entry->method              = read_u16(p + 10);
    entry->crc32               = read_u32(p + 16);
    entry->compressed_size     = read_u32(p + 20);
    entry->uncompressed_size   = read_u32(p + 24);
    entry->local_header_offset = read_u32(p + 42);
    memcpy(entry->name, p + CENTRAL_DIR_SIZE, name_len);
    entry->name[name_len] = '\0';

    if (entry->compressed_size == 0xFFFFFFFF ||
        entry->uncompressed_size == 0xFFFFFFFF ||
        entry->local_header_offset == 0xFFFFFFFF)
        return "ZIP64 entries are not supported";

    *offset = pos + record_len;
    return NULL;
}

const char *zip_read_data(const ZipArchive *zip, const ZipEntry *entry, uint8_t **data)
{
    *data = NULL;
    if (entry->flags & FLAG_ENCRYPTED)
        return "encrypted entries are not supported";
    if (entry->method != ZIP_METHOD_STORED && entry->method != ZIP_METHOD_DEFLATE)
        return "unsupported compression method";

    /* The local header repeats the name and may have a different extra
       field, so read its lengths to find where the data starts. We take
       sizes and CRC from the central directory instead: when flag bit 3
       is set, the local header leaves them as zero. */
    size_t pos = entry->local_header_offset;
    if (pos > zip->size || zip->size - pos < LOCAL_HEADER_SIZE)
        return "local header is out of bounds";
    const uint8_t *p = zip->data + pos;
    if (read_u32(p) != LOCAL_HEADER_SIGNATURE)
        return "bad local header";

    /* Local header: name length at offset 26, extra field length at 28. */
    size_t start = pos + LOCAL_HEADER_SIZE + read_u16(p + 26) + read_u16(p + 28);
    if (start > zip->size || zip->size - start < entry->compressed_size)
        return "compressed data is truncated";
    const uint8_t *compressed = zip->data + start;

    size_t size = entry->uncompressed_size;
    uint8_t *out = malloc(size + 1);  /* +1 so an empty entry still gets a buffer */
    if (!out)
        return "out of memory";

    if (entry->method == ZIP_METHOD_STORED) {
        if (entry->compressed_size != size) {
            free(out);
            return "stored entry has different sizes";
        }
        memcpy(out, compressed, size);
    } else {
        size_t written;
        if (inflate(compressed, entry->compressed_size, out, size, &written) != 0 ||
            written != size) {
            free(out);
            return "corrupt compressed data";
        }
    }

    if (compute_crc32(out, size) != entry->crc32) {
        free(out);
        return "CRC-32 mismatch, data is corrupt";
    }

    *data = out;
    return NULL;
}
