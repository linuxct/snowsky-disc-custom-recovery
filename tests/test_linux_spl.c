/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* No device access. Optional argument: original 2.73 boot_*.bin for the
 * complete install/restore and interrupted-write cases, never a flash node. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/major.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#define CARD "."
#include "actions.h"
#include "device.h"

#define RAW_FD 100000
#define GUARD "guard"
#define PROBE "<6>[    0.6] ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x92\n"
static const char *probe = PROBE;
static const char *strength = "7\n";
static char partitions[] =
    "dev:    size   erasesize  name\n"
    "mtd0: 00200000 00020000 \"uboot\"\n"
    "mtd1: 00800000 00020000 \"kernel\"\n"
    "mtd2: 08000000 00020000 \"rootfs\"\n"
    "mtd3: 00800000 00020000 \"kernel2\"\n"
    "mtd4: 01900000 00020000 \"rootfs2\"\n"
    "mtd5: 00100000 00020000 \"ota\"\n"
    "mtd6: 00100000 00020000 \"mac\"\n"
    "mtd7: 05300000 00020000 \"userdata\"\n";
static unsigned char chip[2 << 20], original[sizeof chip];
static enum install_state request;
static enum fault {
    NONE, MOVED, WRONG_NODE, WRONG_PAGE, BAD_MAP, MARKER, SHORT_READ, CORRECTED, FAILED,
    SYNC, LOW_POWER, PENDING, SOURCE_CHANGED, ERASE, SHORT_PROGRAM, OUTSIDE,
    CORRUPT_TABLE, LATE_BAD, VERIFY_ECC
} fault;
static unsigned erases, programs, reads, power_checks, state_checks;

static int test_log(int action, char *out, int size) {
    if (!probe) { errno = EPERM; return -1; }
    assert(action == 3 && strlen(probe) < (size_t)size);
    strcpy(out, probe);
    if (out[0] == '!') out[0] = 0;
    return (int)strlen(probe);
}

static FILE *test_fopen(const char *path, const char *mode) {
    assert(mode[0] == 'r');
    if (!strcmp(path, "/proc/mtd")) return fmemopen(partitions, strlen(partitions), "r");
    if (!strcmp(path, "/sys/class/mtd/mtd0/ecc_strength"))
        return strength ? fmemopen((void *)strength, strlen(strength), "r") : NULL;
    static const unsigned offsets[] = {0, 2, 10, 138, 146, 171, 172, 173};
    unsigned n;
    int end = 0;
    assert(sscanf(path, "/sys/class/mtd/mtd%u/offset%n", &n, &end) == 1 && end && !path[end] && n < 8);
    static char buf[32];
    snprintf(buf, sizeof buf, "%u\n", (offsets[n] << 20) + (fault == MOVED && !n ? 131072 : 0));
    return fmemopen(buf, strlen(buf), "r");
}

static int test_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/dev/mtd0")) {
        assert(flags & O_NOFOLLOW);
        return RAW_FD;
    }
    if (!strcmp(path, "/tmp/.disc-spl-unsafe")) path = GUARD;
    assert(!strcmp(path, GUARD) || !strcmp(path, CARD) || !strcmp(path, CARD "/stock-spl.bin") ||
           !strcmp(path, CARD "/custom-spl.bin"));
    if (flags & O_CREAT) assert((flags & O_EXCL) && !(flags & O_TRUNC));
    return open(path, flags, 0600);
}

static int test_stat(int fd, struct stat *st) {
    assert(fd == RAW_FD);
    st->st_mode = S_IFCHR;
    st->st_rdev = makedev(MTD_CHAR_MAJOR, fault == WRONG_NODE ? 2 : 0);
    return 0;
}

