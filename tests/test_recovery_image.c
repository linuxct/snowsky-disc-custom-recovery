/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Real packaged files, simulated MTD interfaces, mounts and boot probe. */
#define _GNU_SOURCE
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/major.h>
#include <linux/magic.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sendfile.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "snapshot.h"

#define B BLOCK_SIZE_BYTES
enum { RAW = 100000, VIEW, OTA, BLOCKS = 200 };
static enum fault {
    OK, CORRECTED, NAME, RAW_NODE, SIZE, PAGE, ERASE_SIZE, NO_DIRECT, VIEW_NODE, ROOT,
    WRITABLE, NO_MAP, ALL_BAD, CHANGED_MAP, NO_STATS, RAW_ECC, VIEW_ECC, RAW_SHORT,
    VIEW_SHORT, WRONG_ORDER, TAIL_MISMATCH, OUTPUT_FULL,
    NO_MARKER, PENDING, NO_MAIN, UNKNOWN_NAND, LOW_POWER, BAD_FLAG, BUSY, LATE_POWER, LATE_PENDING,
    ERASE_FAIL, BAD_BOOT_READ
} fault;
static int raw_open, view_open, ota_open, ram, restoring;
static int main_checked, power_checks, flag_written, erases, writes;
static unsigned char flag_page[2048];
static struct mtd_ecc_stats ecc;
static unsigned raw_reads, view_reads;
static unsigned char image[BLOCKS * B];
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
                               "mtd4: 01900000 00020000 \"rootfs2\"\n"
                               "mtd5: 00100000 00020000 \"ota\"\n";
    else if (!strcmp(path, "/sys/block/mtdblock_bbt_ro4/dev")) text = "240:4\n";
    else abort();
    return fmemopen((void *)text, strlen(text), "r");
}

static int test_open(const char *path, int flags) {
    assert(!(flags & (O_CREAT | O_TRUNC)) && (flags & O_NOFOLLOW) && (flags & O_CLOEXEC));
    if (!strcmp(path, "/dev/mtd5")) {
        assert(restoring && main_checked && !ota_open && (flags & O_ACCMODE) == O_RDWR);
        return ota_open = OTA;
    }
    if (!strcmp(path, "/dev/mtd4")) {
        assert(!raw_open && (flags & O_ACCMODE) == (restoring ? O_RDWR : O_RDONLY));
        if (restoring) assert(view_open);
        return raw_open = RAW;
    }
    assert(!strcmp(path, "/dev/mtdblock_bbt_ro4") && (flags & O_DIRECT) && !view_open);
    assert((flags & O_ACCMODE) == O_RDONLY && ((flags & O_EXCL) != 0) == restoring);
    if (restoring) assert(!ota_open && flag_written && !memcmp(flag_page, "ota:kernel ", 11));
    if (fault == BUSY) { errno = EBUSY; return -1; }
    if (fault == NO_DIRECT) { errno = EINVAL; return -1; }
    return view_open = VIEW;
}

static int test_close(int fd) {
    if (fd == RAW && raw_open) raw_open = 0;
    else if (fd == VIEW && view_open) view_open = 0;
    else if (fd == OTA && ota_open) ota_open = 0;
    else abort();
    return 0;
}

static int test_fstat(int fd, struct stat *st) {
    if ((fd == RAW && raw_open) || (fd == OTA && ota_open)) {
        st->st_mode = S_IFCHR;
        st->st_rdev = makedev(MTD_CHAR_MAJOR, fd == OTA ? 10 : fault == RAW_NODE ? 4 : 8);
    } else {
        assert(fd == VIEW && view_open);
        st->st_mode = S_IFBLK;
        st->st_rdev = makedev(240, fault == VIEW_NODE ? 2 : 4);
    }
    return 0;
}

static int test_stat(const char *path, struct stat *st) {
    assert(!strcmp(path, "/"));
    st->st_dev = ram ? makedev(0, 21) : makedev(240, fault == ROOT || fault == VIEW_NODE ? 2 : 4);
    return 0;
}

static int test_lstat(const char *path, struct stat *st) {
    assert(!strcmp(path, "/.sdcr-ram") && ram);
    if (fault == NO_MARKER) return -1;
    *st = (struct stat){.st_mode = S_IFDIR | 0700, .st_dev = makedev(0, 21)};
    return 0;
}

