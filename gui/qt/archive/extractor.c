#include "archive/extractor.h"

#ifdef LIB_ARCHIVE_SUPPORT
#include <archive.h>
#include <archive_entry.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#ifdef LIB_ARCHIVE_SUPPORT
/* Generous limits: the largest flash the core supports is 32 MiB (SIZE_FLASH_MAX). */
#define MAX_FILE_SIZE  (INT64_C(32) << 20)
#define MAX_TOTAL_SIZE (INT64_C(64) << 20)
#define MAX_FILE_COUNT 1024

/* Only top-level names reach this check; reject Windows path aliases too.
 * The last character check also covers "." and "..". */
static bool safe_name(const char *name) {
    const size_t length = strlen(name);
    return length && !strchr(name, ':') && name[length - 1] != '.' && name[length - 1] != ' ';
}

#endif

bool extractor(const char *filename, const char *tmppath,
               bool (*wanted)(const char *name), void (*extracted)(const char *path)) {
#ifndef LIB_ARCHIVE_SUPPORT
    (void)filename;
    (void)tmppath;
    (void)wanted;
    (void)extracted;
    return false;
#else
    struct archive *a = NULL;
    struct archive *ext = NULL;
    struct archive_entry *entry;
    char arr[4096];
    int64_t remaining = MAX_TOTAL_SIZE;
    int count = 0;
    int r;
    bool success = false;

    if (!filename || !tmppath || !*tmppath || !wanted || !extracted) {
        return false;
    }
    a = archive_read_new();
    if (!a) {
        goto cleanup;
    }

    archive_read_support_format_all(a);
    archive_read_support_filter_all(a);

    if (archive_read_open_filename(a, filename, 10240)) {
        goto cleanup;
    }

    ext = archive_write_disk_new();
    /* Break existing links instead of writing through them. */
    if (!ext || archive_write_disk_set_options(ext, ARCHIVE_EXTRACT_UNLINK |
            ARCHIVE_EXTRACT_SECURE_SYMLINKS | ARCHIVE_EXTRACT_SECURE_NODOTDOT) != ARCHIVE_OK) {
        goto cleanup;
    }

    for (;;) {
        const char *path;

        r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        /* In particular, ARCHIVE_RETRY means that a damaged entry was skipped. */
        if (r != ARCHIVE_OK && r != ARCHIVE_WARN)
            goto cleanup;
        path = archive_entry_pathname(entry);
        /* Ignore folders and their contents, including Finder's __MACOSX/ metadata.
         * Missing names can't be represented in the current locale. */
        if (!path || strpbrk(path, "/\\") || !wanted(path)) {
            continue;
        }
        /* Warnings, e.g. about inconsistent sizes, only matter for wanted files. */
        if (r != ARCHIVE_OK) {
            goto cleanup;
        }
        /* A narrow getter can fail conversion while the wide target remains. */
        if (archive_entry_hardlink(entry) || archive_entry_hardlink_w(entry) ||
            archive_entry_symlink(entry) || archive_entry_symlink_w(entry)) {
            goto cleanup;
        }
        if (archive_entry_filetype(entry) == AE_IFREG) {
            const int64_t size = archive_entry_size(entry);
            if (!safe_name(path)) {
                goto cleanup;
            }
            /* The disk writer bounds output to the declared size and warns on excess. */
            if (!archive_entry_size_is_set(entry) || size < 0 ||
                size > MAX_FILE_SIZE || size > remaining || ++count > MAX_FILE_COUNT) {
                goto cleanup;
            }
            /* extract2 skips empty files' data; still validate their payload. */
            if (!size) {
                char byte;
                if (archive_read_data(a, &byte, 1) != 0) {
                    goto cleanup;
                }
            }
            r = snprintf(arr, sizeof arr, "%s/%s", tmppath, path);
            if (r < 0 || (size_t)r >= sizeof arr) {
                goto cleanup;
            }
            archive_entry_set_pathname(entry, arr);
            archive_entry_set_perm(entry, 0600);

            if (archive_read_extract2(a, entry, ext) != ARCHIVE_OK) {
                goto cleanup;
            }
            remaining -= size;
            extracted(arr);
        }
    }
    success = true;

cleanup:
    if (ext) {
        if (archive_write_close(ext) != ARCHIVE_OK) {
            success = false;
        }
        archive_write_free(ext);
    }
    if (a) {
        archive_read_free(a);
    }
    return success;
#endif
}
