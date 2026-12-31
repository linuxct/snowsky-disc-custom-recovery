/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* No device access. Supply any subset of the factory mtd0 dumps in
 * July, December, March order to exercise all available transitions. */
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
static unsigned char chip[2 << 20];
static const unsigned char *original;
enum { DECEMBER, MARCH, JULY, REVISIONS };
static const enum boot_image revisions[REVISIONS][2] = {
    [DECEMBER] = {BOOT_DEC_STOCK, BOOT_DEC_CUSTOM},
    [MARCH] = {BOOT_MAR_STOCK, BOOT_MAR_CUSTOM},
    [JULY] = {BOOT_JUL_STOCK, BOOT_JUL_CUSTOM}
};
static enum boot_image fixture_stock = BOOT_DEC_STOCK, fixture_custom = BOOT_DEC_CUSTOM;
static enum install_state request;
static enum fault {
    NONE, MOVED, WRONG_NODE, WRONG_PAGE, BAD_MAP, MARKER, SHORT_READ, CORRECTED, FAILED,
    HASH_FAILED, SYNC, LOW_POWER, PENDING, SOURCE_CHANGED, ERASE, SHORT_PROGRAM, OUTSIDE,
    CORRUPT_TABLE, LATE_BAD, VERIFY_ECC
} fault;
static unsigned erases, programs, reads, write_opens, power_checks, state_checks;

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
        if ((flags & O_ACCMODE) != O_RDONLY) ++write_opens;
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

static int test_hash(const void *data, size_t size, unsigned char digest[SHA_LEN]) {
    return fault == HASH_FAILED ? -1 : hash_block(data, size, digest);
}

#define hash_block test_hash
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
#undef hash_block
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
    erases = programs = reads = write_opens = power_checks = state_checks = 0;
    request = NO_REQUEST;
}

/* Chronological order and chip coverage independent of the generated pins.
 * An incompatible December source can only be repaired with supported stock. */
static void transitions(unsigned support, int december_supported) {
    for (unsigned from = 0; from < REVISIONS; ++from)
        for (unsigned to = 0; to < REVISIONS; ++to)
            for (unsigned src = 0; src < 2; ++src)
                for (unsigned dst = 0; dst < 2; ++dst) {
                    int allowed = to > from || (to == from && src != dst);
                    if (!december_supported && from == DECEMBER && dst) allowed = 0;
                    if (!december_supported && to == DECEMBER) allowed = 0;
                    const char *err = transition(revisions[from][src], revisions[to][dst], support);
                    assert((err == NULL) == allowed);
                }
}