static int test_statfs(const char *path, struct statfs *fs) {
    assert(!strcmp(path, "/"));
    fs->f_type = ram ? TMPFS_MAGIC : SQUASHFS_MAGIC;
    return 0;
}

static int test_statvfs(const char *path, struct statvfs *fs) {
    assert(!strcmp(path, "/"));
    fs->f_flag = fault == WRITABLE ? 0 : ST_RDONLY;
    return 0;
}

static int test_ioctl(int fd, unsigned long op, void *arg) {
    if (fd == VIEW) {
        assert(restoring && view_open && op == BLKFLSBUF);
        return 0;
    }
    assert((fd == RAW && raw_open) || (fd == OTA && ota_open));
    switch (op) {
    case MEMGETINFO:
        *(struct mtd_info_user *)arg = (struct mtd_info_user){
            .type = MTD_NANDFLASH, .flags = MTD_WRITEABLE,
            .size = fd == OTA ? 1024 * 1024 : fault == SIZE ? B : BLOCKS * B,
            .erasesize = fault == ERASE_SIZE ? B / 2 : B, .writesize = fault == PAGE ? 4096 : 2048};
        return 0;
    case ECCGETSTATS:
        if (fault == NO_STATS && raw_reads) return -1;
        *(struct mtd_ecc_stats *)arg = ecc;
        return 0;
    case MEMGETBADBLOCK: {
        loff_t pos = *(loff_t *)arg;
        if (fd == OTA) { assert(!pos); return 0; }
        assert(pos >= 0 && pos < BLOCKS * B && !(pos % B));
        if (fault == NO_MAP) return -1;
        return fault == ALL_BAD || pos == 0 || pos == 2 * B ||
               (fault == CHANGED_MAP && raw_reads && pos == (BLOCKS - 1) * B);
    }
    case MEMERASE: {
        struct erase_info_user *e = arg;
        assert(restoring && e->length == B && !(e->start % B) && power_checks);
        if (fd == OTA) {
            assert(!e->start && !erases && main_checked);
            memset(flag_page, 0xff, sizeof flag_page);
        } else {
            assert(view_open && recovery_incomplete() && power_checks == 2 && flag_written);
            assert(e->start && e->start != 2 * B && e->start < BLOCKS * B);
            ++erases;
            if (fault == ERASE_FAIL) return -1;
            memset(image + (e->start == B ? 0 : e->start - 2 * B), 0xff, B);
        }
        return 0;
    }
    default: abort();
    }
}

static ssize_t test_pread(int fd, void *buf, size_t len, off_t pos) {
    if (fd == OTA) {
        assert(ota_open && !pos && len == sizeof flag_page);
        memcpy(buf, flag_page, len);
        if (fault == BAD_FLAG && flag_written) ((unsigned char *)buf)[0] ^= 1;
        return len;
    }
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
        assert(fd == RAW && raw_open && i && i != 2 && i < BLOCKS);
        i = i == 1 ? 0 : i - 2;
        ++raw_reads;
        if (i == 1 && fault == RAW_SHORT) return len - 1;
        if (i == 1 && fault == RAW_ECC) ++ecc.failed;
        if (fault == CORRECTED) ++ecc.corrected;
    }
    assert(i < (restoring ? BLOCKS - 2 : 3));
    memcpy(buf, image + i * B, len);
    if (fd == VIEW && fault == BAD_BOOT_READ && writes && !i) ((unsigned char *)buf)[0] ^= 1;
    if (fd == VIEW && i == 2 && fault == TAIL_MISMATCH) ((unsigned char *)buf)[B - 1] ^= 1;
    return len;
}

static ssize_t test_pwrite(int fd, const void *buf, size_t len, off_t pos) {
    assert(restoring);
    if (fd == OTA) {
        assert(ota_open && !pos && len == sizeof flag_page && !memcmp(buf, "ota:kernel ", 11));
        memcpy(flag_page, buf, len);
        ++flag_written;
    } else {
        assert(fd == RAW && raw_open && len == B && !(pos % B) && erases == writes + 1);
        assert(pos >= B && pos != 2 * B && pos < BLOCKS * B);
        memcpy(image + (pos == B ? 0 : pos - 2 * B), buf, len);
        ++writes;
    }
    return len;
}

const char *image_nand_check(int recovery_slot) {
    assert(recovery_slot);
    return fault == UNKNOWN_NAND ? "Unexpected NAND" : NULL;
}

enum install_state install_state(void) {
    return fault == PENDING || (fault == LATE_PENDING && flag_written) ? RUNNING : NO_REQUEST;
}