static int test_ioctl(int fd, unsigned long op, void *arg) {
    assert(fd == RAW_FD);
    switch (op) {
    case MEMGETINFO:
        *(struct mtd_info_user *)arg = (struct mtd_info_user){
            .type = MTD_NANDFLASH, .flags = MTD_WRITEABLE, .size = sizeof chip,
            .erasesize = 131072, .writesize = fault == WRONG_PAGE ? 4096 : 2048, .oobsize = 64};
        return 0;
    case ECCGETSTATS:
        *(struct mtd_ecc_stats *)arg = (struct mtd_ecc_stats){
            .corrected = fault == CORRECTED && reads,
            .failed = (fault == FAILED && reads) || (fault == VERIFY_ECC && programs)};
        return 0;
    case MEMGETBADBLOCK:
        return (fault == BAD_MAP && *(off_t *)arg == 15 * 131072) ||
               (fault == LATE_BAD && programs && reads >= 48 && !*(off_t *)arg);
    case MEMREADOOB64: {
        struct mtd_oob_buf64 *oob = arg;
        assert(oob->start < sizeof chip && oob->length == 64);
        unsigned char *data = (void *)(uintptr_t)oob->usr_ptr;
        memset(data, 0xff, 64);
        if (fault == MARKER && oob->start == 2048) data[0] = 0;
        return 0;
    }
    case MEMERASE: {
        struct erase_info_user *e = arg;
        assert(e->start == 0 && e->length == 131072 && spl_unsafe());
        assert(++erases == 1);
        memset(chip, 0xff, e->length);
        return fault == ERASE ? -1 : 0;
    }
    default: abort();
    }
}

static ssize_t test_read(int fd, void *buf, size_t n, off_t pos) {
    assert(fd == RAW_FD && pos >= 0 && pos + n <= sizeof chip);
    ++reads;
    if (fault == SOURCE_CHANGED && pos == 0 && reads > 1) chip[sizeof chip - 1] ^= 1;
    memcpy(buf, chip + pos, n);
    return n - (fault == SHORT_READ);
}

static ssize_t test_write(int fd, const void *buf, size_t n, off_t pos) {
    assert(fd == RAW_FD && erases == 1 && spl_unsafe());
    assert(n == 2048 && pos >= 0 && pos % 2048 == 0 && pos + n <= 131072);
    ++programs;
    if (fault == SHORT_PROGRAM) --n;
    memcpy(chip + pos, buf, n);
    if (fault == OUTSIDE) chip[sizeof chip - 1] = 0;
    if (fault == CORRUPT_TABLE && pos == 0x5800) chip[pos] ^= 1;
    return n;
}

static int test_close(int fd) { return fd == RAW_FD ? 0 : close(fd); }

enum install_state install_state(void) {
    ++state_checks;
    return fault == PENDING && state_checks > 1 ? RUNNING : request;
}

const char *check_power(void) {
    ++power_checks;
    return fault == LOW_POWER && power_checks > 1 ? "Low power" : NULL;
}

#define klogctl test_log
#define fopen test_fopen
#define open test_open
#define fstat test_stat
#define ioctl test_ioctl
#define pread test_read
#define pwrite test_write
#define close test_close
#define lstat(path, st) lstat(GUARD, st)
#define unlink(path) unlink(GUARD)
#define syncfs(fd) (fault == SYNC ? -1 : 0)
#include "../recovery/boot.c"
#undef klogctl
#undef fopen
#undef open
#undef fstat
#undef ioctl
#undef pread
#undef pwrite
#undef close
#undef lstat
#undef unlink
#undef syncfs

static void reset(enum fault which) {
    memcpy(chip, original, sizeof chip);
    fault = which;
    erases = programs = reads = power_checks = state_checks = 0;
    request = NO_REQUEST;
}

static void gates(void) {
    memcpy(boot, "123456789", 9);
    assert(crc7(0, 9) == 0x75);
    assert(!check_nand_profile());
    probe = PROBE PROBE;
    assert(!check_nand_profile());
    probe = PROBE "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "!message\n<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<14>userspace: Found Supported device, id_manufactory = 0xc8, id_device = 0x92\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x92";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "";
    strength = NULL;
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "3\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "7\n";
    assert(!check_nand_profile());
    probe = "<6>early probe already rotated out\n";
    assert(layout_matches());
    char *name = strstr(partitions, "uboot");
    *name = 'x';
    assert(!layout_matches());
    *name = 'u';
    assert(spl_apply(BOOT_UNKNOWN));
    for (request = READY; request <= CHECKING; ++request) {
        assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
    }
    for (enum fault f = MOVED; f <= FAILED; ++f) {
        reset(f);
        enum boot_image live = BOOT_CUSTOM;
        assert(spl_review(&live) && live == BOOT_UNKNOWN);
        assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
    }
    reset(NONE);
    chip[sizeof chip - 1] ^= 1;
    assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
}