static void gates(void) {
    unsigned support;
    memcpy(boot, "123456789", 9);
    assert(crc7(0, 9) == 0x75);
    assert(!check_nand_profile(64, &support) && support == (DISC_DEC | DISC_MAR | DISC_JUL));
    transitions(support, 1);
    probe = PROBE PROBE;
    assert(!check_nand_profile(64, &support) && support == (DISC_DEC | DISC_MAR | DISC_JUL));
    assert(check_nand_profile(128, &support));
    strength = "3\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    strength = "7\n";
    probe = PROBE "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "!message\n<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x52\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xff, id_device = 0xff\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0x0b, id_device = 0x12 extra\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "<14>userspace: Found Supported device, id_manufactory = 0xc8, id_device = 0x92\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xc8, id_device = 0x92";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    probe = "";
    strength = NULL;
    assert(spl_apply(fixture_stock) && !reads && !erases);
    strength = "1\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    strength = "7\n3\n";
    assert(spl_apply(fixture_stock) && !reads && !erases);
    strength = "0\n";
    assert(!check_nand_profile(64, &support) && check_nand_profile(128, &support));
    strength = "3\n";
    assert(!check_nand_profile(64, &support) && !check_nand_profile(128, &support));
    strength = "7\n";
    assert(!check_nand_profile(64, &support) && check_nand_profile(32, &support));
    assert(!check_nand_profile(128, &support) && support == (DISC_MAR | DISC_JUL));
    transitions(support, 0);
    assert(transition(BOOT_JUL_STOCK, BOOT_JUL_CUSTOM, 0));
    assert(transition(BOOT_DEC_STOCK, BOOT_JUL_STOCK, DISC_DEC));
    assert(transition(BOOT_DEC_STOCK, BOOT_DEC_CUSTOM, support));
    assert(!transition(BOOT_JUL_STOCK, BOOT_JUL_CUSTOM, support));
    probe = "<6>early probe already rotated out\n";
    assert(layout_matches());
    char *name = strstr(partitions, "uboot");
    *name = 'x';
    assert(!layout_matches());
    *name = 'u';
    assert(spl_apply(BOOT_UNKNOWN));
    for (request = READY; request <= CHECKING; ++request) {
        assert(spl_apply(fixture_stock) && !erases && !spl_unsafe());
    }
    for (enum fault f = MOVED; f <= HASH_FAILED; ++f) {
        reset(f);
        enum boot_image live = fixture_custom;
        unsigned char sha[SHA_LEN];
        assert(spl_backup(&live, sha) && !write_opens && !erases && !programs);
        assert(spl_review(&live) && live == BOOT_UNKNOWN);
        assert(spl_apply(fixture_stock) && !erases && !spl_unsafe());
    }
    reset(NONE);
    chip[sizeof chip - 1] ^= 1;
    assert(spl_apply(fixture_stock) && !erases && !spl_unsafe());
}

static void create(const char *path, const void *buf, size_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, buf, size) == (ssize_t)size && !close(fd));
}

static void invalid_copies(void) {
    enum boot_image live, target;
    unsigned char sha[SHA_LEN];
    char path[BACKUP_PATH];
    struct image img;
    assert(!symlink("absent", LEGACY_STOCK));
    assert(spl_review_backup(fixture_custom, sha, path) && !unlink(LEGACY_STOCK));
    reset(NONE);
    chip[sizeof chip - 1] ^= 1;
    for (size_t size = sizeof chip - 1; size <= sizeof chip; ++size) {
        create(LEGACY_STOCK, chip, size);
        assert(!image_open(&img, LEGACY_STOCK, sizeof chip));
        assert(spl_check_copy(&img, &live, &target) && live == BOOT_UNKNOWN && target == BOOT_UNKNOWN);
        assert(spl_restore(&img, fixture_stock) && !reads && !erases && !spl_unsafe());
        assert(!close(img.fd) && spl_review_backup(fixture_custom, sha, path));
        assert(!unlink(LEGACY_STOCK));
    }
}

static void remove_companion(const char *path) {
    char side[BACKUP_PATH + sizeof ".sha256.txt"];
    assert(!strncmp(path, "backup/SPL/", strlen("backup/SPL/")));
    snprintf(side, sizeof side, "%s.sha256.txt", path);
    assert(!unlink(side));
}