const char *check_power(void) {
    ++power_checks;
    return fault == LOW_POWER || (fault == LATE_POWER && flag_written) ? "No power" : NULL;
}

static const char *test_main_boot(void) {
    assert(restoring && !ota_open && !view_open && !raw_open);
    if (fault == NO_MAIN) return "Cannot boot MainOS";
    main_checked = 1;
    return NULL;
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
#define lstat test_lstat
#define statfs(path, fs) test_statfs(path, fs)
#define statvfs(path, fs) test_statvfs(path, fs)
#define ioctl test_ioctl
#define pread test_pread
#define write forbidden_write
#define pwrite test_pwrite
#define image_check_written_main test_main_boot
#include "../recovery/recovery_image.c"
#undef fopen
#undef open
#undef close
#undef fstat
#undef stat
#undef lstat
#undef statfs
#undef image_check_written_main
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

static void restore(const struct image *img, enum fault which, int success, int unsafe) {
    fault = which;
    restoring = 1;
    main_checked = power_checks = flag_written = erases = writes = 0;
    memcpy(flag_page, "ota:kernel2", 11);
    const char *err = recovery_restore(img);
    assert(!ota_open && !view_open && !raw_open && recovery_incomplete() == unsafe);
    assert((err == NULL) == success);
    if (success) {
        assert(main_checked && !memcmp(flag_page, "ota:kernel ", 11));
        assert(erases == writes);
        for (unsigned i = 0; i * B < img->size; ++i) {
            assert(!image_read_block(img, i, readback));
            assert(!memcmp(readback, image + i * B, B));
        }
    } else if (which != ERASE_FAIL && which != BAD_BOOT_READ) {
        assert(!erases && !writes);
        if (which == UNKNOWN_NAND) assert(!flag_written);
    }
    restoring = 0;
}

static void test_restore(void) {
    struct image img;
    assert(!image_open(&img, ".build/recovery/sample.squashfs", RECOV_MAX));
    assert(recovery_check(&img));
    restore(&img, OK, 0, 0);
    assert(!main_checked);
    close(img.fd);
    assert(!image_open(&img, ".build/recovery/sample-recovery.squashfs", RECOV_MAX));
    assert(recovery_check(&img)); /* A hook alone is not SDCR. */
    close(img.fd);
    assert(!image_open(&img, "recovery/recovery-rootfs.squashfs", RECOV_MAX));
    assert(!recovery_check(&img));
    img.file_size += B;
    assert(recovery_check(&img));
    img.file_size -= B;
    img.blocks[0][0] ^= 1;
    restore(&img, OK, 0, 0);
    assert(!main_checked);
    img.blocks[0][0] ^= 1;
    ram = 0;
    restore(&img, OK, 0, 0); /* Running directly on NAND. */
    assert(!main_checked);
    ram = 1;
    for (enum fault f = NO_MARKER; f <= LATE_PENDING; ++f) restore(&img, f, 0, 0);
    restore(&img, NAME, 0, 0);
    restore(&img, VIEW_NODE, 0, 0);
    restore(&img, ERASE_FAIL, 0, 1);
    restore(&img, LOW_POWER, 0, 1); /* Aborting a retry cannot re-enable Recovery. */
    restore(&img, BAD_BOOT_READ, 0, 1);
    assert(writes);
    restore(&img, OK, 1, 0);
    assert(!writes); /* A complete independent verification clears the failure. */
    close(img.fd);

    assert(!image_open(&img, ".build/stock-recovery.squashfs", RECOV_MAX));
    assert(!recovery_check(&img));
    img.sha[0] ^= 1;
    assert(recovery_check(&img)); /* Stock has no SDCR boot files. */
    char path[] = ".build/recovery/padded.XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0 && sendfile(fd, img.fd, NULL, img.size) == (ssize_t)img.size);
    assert(!ftruncate(fd, BLOCKS * B) && !close(fd));
    close(img.fd);
    assert(!image_open_backup(&img, path, RECOVERY_STOCK_BYTES));
    assert(!unlink(path) && img.file_size > img.size);
    restore(&img, OK, 1, 0);
    assert(writes && writes <= (int)((img.size + B - 1) / B));
    close(img.fd);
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
    ram = 1;
    run(OK, B, B);
    run(NO_MARKER, B, 0);
    test_restore();
    puts("Recovery backup and guarded self-restore checks passed");
    return 0;
}
