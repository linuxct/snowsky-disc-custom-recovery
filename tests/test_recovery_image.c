/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Simulate both NAND interfaces in memory. No host paths or devices. */
#define _GNU_SOURCE
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "snapshot.h"

#define B BLOCK_SIZE_BYTES
enum { RAW = 100000, VIEW, BLOCKS = 200 };
static enum fault {
    OK, CORRECTED, NAME, RAW_NODE, SIZE, PAGE, ERASE_SIZE, NO_DIRECT, VIEW_NODE, ROOT,
    WRITABLE, NO_MAP, ALL_BAD, CHANGED_MAP, NO_STATS, RAW_ECC, VIEW_ECC, RAW_SHORT,
    VIEW_SHORT, WRONG_ORDER, TAIL_MISMATCH, OUTPUT_FULL
} fault;
static int raw_open, view_open;
static struct mtd_ecc_stats ecc;
static unsigned raw_reads, view_reads;
static unsigned char image[3 * B];
static const char full[] = "No space on SD";
struct snapshot { size_t bytes; };

const char *snapshot_append(struct snapshot *out, const void *buf, size_t size) {
    if (fault == OUTPUT_FULL && out->bytes) return full;
    assert(size && size <= sizeof image - out->bytes);
    assert(!memcmp(buf, image + out->bytes, size));
    out->bytes += size;
    return NULL;
}

static FILE *test_fopen(const char *path, const char *mode) {
    assert(mode[0] == 'r');
    const char *text;
    if (!strcmp(path, "/proc/mtd"))
        text = fault == NAME ? "mtd4: 01900000 00020000 \"rootfs\"\n" :
                               "mtd4: 01900000 00020000 \"rootfs2\"\n";
    else if (!strcmp(path, "/sys/block/mtdblock_bbt_ro4/dev")) text = "240:4\n";
    else abort();
    return fmemopen((void *)text, strlen(text), "r");
}

static int test_open(const char *path, int flags) {
    assert((flags & O_ACCMODE) == O_RDONLY && !(flags & (O_EXCL | O_CREAT | O_TRUNC)));
    assert((flags & O_NOFOLLOW) && (flags & O_CLOEXEC));
    if (!strcmp(path, "/dev/mtd4")) {
        assert(!raw_open);
        return raw_open = RAW;
    }
    assert(!strcmp(path, "/dev/mtdblock_bbt_ro4") && (flags & O_DIRECT) && !view_open);
    if (fault == NO_DIRECT) { errno = EINVAL; return -1; }
    return view_open = VIEW;
}

static int test_close(int fd) {
    if (fd == RAW && raw_open) raw_open = 0;
    else if (fd == VIEW && view_open) view_open = 0;
    else abort();
    return 0;
}

static int test_fstat(int fd, struct stat *st) {
    if (fd == RAW && raw_open) {
        st->st_mode = S_IFCHR;
        st->st_rdev = makedev(MTD_CHAR_MAJOR, fault == RAW_NODE ? 4 : 8);
    } else {
        assert(fd == VIEW && view_open);
        st->st_mode = S_IFBLK;
        st->st_rdev = makedev(240, fault == VIEW_NODE ? 2 : 4);
    }
    return 0;
}

static int test_stat(const char *path, struct stat *st) {
    assert(!strcmp(path, "/"));
    st->st_dev = makedev(240, fault == ROOT || fault == VIEW_NODE ? 2 : 4);
    return 0;
}

static int test_statvfs(const char *path, struct statvfs *fs) {
    assert(!strcmp(path, "/"));
    fs->f_flag = fault == WRITABLE ? 0 : ST_RDONLY;
    return 0;
}

static int test_ioctl(int fd, unsigned long op, void *arg) {
    assert(fd == RAW && raw_open);
    switch (op) {
    case MEMGETINFO:
        *(struct mtd_info_user *)arg = (struct mtd_info_user){
            .type = MTD_NANDFLASH, .flags = MTD_WRITEABLE, .size = fault == SIZE ? B : BLOCKS * B,
            .erasesize = fault == ERASE_SIZE ? B / 2 : B, .writesize = fault == PAGE ? 4096 : 2048};
        return 0;
    case ECCGETSTATS:
        if (fault == NO_STATS && raw_reads) return -1;
        *(struct mtd_ecc_stats *)arg = ecc;
        return 0;
    case MEMGETBADBLOCK: {
        loff_t pos = *(loff_t *)arg;
        assert(pos >= 0 && pos < BLOCKS * B && !(pos % B));
        if (fault == NO_MAP) return -1;
        return fault == ALL_BAD || pos == 0 || pos == 2 * B ||
               (fault == CHANGED_MAP && raw_reads && pos == (BLOCKS - 1) * B);
    }
    default: abort(); /* Includes flush, erase and program operations. */
    }
}