static void unknown_backup(int have_stock) {
    enum boot_image live = fixture_stock, target;
    unsigned char sha[SHA_LEN], expected[SHA_LEN];
    char path[BACKUP_PATH], stock[BACKUP_PATH], hex[65];
    struct image img;
    reset(NONE);
    /* Leave the header, selector and entire physical tail intact. */
    chip[BLOCK_SIZE_BYTES - 1] ^= 1;
    assert(!hash_block(chip, sizeof chip, expected) && pinned(expected) == BOOT_UNKNOWN);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xfa, id_device = 0xce\n";
    strength = NULL;
    assert(!spl_backup(&live, sha) && live == BOOT_UNKNOWN && !write_opens);
    assert(image_nand_check(0) && image_nand_check(1) && spl_review(&live));
    assert(!erases && !programs && !write_opens);
    probe = PROBE;
    strength = "7\n";
    assert(!image_nand_check(0) && !image_nand_check(1));
    assert(!memcmp(sha, expected, SHA_LEN));
    sha_text(expected, hex);
    assert(!backup_find(BACKUP_SPL, ".bin", hex, path));
    assert(!backup_open(&img, BACKUP_SPL, path) && img.file_size == sizeof chip);
    assert(!memcmp(img.sha, expected, SHA_LEN));
    assert(spl_review_backup(fixture_custom, sha, stock));
    assert(spl_review(&live) && live == BOOT_UNKNOWN && !write_opens);
    assert(spl_apply(BOOT_UNKNOWN) && spl_apply(fixture_stock) && spl_apply(fixture_custom));
    if (have_stock) {
        struct image known;
        create(LEGACY_STOCK, original, sizeof chip);
        assert(!backup_open(&known, BACKUP_SPL, LEGACY_STOCK));
        assert(spl_check_copy(&known, &live, &target) && target == fixture_stock && live == BOOT_UNKNOWN);
        assert(spl_restore(&known, live) && spl_restore(&known, fixture_custom));
        assert(!close(known.fd) && !unlink(LEGACY_STOCK));
    }
    assert(!erases && !programs && !spl_unsafe());
    /* A valid sidecar proves the SD copy, not permission to flash it. */
    reset(NONE);
    assert(spl_check_copy(&img, &live, &target) && target == BOOT_UNKNOWN);
    assert(spl_restore(&img, fixture_stock) && !write_opens && !erases && !programs && !spl_unsafe());
    assert(!close(img.fd));
    remove_companion(path);
    assert(!unlink(path) && !rmdir("backup/SPL") && !rmdir("backup"));
}

