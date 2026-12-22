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
#define LEGACY_CUSTOM "custom-spl.bin"
#define PROBE "<6>[    0.6] ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x92\n"
static const char *probe = PROBE;
static const char *strength = "7\n";
static unsigned spare_bytes = 64;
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
    assert(!strcmp(path, GUARD));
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
            .erasesize = 131072, .writesize = fault == WRONG_PAGE ? 4096 : 2048, .oobsize = spare_bytes};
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
        assert(oob->start < sizeof chip && oob->length == 1 && oob->start % 131072 <= 2048);
        unsigned char *data = (void *)(uintptr_t)oob->usr_ptr;
        *data = 0xff;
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

/* The separately linked SD publisher must fail closed on a sync error. */
int syncfs(int fd) {
    assert(fd >= 0);
    if (fault != SYNC) return 0;
    errno = EIO;
    return -1;
}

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

static void reset(enum fault which) {
    memcpy(chip, original, sizeof chip);
    fault = which;
    erases = programs = reads = power_checks = state_checks = 0;
    request = NO_REQUEST;
}

static void gates(void) {
    memcpy(boot, "123456789", 9);
    assert(crc7(0, 9) == 0x75);
    assert(!check_nand_profile(64, 1));
    probe = PROBE PROBE;
    assert(!check_nand_profile(64, 1));
    assert(check_nand_profile(128, 1));
    strength = "3\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "7\n";
    probe = PROBE "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "!message\n<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xff, id_device = 0xff\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0x0b, id_device = 0x12 extra\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<14>userspace: Found Supported device, id_manufactory = 0xc8, id_device = 0x92\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x92";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    probe = "";
    strength = NULL;
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "1\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "7\n3\n";
    assert(spl_apply(BOOT_STOCK) && !reads && !erases);
    strength = "0\n";
    assert(!check_nand_profile(64, 1) && check_nand_profile(128, 1));
    strength = "3\n";
    assert(!check_nand_profile(64, 1) && !check_nand_profile(128, 1));
    strength = "7\n";
    assert(!check_nand_profile(64, 1) && check_nand_profile(32, 1));
    assert(!check_nand_profile(128, 0) && check_nand_profile(128, 1));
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

static void create(const char *path, const void *buf, size_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, buf, size) == (ssize_t)size && !close(fd));
}

static void invalid_copies(void) {
    enum boot_image live;
    unsigned char sha[SHA_LEN];
    char path[BACKUP_PATH];
    struct image img;
    assert(!symlink("absent", LEGACY_STOCK));
    assert(spl_review_backup(sha, path) && !unlink(LEGACY_STOCK));
    reset(NONE);
    chip[sizeof chip - 1] ^= 1;
    for (size_t size = sizeof chip - 1; size <= sizeof chip; ++size) {
        create(LEGACY_STOCK, chip, size);
        assert(!image_open(&img, LEGACY_STOCK, sizeof chip));
        assert(spl_check_copy(&img, &live) && live == BOOT_UNKNOWN);
        assert(spl_restore(&img) && !reads && !erases && !spl_unsafe());
        assert(!close(img.fd) && spl_review_backup(sha, path));
        assert(!unlink(LEGACY_STOCK));
    }
}

static void remove_companion(const char *path) {
    char side[BACKUP_PATH + sizeof ".sha256.txt"];
    assert(!strncmp(path, "backup/SPL/", strlen("backup/SPL/")));
    snprintf(side, sizeof side, "%s.sha256.txt", path);
    assert(!unlink(side));
}

static void remove_stock(void) {
    char path[BACKUP_PATH];
    unsigned char sha[SHA_LEN];
    assert(!spl_review_backup(sha, path));
    remove_companion(path);
    assert(!unlink(path));
}

static void check_preserved(const char *path) {
    char bytes[8];
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && read(fd, bytes, sizeof bytes) == 4 && !memcmp(bytes, "keep", 4) && !close(fd));
    assert(!unlink(path));
}

/* Independently grouped by the DISC kernel's (OOB, ecc_max - 1) pair.
 * Run the physical boot writer, including the complete untouched tail. */
