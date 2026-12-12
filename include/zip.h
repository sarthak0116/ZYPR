/*
 * zip.h - reading ZIP archives (format: PKWARE APPNOTE.TXT).
 *
 * A ZIP file is laid out like this:
 *
 *     [local header 1][data 1][local header 2][data 2] ...
 *     [central directory: one record per entry]
 *     [end of central directory record (EOCD)]
 *
 * We find the EOCD at the end of the file. It says where the central
 * directory is. Each central directory record describes one entry and says
 * where that entry's local header, and so its data, is.
 */
#ifndef ZIP_H
#define ZIP_H

#include <stddef.h>
#include <stdint.h>

#define ZIP_METHOD_STORED   0
#define ZIP_METHOD_DEFLATE  8
#define ZIP_MAX_NAME        1024

/* An archive, read fully into memory. */
typedef struct {
    uint8_t *data;
    size_t   size;
    size_t   entry_count;         /* from the EOCD */
    size_t   central_dir_offset;  /* from the EOCD */
} ZipArchive;

/* What the central directory says about one entry. */
typedef struct {
    char     name[ZIP_MAX_NAME + 1];
    uint16_t flags;
    uint16_t method;
    uint32_t crc32;
    uint32_t compressed_size;
    uint32_t uncompressed_size;
    uint32_t local_header_offset;
} ZipEntry;

/*
 * All functions that can fail return NULL on success, or a short message
 * that says what went wrong.
 */

/* Read the file at path and find its EOCD. */
const char *zip_open(ZipArchive *zip, const char *path);

/* Free what zip_open allocated. */
void zip_close(ZipArchive *zip);

/*
 * Read the central directory record at *offset into entry, and move
 * *offset to the next record. Start with zip->central_dir_offset.
 */
const char *zip_read_entry(const ZipArchive *zip, size_t *offset, ZipEntry *entry);

/*
 * Decompress an entry and check its CRC-32. On success *data is a new
 * buffer of entry->uncompressed_size bytes, which the caller frees.
 */
const char *zip_read_data(const ZipArchive *zip, const ZipEntry *entry, uint8_t **data);

#endif
