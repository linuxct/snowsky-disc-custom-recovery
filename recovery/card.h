/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef DISC_CARD_H
#define DISC_CARD_H
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "session.h"

/* Resolve one component at a time: O_NOFOLLOW on the final file alone is
 * insufficient. The DISC kernel predates openat2(RESOLVE_BENEATH). */
static inline int card_folder(const char *path, size_t length) {
    int flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
    int fd = open(CARD, flags);
    if (fd < 0) return -1;
    struct stat root, st;
    if (fstat(fd, &root)) goto fail;
    while (length) {
        const char *slash = memchr(path, '/', length);
        size_t n = slash ? (size_t)(slash - path) : length;
        if (!n || n > NAME_MAX || (slash && n + 1 == length)) goto fail;
        char part[NAME_MAX + 1];
        memcpy(part, path, n);
        part[n] = 0;
        if (!strcmp(part, ".") || !strcmp(part, "..")) goto fail;
        int next = openat(fd, part, flags);
        if (next < 0) goto fail;
        close(fd);
        fd = next;
        if (fstat(fd, &st) || st.st_dev != root.st_dev) goto fail;
        if (!slash) break;
        path = slash + 1;
        length -= n + 1;
    }
    return fd;
fail:
    close(fd);
    return -1;
}

static inline int digest_name(const char *name) {
    return strspn(name, "0123456789abcdefABCDEF") == 64 && strrchr(name, '.') == name + 64;
}

/* Existing MainOS snapshots use <sha256>.squashfs. Do not mix them with
 * loose install images. Extensions are a filter, not evidence of the OS. */
static inline int candidate(const char *name, int restore) {
    const char *ext = strrchr(name, '.');
    if (!ext || ext == name) return 0;
    if (restore && !strcasecmp(ext, ".mtd")) return 1;
    return !strcasecmp(ext, ".squashfs") && digest_name(name) == restore;
}

/* The picker reads only the needed filesystem metadata. At approval and
 * apply, read that metadata through the pinned per-block hashes instead. */
const char *inspect_main(int fd, uint64_t size, const struct image *pinned, int restore);
const char *inspect_recovery(const struct image *img);
#endif
