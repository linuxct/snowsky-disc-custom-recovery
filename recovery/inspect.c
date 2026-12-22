/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* DISC Recovery has no loop driver. Read just the SquashFS 4 directory
 * metadata needed by the boot checks, never extract or run SD contents. */
#define _GNU_SOURCE
#include <stdlib.h>
#include "minilzo.h"
#include "card.h"

enum { META = 8192 };
struct reader {
    int fd;
    const struct image *pinned;
    unsigned block;
    unsigned char *cache;
    uint64_t end, inodes, dirs, pos;
    size_t index, length;
    unsigned char compressed[META], data[META];
};

static unsigned u16(const unsigned char *p) { return p[0] | p[1] << 8; }
static unsigned u32(const unsigned char *p) { return u16(p) | u16(p + 2) << 16; }
static uint64_t u64(const unsigned char *p) { return u32(p) | (uint64_t)u32(p + 4) << 32; }

static int read_bytes(struct reader *r, uint64_t pos, unsigned char *out, size_t n) {
    if (pos > r->end || n > r->end - pos) return -1;
    if (!r->pinned) return pread(r->fd, out, n, pos) == (ssize_t)n ? 0 : -1;
    while (n) {
        unsigned block = pos / BLOCK_SIZE_BYTES, start = pos % BLOCK_SIZE_BYTES;
        if (r->block != block) {
            if (image_read_block(r->pinned, block, r->cache)) return -1;
            r->block = block;
        }
        size_t take = BLOCK_SIZE_BYTES - start;
        if (take > n) take = n;
        memcpy(out, r->cache + start, take);
        out += take;
        pos += take;
        n -= take;
    }
    return 0;
}

static int load(struct reader *r, uint64_t pos, unsigned offset) {
    unsigned char header[2];
    if (read_bytes(r, pos, header, 2)) return -1;
    unsigned n = u16(header) & 0x7fff;
    int raw = u16(header) & 0x8000;
    if (!n || n > META || read_bytes(r, pos + 2, raw ? r->data : r->compressed, n)) return -1;
    lzo_uint length = META;
    if (raw) length = n;
    else if (lzo1x_decompress_safe(r->compressed, n, r->data, &length, NULL) != LZO_E_OK) return -1;
    if (offset >= length) return -1;
    r->pos = pos + 2 + n;
    r->length = length;
    r->index = offset;
    return 0;
}

static int take(struct reader *r, unsigned char *out, size_t n) {
    while (n) {
        if (r->index == r->length && load(r, r->pos, 0)) return -1;
        size_t part = r->length - r->index;
        if (part > n) part = n;
        memcpy(out, r->data + r->index, part);
        out += part;
        r->index += part;
        n -= part;
    }
    return 0;
}

/* A directory consists of groups of up to 256 names sharing an inode
 * block. Reject broken metadata rather than interpreting it as absence. */
static int lookup(struct reader *r, uint64_t dir, const char *name, uint64_t *child) {
    unsigned char b[256];
    if (load(r, r->inodes + (dir >> 16), dir & 65535) || take(r, b, 32)) return -1;
    unsigned start, offset, left;
    if (u16(b) == 1) {
        start = u32(b + 16);
        left = u16(b + 24);
        offset = u16(b + 26);
    } else if (u16(b) == 8) {
        if (take(r, b + 32, 8)) return -1;
        start = u32(b + 24);
        left = u32(b + 20);
        offset = u16(b + 34);
    } else return -1;
    if (left < 3 || left > 1024 * 1024) return -1;
    left -= 3; /* Synthetic . and .. entries. */
    if (left && load(r, r->dirs + start, offset)) return -1;
    size_t len = strlen(name);
    while (left) {
        if (left < 12 || take(r, b, 12) || u32(b) >= 256) return -1;
        left -= 12;
        unsigned count = u32(b) + 1, block = u32(b + 4);
        while (count--) {
            if (left < 8 || take(r, b, 8)) return -1;
            unsigned off = u16(b), type = u16(b + 4), n = u16(b + 6) + 1;
            if (!type || type > 7 || n > sizeof b || left < 8 + n || take(r, b, n)) return -1;
            left -= 8 + n;
            if (n == len && !memcmp(b, name, n)) {
                if (child) *child = ((uint64_t)block << 16) | off;
                return type;
            }
        }
    }
    return 0;
}

static int file(int type) { return type == 2 || type == 3; } /* File or BusyBox link. */

/* A directory entry alone can name an empty file, a non-executable or a
 * dangling link. Accept the stock BusyBox links, not arbitrary link paths. */