static void remove_stock(void) {
    char path[BACKUP_PATH];
    unsigned char sha[SHA_LEN];
    assert(!spl_review_backup(fixture_custom, sha, path));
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
            unsigned support;
            assert(!check_nand_profile(spare_bytes, &support));
            transitions(support, id != 0xe5b2);
            enum boot_image live;
            assert(!spl_review(&live) && live == fixture_stock);
            if (id == 0xe5b2 && fixture_stock == BOOT_DEC_STOCK) {
                assert(spl_apply(fixture_stock) && !erases && !spl_unsafe());
                continue;
            }
            assert(!spl_apply(fixture_stock) && erases == 1 && !spl_unsafe());
            assert(!spl_review(&live) && live == fixture_custom);
            erases = 0;
            assert(!spl_apply(fixture_custom) && erases == 1 && !spl_unsafe());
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
    enum boot_image live, target;
    assert(!spl_review(&live) && live == fixture_stock);
    assert(spl_apply(fixture_custom) && !erases);
    unsigned char sha[SHA_LEN], verified[SHA_LEN];
    char stock[BACKUP_PATH], custom[BACKUP_PATH];
    struct image img;
    assert(spl_review_backup(fixture_custom, sha, stock));
    create(LEGACY_STOCK, "keep", 4);
    create(LEGACY_CUSTOM, "keep", 4);
    assert(!spl_backup(&live, sha) && live == fixture_stock && !erases);
    assert(!spl_review_backup(fixture_custom, verified, stock) && !memcmp(sha, verified, SHA_LEN));
    assert(!spl_backup(&live, sha));
    remove_stock();
    remove_stock();
    assert(spl_review_backup(fixture_custom, sha, stock));
    for (enum fault f = SYNC; f <= SOURCE_CHANGED; ++f) {
        reset(f);
        assert(spl_apply(fixture_stock) && !erases && !spl_unsafe());
        remove_stock();
    }
    reset(NONE);
    probe = NULL; /* Restricted kernel log: rely on the live MTD profile. */
    assert(!spl_apply(fixture_stock) && erases == 1 && !spl_unsafe());
    assert(!spl_review_backup(fixture_custom, sha, stock) && !memcmp(sha, verified, SHA_LEN));
    probe = PROBE PROBE; /* Matching re-probe on resume is not a conflict. */
    assert(!spl_review(&live) && live == fixture_custom);
    assert(spl_apply(fixture_stock) && erases == 1);
    assert(!spl_backup(&live, sha) && live == fixture_custom && memcmp(sha, verified, SHA_LEN));
    assert(!backup_find(BACKUP_SPL, ".bin", spl_pins[fixture_custom].sha, custom));
    assert(!backup_open(&img, BACKUP_SPL, custom));
    assert(spl_check_copy(&img, &live, &target) && live == fixture_custom && target == live);
    assert(spl_restore(&img, live) && erases == 1 && !close(img.fd));
    check_preserved(LEGACY_STOCK);
    check_preserved(LEGACY_CUSTOM);

    /* A genuine custom image is not the stock rescue copy, even under
     * the stock path or when the old root filename is the only option. */
    char path[BACKUP_PATH];
    assert(!rename(stock, "saved") && !rename(custom, stock));
    assert(backup_open(&img, BACKUP_SPL, stock));
    assert(spl_review_backup(fixture_custom, sha, path) && spl_apply(fixture_custom) && erases == 1);
    assert(!rename(stock, LEGACY_STOCK));
    assert(spl_review_backup(fixture_custom, sha, path) && spl_apply(fixture_custom) && erases == 1);
    assert(!rename(LEGACY_STOCK, custom) && !rename("saved", stock));

    /* Even an already open, approved file can change in place. Check
     * both the selector and an unprogrammed block before any erase. */
    assert(!backup_open(&img, BACKUP_SPL, stock));
    assert(!spl_check_copy(&img, &live, &target) && live == fixture_custom && target == fixture_stock);
    int fd = open(stock, O_WRONLY);
    assert(fd >= 0 && pwrite(fd, chip, BLOCK_SIZE_BYTES, 0) == BLOCK_SIZE_BYTES);
    assert(spl_restore(&img, live) && erases == 1 && !spl_unsafe());
    assert(pwrite(fd, original, BLOCK_SIZE_BYTES, 0) == BLOCK_SIZE_BYTES);
    size_t last = sizeof chip - 1;
    unsigned char bad = original[last] ^ 1;
    assert(pwrite(fd, &bad, 1, last) == 1);
    assert(spl_restore(&img, live) && erases == 1 && !spl_unsafe());
    assert(pwrite(fd, original + last, 1, last) == 1 && !close(fd));
    erases = 0;
    assert(!spl_restore(&img, live) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));
    assert(spl_check_copy(&img, &live, &target) && live == fixture_stock && target == live);
    assert(spl_restore(&img, live) && erases == 1 && !close(img.fd));
    remove_stock();

    /* Restoring custom, like the installer, needs a durable stock rescue. */
    assert(!backup_open(&img, BACKUP_SPL, custom));
    reset(SYNC);
    assert(!spl_check_copy(&img, &live, &target) && live == fixture_stock && target == fixture_custom);
    assert(spl_restore(&img, live) && !erases && !spl_unsafe());
    remove_stock();
    reset(NONE);
    assert(!spl_restore(&img, live) && erases == 1 && !spl_unsafe() && !close(img.fd));
    assert(!spl_review_backup(fixture_custom, sha, stock) && !memcmp(sha, verified, SHA_LEN));
    erases = 0;
    assert(!spl_apply(fixture_custom) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));

    /* Legacy files stay selectable but are not new backup destinations. */
    assert(!rename(stock, LEGACY_STOCK) && !rename(custom, LEGACY_CUSTOM));
    remove_companion(stock);
    remove_companion(custom);
    assert(!spl_review_backup(fixture_custom, sha, stock) && !strcmp(stock, LEGACY_STOCK));
    assert(!backup_open(&img, BACKUP_SPL, LEGACY_CUSTOM));
    reset(NONE);
    assert(!spl_check_copy(&img, &live, &target) && live == fixture_stock && target == fixture_custom);
    assert(!spl_restore(&img, live) && erases == 1 && !close(img.fd));
    remove_stock();
    erases = 0;
    assert(!spl_apply(fixture_custom) && erases == 1 && !spl_unsafe());
    assert(!memcmp(original, chip, sizeof chip));
    assert(!unlink(LEGACY_CUSTOM) && !unlink(LEGACY_STOCK));
    for (enum fault f = ERASE; f <= VERIFY_ECC; ++f) {
        reset(f);
        assert(spl_apply(fixture_stock) && erases == 1 && spl_unsafe());
        if (f == SHORT_PROGRAM) assert(programs == 1);
        if (f == ERASE) assert(!programs);
        assert(spl_apply(fixture_stock) && erases == 1 && spl_unsafe());
        assert(!unlink(GUARD)); /* Simulate a fresh boot for the next case. */
        remove_stock();
    }
    assert(!rmdir("backup/SPL") && !rmdir("backup"));
}