static void variants(void) {
    static const struct { unsigned spare; const char *ecc; unsigned ids[10]; } groups[] = {
        {64, "0\n", {0xa1e5, 0xcd72}},
        {64, "3\n", {0x0bf2, 0xba72, 0xc222, 0xc832, 0xc852, 0xe522, 0xe572}},
        {64, "7\n", {0x2c24, 0x9ca1, 0xc226, 0xc2a6, 0xc892}},
        {128, "3\n", {0xc952}},
        {128, "7\n", {0x0b12, 0xa1e2, 0xc8b2, 0xc8d2, 0xe5b2, 0xe5f2}}
    };
    for (unsigned g = 0; g < sizeof groups / sizeof *groups; ++g) {
        strength = groups[g].ecc;
        spare_bytes = groups[g].spare;
        for (unsigned i = 0; groups[g].ids[i]; ++i) {
            unsigned id = groups[g].ids[i];
            char line[128];
            snprintf(line, sizeof line, "<6>ingenic-sfc: Found Supported device, "
                     "id_manufactory = 0x%02x, id_device = 0x%02x\n", id >> 8, id & 255);
            probe = line;
            reset(NONE);
            enum boot_image live;
            assert(!spl_review(&live) && live == BOOT_STOCK);
            if (id == 0xe5b2) {
                assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
                continue;
            }
            assert(!spl_apply(BOOT_STOCK) && erases == 1 && !spl_unsafe());
            assert(!spl_review(&live) && live == BOOT_CUSTOM);
            erases = 0;
            assert(!spl_apply(BOOT_CUSTOM) && erases == 1 && !spl_unsafe());
            assert(!memcmp(chip, original, sizeof chip));
            remove_stock();
        }
    }
    assert(!rmdir("backup/SPL") && !rmdir("backup"));
    strength = "7\n";
    spare_bytes = 64;
    probe = PROBE;
}