static int boot_file(struct reader *r, uint64_t dir, const char *name, unsigned mode,
                     const char *link) {
    uint64_t ref;
    int type = lookup(r, dir, name, &ref);
    if (!file(type)) return 0;
    uint64_t pos = r->inodes + (ref >> 16);
    unsigned char b[32];
    if (pos >= r->dirs || load(r, pos, ref & 65535) || take(r, b, 24)) return 0;
    unsigned inode = u16(b);
    if (type == 3) {
        size_t n = u32(b + 20);
        return (inode == 3 || inode == 10) && link && n == strlen(link) && n <= sizeof b &&
               !take(r, b, n) && !memcmp(b, link, n);
    }
    if (!(u16(b + 2) & mode) || take(r, b + 24, 8)) return 0;
    return (inode == 2 && u32(b + 28)) || (inode == 9 && u64(b + 24));
}

static const char *check_recovery_files(struct reader *r, uint64_t root) {
    uint64_t bin, sbin, etc, init, usr, tools;
    if (lookup(r, root, "bin", &bin) != 1 || lookup(r, root, "sbin", &sbin) != 1 ||
        lookup(r, root, "etc", &etc) != 1 || lookup(r, etc, "init.d", &init) != 1 ||
        lookup(r, root, "usr", &usr) != 1 || lookup(r, usr, "bin", &tools) != 1 ||
        !boot_file(r, root, "linuxrc", 0111, "bin/busybox") ||
        !boot_file(r, sbin, "init", 0111, "../bin/busybox") ||
        !boot_file(r, bin, "busybox", 0111, NULL) ||
        !boot_file(r, bin, "sh", 0111, "busybox") ||
        !boot_file(r, etc, "inittab", 0444, NULL) ||
        !boot_file(r, init, "rcS", 0111, NULL) ||
        !boot_file(r, init, "S98FIIO_recovery", 0111, NULL) ||
        !boot_file(r, etc, "fiio-recovery-stock", 0111, NULL) ||
        !boot_file(r, tools, "recovery", 0111, NULL) ||
        !boot_file(r, tools, "recovery-ui", 0111, NULL))
        return "Not an SDCR Recovery image";
    return NULL;
}

enum image_kind { MAIN_IMAGE, MAIN_BACKUP, SDCR_BACKUP };

static const char *check(struct reader *r, enum image_kind kind) {
    unsigned char sb[96];
    uint32_t span;
    if (read_bytes(r, 0, sb, sizeof sb)) return "Cannot read image header";
    const char *err = image_main_span(sb, r->end, &span);
    if (err) return err;
    if (kind == MAIN_BACKUP && span != r->end) return "Wrong OS backup size";
    if (kind == SDCR_BACKUP && ((u64(sb + 40) + 4095) & ~4095ULL) != r->end)
        return "Wrong Recovery backup size";
    r->end = u64(sb + 40);
    r->inodes = u64(sb + 64);
    r->dirs = u64(sb + 72);
    if (r->inodes < sizeof sb || r->dirs < r->inodes || r->dirs >= r->end) return "Invalid filesystem tables";
    uint64_t root = u64(sb + 32), etc, init, sbin;
    if (kind == SDCR_BACKUP) return check_recovery_files(r, root);
    if (lookup(r, root, "etc", &etc) != 1 || !file(lookup(r, etc, "inittab", NULL)) ||
        !file(lookup(r, root, "linuxrc", NULL)) || lookup(r, root, "sbin", &sbin) != 1 ||
        !file(lookup(r, sbin, "init", NULL))) return "Missing MainOS boot files";
    int scripts = lookup(r, etc, "init.d", &init);
    if (scripts < 0 || scripts > 1 || lookup(r, etc, "fiio-recovery-stock", NULL) != 0 ||
        (scripts && lookup(r, init, "S98FIIO_recovery", NULL) != 0)) return "Not a MainOS image";
    return NULL;
}

static const char *inspect(int fd, uint64_t size, const struct image *pinned, enum image_kind kind) {
    if (size > MAX_BLOCKS * BLOCK_SIZE_BYTES) return "Image too large";
    struct reader *r = malloc(sizeof *r + (pinned ? BLOCK_SIZE_BYTES : 0));
    if (!r) return "Out of memory";
    r->fd = fd;
    r->end = size;
    r->pinned = pinned;
    r->block = UINT_MAX;
    r->cache = (unsigned char *)(r + 1);
    const char *err = check(r, kind);
    free(r);
    return err;
}

const char *inspect_main(int fd, uint64_t size, const struct image *pinned, int restore) {
    return inspect(fd, size, pinned, restore ? MAIN_BACKUP : MAIN_IMAGE);
}

const char *inspect_recovery(const struct image *img) {
    return inspect(img->fd, img->size, img, SDCR_BACKUP);
}
