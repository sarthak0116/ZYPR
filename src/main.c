/*
 * main.c - the zypr command-line tool.
 *
 *     zypr archive.zip           extract into the current directory
 *     zypr -o DIR archive.zip    extract into DIR
 *     zypr -l archive.zip        list the contents
 */

#include "zip.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void print_usage(FILE *to)
{
    fprintf(to,
            "usage: zypr [-l] [-o DIR] archive.zip\n"
            "  -l      list the contents, do not extract\n"
            "  -o DIR  extract into DIR (default: current directory)\n");
}

static const char *method_name(uint16_t method)
{
    switch (method) {
    case ZIP_METHOD_STORED:  return "Stored";
    case ZIP_METHOD_DEFLATE: return "Deflate";
    default:                 return "Other";
    }
}

/* ------------------------------------------------------------------------ */
/* Listing                                                                   */
/* ------------------------------------------------------------------------ */

static int list_archive(const ZipArchive *zip)
{
    printf("    Length  Method     Compressed  Name\n");
    printf("----------  -------  ------------  ----\n");

    unsigned long long total = 0;
    size_t offset = zip->central_dir_offset;
    for (size_t i = 0; i < zip->entry_count; i++) {
        ZipEntry entry;
        const char *err = zip_read_entry(zip, &offset, &entry);
        if (err) {
            fprintf(stderr, "zypr: %s\n", err);
            return 1;
        }
        printf("%10lu  %-7s  %12lu  %s\n",
               (unsigned long)entry.uncompressed_size, method_name(entry.method),
               (unsigned long)entry.compressed_size, entry.name);
        total += entry.uncompressed_size;
    }

    printf("----------                         ----\n");
    printf("%10llu                         %lu entries\n",
           total, (unsigned long)zip->entry_count);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Extracting                                                                */
/* ------------------------------------------------------------------------ */

/*
 * A malicious archive can hold names like "../../.bashrc" or "/etc/hosts"
 * to write outside the output directory ("zip slip"). Refuse absolute
 * paths and any ".." part.
 */
static int is_safe_name(const char *name)
{
    if (name[0] == '\0' || name[0] == '/')
        return 0;

    const char *part = name;
    while (*part) {
        size_t len = strcspn(part, "/");
        if (len == 2 && part[0] == '.' && part[1] == '.')
            return 0;
        part += len;
        if (*part == '/')
            part++;
    }
    return 1;
}

/* Create a directory and all its parents, like `mkdir -p`. */
static int make_dirs(char *path)
{
    for (char *p = path + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';  /* cut the path here for a moment */
        int failed = mkdir(path, 0755) != 0 && errno != EEXIST;
        *p = '/';
        if (failed)
            return -1;
    }
    if (mkdir(path, 0755) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

static int write_file(const char *path, const uint8_t *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    size_t written = fwrite(data, 1, size, f);
    int close_failed = fclose(f) != 0;
    return (written == size && !close_failed) ? 0 : -1;
}

static int extract_entry(const ZipArchive *zip, const ZipEntry *entry, const char *out_dir)
{
    /* macOS adds these for file metadata; they are not real files. */
    if (strncmp(entry->name, "__MACOSX/", 9) == 0)
        return 0;

    if (!is_safe_name(entry->name)) {
        fprintf(stderr, "zypr: %s: unsafe path, skipped\n", entry->name);
        return -1;
    }

    char path[4096];
    int path_len = snprintf(path, sizeof path, "%s/%s", out_dir, entry->name);
    if (path_len < 0 || path_len >= (int)sizeof path) {
        fprintf(stderr, "zypr: %s: path is too long\n", entry->name);
        return -1;
    }

    /* Names that end in '/' are directories. */
    if (path[path_len - 1] == '/') {
        printf("   creating: %s\n", entry->name);
        if (make_dirs(path) != 0) {
            perror(path);
            return -1;
        }
        return 0;
    }

    uint8_t *data;
    const char *err = zip_read_data(zip, entry, &data);
    if (err) {
        fprintf(stderr, "zypr: %s: %s\n", entry->name, err);
        return -1;
    }

    /* Zips do not always list a file's folders before the file itself,
       so create its parent folders now. */
    char *last_slash = strrchr(path, '/');
    *last_slash = '\0';
    int dirs_ok = make_dirs(path) == 0;
    *last_slash = '/';

    printf("%s: %s\n",
           entry->method == ZIP_METHOD_DEFLATE ? "  inflating" : " extracting",
           entry->name);
    int ok = dirs_ok && write_file(path, data, entry->uncompressed_size) == 0;
    free(data);
    if (!ok) {
        perror(path);
        return -1;
    }
    return 0;
}

/* Extract every entry. Keep going after a bad entry, but report failure. */
static int extract_archive(const ZipArchive *zip, const char *out_dir)
{
    int status = 0;
    size_t offset = zip->central_dir_offset;
    for (size_t i = 0; i < zip->entry_count; i++) {
        ZipEntry entry;
        const char *err = zip_read_entry(zip, &offset, &entry);
        if (err) {
            fprintf(stderr, "zypr: %s\n", err);
            return 1;
        }
        if (extract_entry(zip, &entry, out_dir) != 0)
            status = 1;
    }
    return status;
}

/* ------------------------------------------------------------------------ */
/* main                                                                      */
/* ------------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    int list_only = 0;
    const char *out_dir = ".";
    const char *archive_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "-l") == 0) {
            list_only = 1;
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (argv[i][0] != '-' && archive_path == NULL) {
            archive_path = argv[i];
        } else {
            print_usage(stderr);
            return 2;
        }
    }
    if (archive_path == NULL) {
        print_usage(stderr);
        return 2;
    }

    ZipArchive zip;
    const char *err = zip_open(&zip, archive_path);
    if (err) {
        fprintf(stderr, "zypr: %s: %s\n", archive_path, err);
        return 1;
    }

    int status = list_only ? list_archive(&zip) : extract_archive(&zip, out_dir);
    zip_close(&zip);
    return status;
}