static enum boot_image capture(const char *path, unsigned char *data) {
    struct stat st;
    assert(!lstat(path, &st) && S_ISREG(st.st_mode) && st.st_size == sizeof chip);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    assert(fd >= 0 && read(fd, data, sizeof chip) == sizeof chip && !close(fd));
    unsigned char sha[SHA_LEN];
    assert(!hash_block(data, sizeof chip, sha));
    return pinned(sha);
}

static void upgrades(const unsigned char *older, const enum boot_image earlier[2]) {
    unsigned char sha[SHA_LEN];
    char path[BACKUP_PATH], new_stock[BACKUP_PATH], old_stock[BACKUP_PATH];
    enum boot_image live, target;
    /* Preserve the newer release's rescue next to later-dated backups. */
    reset(NONE);
    assert(!spl_apply(fixture_stock));
    assert(!spl_review_backup(fixture_custom, sha, new_stock));
    create(LEGACY_CUSTOM, chip, sizeof chip);
    struct image next[2], old[2];
    assert(!backup_open(&next[0], BACKUP_SPL, new_stock));
    assert(!backup_open(&next[1], BACKUP_SPL, LEGACY_CUSTOM));
    reset(NONE);
    memcpy(chip, older, sizeof chip);
    assert(!spl_apply(earlier[0]));
    assert(!spl_review_backup(earlier[1], sha, old_stock));
    assert(!backup_open(&old[0], BACKUP_SPL, old_stock));
    assert(!spl_backup(&live, sha) && live == earlier[1]);
    char custom[BACKUP_PATH];
    assert(!backup_find(BACKUP_SPL, ".bin", spl_pins[live].sha, custom));
    assert(!backup_open(&old[1], BACKUP_SPL, custom));

    for (unsigned source = 0; source < 2; ++source) {
        enum boot_image from = earlier[source];
        for (unsigned dest = 0; dest < 2; ++dest) {
            enum boot_image to = dest ? fixture_custom : fixture_stock;
            reset(NONE);
            assert(pread(old[source].fd, chip, sizeof chip, 0) == sizeof chip);
            assert(!spl_check_copy(&next[dest], &live, &target) && live == from && target == to);
            assert(!spl_restore(&next[dest], live) && erases == 1 && !spl_unsafe());
            assert(!spl_review(&live) && live == to);
            assert(spl_check_copy(&old[source], &live, &target) && live == to && target == from);
            assert(spl_restore(&old[source], live) && erases == 1 && !spl_unsafe());
            assert(!spl_review_backup(fixture_custom, sha, path) && !strcmp(path, new_stock));
            if (!source) {
                assert(!spl_review_backup(earlier[1], sha, path) && strcmp(path, old_stock));
                remove_companion(path);
                assert(!unlink(path));
            }
        }
    }

    /* No same-kind substitution after approval. */
    reset(NONE);
    assert(spl_apply(earlier[0]) && !erases);
    assert(spl_restore(&next[1], earlier[0]) && !erases);
    probe = "<6>ingenic-sfc: Found Supported device, id_manufactory = 0xe5, id_device = 0xb2\n";
    spare_bytes = 128;
    assert(pread(old[1].fd, chip, sizeof chip, 0) == sizeof chip);
    if (earlier[0] == BOOT_DEC_STOCK) {
        assert(spl_apply(earlier[1]) && !erases);
        assert(spl_check_copy(&next[1], &live, &target) && spl_restore(&next[1], live) && !erases);
    } else {
        assert(!spl_check_copy(&next[1], &live, &target) && !spl_restore(&next[1], live));
        assert(erases == 1 && !spl_review(&live) && live == fixture_custom);
        erases = 0;
        assert(pread(old[1].fd, chip, sizeof chip, 0) == sizeof chip);
    }
    assert(!spl_check_copy(&next[0], &live, &target) && !spl_restore(&next[0], live));
    assert(erases == 1 && !memcmp(chip, original, sizeof chip));
    probe = PROBE;
    spare_bytes = 64;

    /* Automatic unpatching must never cross releases, even when the
     * only stock rescue is a genuine upgrade or a legacy downgrade. */
    assert(!close(next[0].fd) && !close(old[0].fd));
    reset(NONE);
    assert(pread(old[1].fd, chip, sizeof chip, 0) == sizeof chip && !close(old[1].fd));
    assert(!rename(old_stock, "saved"));
    assert(spl_review_backup(earlier[1], sha, path) && spl_apply(earlier[1]) && !erases);
    assert(!rename("saved", old_stock));
    remove_stock();
    reset(NONE);
    assert(pread(next[1].fd, chip, sizeof chip, 0) == sizeof chip && !close(next[1].fd));
    assert(spl_review_backup(fixture_custom, sha, path) && spl_apply(fixture_custom) && !erases);
    assert(!rename(old_stock, LEGACY_STOCK));
    assert(spl_review_backup(fixture_custom, sha, path) && spl_apply(fixture_custom) && !erases);
    assert(!spl_review_backup(earlier[1], sha, path) && !strcmp(path, LEGACY_STOCK));
    remove_companion(old_stock);
    remove_companion(custom);
    assert(!unlink(custom) && !unlink(LEGACY_STOCK) && !unlink(LEGACY_CUSTOM));
    assert(!rmdir("backup/SPL") && !rmdir("backup"));
}