static ssize_t test_pread(int fd, void *buf, size_t len, off_t pos) {
    assert(len == B && pos >= 0 && !(pos % B));
    unsigned i = pos / B;
    if (fd == VIEW) {
        assert(view_open && !((uintptr_t)buf % 4096));
        ++view_reads;
        if (i == 1 && fault == VIEW_SHORT) return 0;
        if (i == 1 && fault == VIEW_ECC) ++ecc.failed;
        if (i == 1 && fault == WRONG_ORDER) ++i;
    } else {
        /* Physical blocks 0 and 2 are bad. The kernel view has no holes. */
        assert(fd == RAW && raw_open && (i == 1 || i == 3 || i == 4));
        i = i == 1 ? 0 : i - 2;
        ++raw_reads;
        if (i == 1 && fault == RAW_SHORT) return len - 1;
        if (i == 1 && fault == RAW_ECC) ++ecc.failed;
        if (fault == CORRECTED) ++ecc.corrected;
    }
    assert(i < 3);
    memcpy(buf, image + i * B, len);
    if (fd == VIEW && i == 2 && fault == TAIL_MISMATCH) ((unsigned char *)buf)[B - 1] ^= 1;
    return len;
}

static ssize_t forbidden_write(int fd, ...) {
    (void)fd;
    abort();
}

#define fopen test_fopen
#define open test_open
#define close test_close
#define fstat test_fstat
#define stat(path, st) test_stat(path, st)
#define statvfs(path, fs) test_statvfs(path, fs)
#define ioctl test_ioctl
#define pread test_pread
#define write forbidden_write
#define pwrite forbidden_write
#include "../recovery/recovery_image.c"
#undef fopen
#undef open
#undef close
#undef fstat
#undef stat
#undef statvfs
#undef ioctl
#undef pread
#undef write
#undef pwrite

static void run(enum fault which, uint64_t used, size_t expected) {
    fault = which;
    ecc = (struct mtd_ecc_stats){.failed = 7, .corrected = 50}; /* Only deltas count. */
    raw_reads = view_reads = 0;
    used = htole64(used);
    memcpy(image + 40, &used, sizeof used);
    struct snapshot out = {0};
    const char *err = read_recovery(&out);
    assert(!raw_open && !view_open);
    if (expected) {
        assert(!err && out.bytes == expected);
        assert(raw_reads == (expected + B - 1) / B && view_reads == raw_reads);
    } else {
        assert(err);
        if (which == OK) assert(!out.bytes);
        if (which == OUTPUT_FULL) assert(err == full && out.bytes == B && view_reads == 2);
    }
}

int main(void) {
    memcpy(image, "hsqs", 4);
    image[14] = 2;  /* 128 KiB */
    image[20] = 3;  /* LZO */
    image[22] = 17;
    image[28] = 4;
    memset(image + B, 0x55, B);
    memset(image + 2 * B, 0xaa, 17);
    memset(image + 2 * B + 4096, 0xff, B - 4096);
    run(OK, 4095, 4096);
    run(OK, 4096, 4096);
    run(OK, B, B);
    run(OK, 2 * B + 17, 2 * B + 4096);
    run(CORRECTED, 2 * B + 17, 2 * B + 4096);
    run(OK, 95, 0);
    run(OK, (BLOCKS - 2) * B + 1, 0); /* Fits partition, not good capacity. */
    run(OK, (1ULL << 32) + 4096, 0);
    image[20] = 1;
    run(OK, B, 0);
    image[20] = 3;
    for (enum fault f = NAME; f <= OUTPUT_FULL; ++f) run(f, 2 * B + 17, 0);
    puts("Read-only Recovery image checks passed");
    return 0;
}