static void transactions(void) {
    reset(NONE);
    enum boot_image live;
    assert(!spl_review(&live) && live == BOOT_STOCK);
    assert(spl_apply(BOOT_CUSTOM) && !erases);
    unsigned char sha[SHA_LEN], verified[SHA_LEN];
    char stock[BACKUP_PATH], custom[BACKUP_PATH];
    struct image img;
    assert(spl_review_backup(sha, stock));
    create(LEGACY_STOCK, "keep", 4);
    create(LEGACY_CUSTOM, "keep", 4);
    assert(!spl_backup(&live, sha) && live == BOOT_STOCK && !erases);
    assert(!spl_review_backup(verified, stock) && !memcmp(sha, verified, SHA_LEN));
    assert(!spl_backup(&live, sha));
    remove_stock();
    remove_stock();
    assert(spl_review_backup(sha, stock));
    for (enum fault f = SYNC; f <= SOURCE_CHANGED; ++f) {
        reset(f);
        assert(spl_apply(BOOT_STOCK) && !erases && !spl_unsafe());
        remove_stock();
    }
    reset(NONE);
    probe = NULL; /* Restricted kernel log: rely on the live MTD profile. */
    assert(!spl_apply(BOOT_STOCK) && erases == 1 && !spl_unsafe());
    assert(!spl_review_backup(sha, stock) && !memcmp(sha, verified, SHA_LEN));
    probe = PROBE PROBE; /* Matching re-probe on resume is not a conflict. */
    assert(!spl_review(&live) && live == BOOT_CUSTOM);
    assert(spl_apply(BOOT_STOCK) && erases == 1);
    assert(!spl_backup(&live, sha) && live == BOOT_CUSTOM && memcmp(sha, verified, SHA_LEN));
    assert(!backup_find(BACKUP_SPL, ".bin", CUSTOM_BOOT_SHA, custom));
    assert(!backup_open(&img, BACKUP_SPL, custom));
    assert(spl_check_copy(&img, &live) && live == BOOT_CUSTOM);
    assert(spl_restore(&img) && erases == 1 && !close(img.fd));
    check_preserved(LEGACY_STOCK);
    check_preserved(LEGACY_CUSTOM);

    /* A genuine custom image is not the stock rescue copy, even under
     * the stock path or when the old root filename is the only option. */
    char path[BACKUP_PATH];
    assert(!rename(stock, "saved") && !rename(custom, stock));
    assert(backup_open(&img, BACKUP_SPL, stock));
    assert(spl_review_backup(sha, path) && spl_apply(BOOT_CUSTOM) && erases == 1);
    assert(!rename(stock, LEGACY_STOCK));
    assert(spl_review_backup(sha, path) && spl_apply(BOOT_CUSTOM) && erases == 1);
    assert(!rename(LEGACY_STOCK, custom) && !rename("saved", stock));

    /* Even an already open, approved file can change in place. Check
     * both the selector and an unprogrammed block before any erase. */
    assert(!backup_open(&img, BACKUP_SPL, stock));
    assert(!spl_check_copy(&img, &live) && live == BOOT_CUSTOM);
    int fd = open(stock, O_WRONLY);
    assert(fd >= 0 && pwrite(fd, chip, BLOCK_SIZE_BYTES, 0) == BLOCK_SIZE_BYTES);
    assert(spl_restore(&img) && erases == 1 && !spl_unsafe());
    assert(pwrite(fd, original, BLOCK_SIZE_BYTES, 0) == BLOCK_SIZE_BYTES);
    size_t last = sizeof chip - 1;
    unsigned char bad = original[last] ^ 1;
    assert(pwrite(fd, &bad, 1, last) == 1);
    assert(spl_restore(&img) && erases == 1 && !spl_unsafe());
    assert(pwrite(fd, original + last, 1, last) == 1 && !close(fd));
    erases = 0;
    assert(!spl_restore(&img) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));
    assert(spl_check_copy(&img, &live) && live == BOOT_STOCK);
    assert(spl_restore(&img) && erases == 1 && !close(img.fd));
    remove_stock();

    /* Restoring custom, like the installer, needs a durable stock rescue. */
    assert(!backup_open(&img, BACKUP_SPL, custom));
    reset(SYNC);
    assert(!spl_check_copy(&img, &live) && live == BOOT_STOCK);
    assert(spl_restore(&img) && !erases && !spl_unsafe());
    remove_stock();
    reset(NONE);
    assert(!spl_restore(&img) && erases == 1 && !spl_unsafe() && !close(img.fd));
    assert(!spl_review_backup(sha, stock) && !memcmp(sha, verified, SHA_LEN));
    erases = 0;
    assert(!spl_apply(BOOT_CUSTOM) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));

    /* Legacy files stay selectable but are not new backup destinations. */
    assert(!rename(stock, LEGACY_STOCK) && !rename(custom, LEGACY_CUSTOM));
    remove_companion(stock);
    remove_companion(custom);
    assert(!spl_review_backup(sha, stock) && !strcmp(stock, LEGACY_STOCK));
    assert(!backup_open(&img, BACKUP_SPL, LEGACY_CUSTOM));
    reset(NONE);
    assert(!spl_check_copy(&img, &live) && live == BOOT_STOCK);
    assert(!spl_restore(&img) && erases == 1 && !close(img.fd));
    remove_stock();
    erases = 0;
    assert(!spl_apply(BOOT_CUSTOM) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));
    assert(!unlink(LEGACY_CUSTOM) && !unlink(LEGACY_STOCK));
    for (enum fault f = ERASE; f <= VERIFY_ECC; ++f) {
        reset(f);
        assert(spl_apply(BOOT_STOCK) && erases == 1 && spl_unsafe());
        if (f == SHORT_PROGRAM) assert(programs == 1);
        if (f == ERASE) assert(!programs);
        assert(spl_apply(BOOT_STOCK) && erases == 1 && spl_unsafe());
        assert(!unlink(GUARD)); /* Simulate a fresh boot for the next case. */
        remove_stock();
    }
    assert(!rmdir("backup/SPL") && !rmdir("backup"));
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
    invalid_copies();
    if (argc == 2) {
        variants();
        transactions();
    }
    assert(!chdir("/") && !rmdir(dir));
    puts(argc == 2 ? "Linux SPL guards and transactions passed" : "Linux SPL guards passed (no capture)");
    return 0;
}