int main(int argc, char **argv) {
    assert(argc >= 1 && argc <= REVISIONS + 1);
    static unsigned char data[REVISIONS][sizeof chip];
    const unsigned char *available[REVISIONS] = {0};
    static const unsigned order[] = {JULY, DECEMBER, MARCH};
    unsigned pos = 0;
    for (int i = 1; i < argc; ++i) {
        enum boot_image stock = capture(argv[i], data[i - 1]);
        while (pos < REVISIONS && revisions[order[pos]][0] != stock) ++pos;
        assert(pos < REVISIONS);
        available[order[pos++]] = data[i - 1];
    }
    char dir[] = "/tmp/disc-spl.XXXXXX";
    assert(mkdtemp(dir) && !chdir(dir));
    if (argc == 1) {
        original = data[0];
        gates();
        unknown_backup(0);
        invalid_copies();
    }
    for (unsigned i = 0; i < REVISIONS; ++i) {
        if (!available[i]) continue;
        fixture_stock = revisions[i][0];
        fixture_custom = revisions[i][1];
        original = available[i];
        reset(NONE);
        gates();
        unknown_backup(1);
        invalid_copies();
        variants();
        transactions();
        for (unsigned j = 0; j < i; ++j)
            if (available[j]) upgrades(available[j], revisions[j]);
    }
    assert(!chdir("/") && !rmdir(dir));
    puts(argc >= 2 ? "Linux SPL guards and transactions passed" : "Linux SPL guards passed (no capture)");
    return 0;
}