static void transactions(void) {
    reset(NONE);
    enum boot_image live;
    assert(!spl_review(&live) && live == BOOT_STOCK);
    assert(spl_apply(BOOT_CUSTOM) && !erases);
    unsigned char sha[SHA_LEN], verified[SHA_LEN];
    assert(spl_review_backup(sha));
    assert(!spl_backup(&live, sha) && live == BOOT_STOCK && !erases);
    assert(!spl_review_backup(verified) && !memcmp(sha, verified, SHA_LEN));
    assert(!spl_backup(&live, sha) && !unlink(BOOT_BACKUP));
    assert(!symlink("absent", BOOT_BACKUP));
    assert(spl_apply(BOOT_STOCK) && !erases);
    assert(!unlink(BOOT_BACKUP));
    int fd = open(BOOT_BACKUP, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "keep", 4) == 4 && !close(fd));
    assert(spl_backup(&live, sha) && spl_review_backup(sha) && !erases);
    assert(spl_apply(BOOT_STOCK) && !erases);
    char bytes[8];
    fd = open(BOOT_BACKUP, O_RDONLY);
    assert(fd >= 0 && read(fd, bytes, sizeof bytes) == 4 && !memcmp(bytes, "keep", 4) && !close(fd));
    assert(!unlink(BOOT_BACKUP));
    for (enum fault f = SYNC; f <= SOURCE_CHANGED; ++f) {
        reset(f);
        assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
        assert(!unlink(BOOT_BACKUP));
    }
    reset(NONE);
    probe = NULL; /* Restricted kernel log: rely on the live MTD profile. */
    assert(!spl_apply(BOOT_STOCK) && erases == 1 && !spl_unsafe());
    assert(!rename(BOOT_BACKUP, "saved"));
    probe = PROBE PROBE; /* Matching re-probe on resume is not a conflict. */
    assert(!spl_review(&live) && live == BOOT_CUSTOM);
    assert(spl_apply(BOOT_STOCK) && spl_apply(BOOT_CUSTOM) && erases == 1);
    assert(!spl_backup(&live, sha) && live == BOOT_CUSTOM && memcmp(sha, verified, SHA_LEN));
    assert(spl_review_backup(sha));
    /* Swapping in the genuine custom image under the approved filename
     * is still not authorization to restore it. */
    assert(!rename(CUSTOM_BACKUP, BOOT_BACKUP));
    assert(spl_review_backup(sha) && spl_apply(BOOT_CUSTOM) && erases == 1);
    assert(!unlink(BOOT_BACKUP));
    assert(!rename("saved", BOOT_BACKUP));
    erases = 0;
    assert(!spl_apply(BOOT_CUSTOM) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));
    for (enum fault f = ERASE; f <= VERIFY_ECC; ++f) {
        reset(f);
        assert(spl_apply(BOOT_STOCK) && erases == 1 && spl_unsafe());
        if (f == SHORT_PROGRAM) assert(programs == 1);
        if (f == ERASE) assert(!programs);
        assert(spl_apply(BOOT_STOCK) && erases == 1 && spl_unsafe());
        assert(!unlink(GUARD)); /* Simulate a fresh boot for the next case. */
    }
    assert(!unlink(BOOT_BACKUP));
}

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 2);
    if (argc == 2) {
        struct stat st;
        assert(!lstat(argv[1], &st) && S_ISREG(st.st_mode) && st.st_size == sizeof original);
        int fd = open(argv[1], O_RDONLY | O_NOFOLLOW);
        assert(fd >= 0 && read(fd, original, sizeof original) == sizeof original && !close(fd));
    }
    char dir[] = "/tmp/disc-spl.XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    gates();
    if (argc == 2) transactions();
    assert(!chdir("/") && !rmdir(dir));
    puts(argc == 2 ? "Linux SPL guards and transactions passed" : "Linux SPL guards passed (no capture)");
    return 0;
}
