/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/major.h>
#include <mtd/mtd-user.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include "actions.h"
#include "device.h"
#include "custom-spl.h"

#define BOOT_BACKUP CARD "/stock-spl.bin"
#define CUSTOM_BACKUP CARD "/custom-spl.bin"
#define ERASE_GUARD "/tmp/.disc-spl-unsafe"
#define PAGE_BYTES 2048u
#define OOB_BYTES 64u
#define MIB (1024u * 1024u)

_Static_assert(BLOCK_SIZE_BYTES == 64 * PAGE_BYTES, "DISC eraseblock");
_Static_assert(sizeof custom_spl_patch == 0x2a0c - 0x2940, "DISC selector");
static unsigned char boot[2 * MIB];

/* Linux, unlike the USB writer, uses the bound driver's NAND operations.
 * Its probe can run again on resume, and early messages can leave the ring.
 * A conflicting ID is a veto, not an excuse to fall back to geometry. */
static const char *check_nand_profile(void) {
    enum { READ_ALL = 3 };
    char *log = (char *)boot;
    int n = klogctl(READ_ALL, log, sizeof boot - 1);
    unsigned matches = 0;
    if (n > 0) {
        /* An unrelated binary message must not hide a later conflicting ID. */
        for (int i = 0; i < n; ++i) if (!log[i]) log[i] = '?';
        log[n] = 0;
        char *line;
        while ((line = strsep(&log, "\n"))) {
            char *id = strstr(line, "Found Supported device, id_manufactory");
            if (!id) continue;
            if (strncmp(line, "<6>", 3) || !log ||
                strcmp(id, "Found Supported device, id_manufactory = 0xc8, id_device = 0x92")) {
                fprintf(stderr, "SPL: conflicting NAND probe: %.96s\n", id);
                return "Unexpected NAND ID";
            }
            ++matches;
        }
    }
    if (matches) {
        fprintf(stderr, "SPL: NAND ID c892 (%u kernel probes)\n", matches);
        return NULL;
    }

    /* The DISC SFC driver exports ecc_max - 1 (8 - 1 on GD5F2GM7UE).
     * This is a compatibility check, not a JEDEC ID. Still require the
     * exact live layout, device geometry, OOB, ECC and full boot digest. */
    fprintf(stderr, "SPL: no NAND probe in kernel log (bytes=%d errno=%d)\n",
            n, n < 0 ? errno : 0);
    FILE *f = fopen("/sys/class/mtd/mtd0/ecc_strength", "re");
    if (!f) return "Cannot read NAND profile";
    char value[16] = {0};
    int ok = fgets(value, sizeof value, f) && !strcmp(value, "7\n") &&
             fgetc(f) == EOF && !ferror(f);
    if (fclose(f)) ok = 0;
    fprintf(stderr, "SPL: MTD ECC strength=%s", *value ? value : "unavailable\n");
    return ok ? NULL : "Unexpected NAND profile";
}

/* Match the complete Cloner layout in the live kernel. Neither mtd index
 * nor the partition bytes alone establish the physical erase address. */
static int layout_matches(void) {
    static const struct { const char *name; unsigned mib; } parts[] = {
        {"uboot", 2}, {"kernel", 8}, {"rootfs", 128}, {"kernel2", 8},
        {"rootfs2", 25}, {"ota", 1}, {"mac", 1}, {"userdata", 83}
    };
    FILE *f = fopen("/proc/mtd", "re");
    if (!f) return 0;
    char line[80], want[80], path[64];
    int ok = fgets(line, sizeof line, f) && !strcmp(line, "dev:    size   erasesize  name\n");
    unsigned offset = 0;
    for (unsigned i = 0; ok && i < sizeof parts / sizeof *parts; ++i) {
        unsigned size = parts[i].mib * MIB;
        snprintf(want, sizeof want, "mtd%u: %08x %08x \"%s\"\n", i, size,
                 BLOCK_SIZE_BYTES, parts[i].name);
        if (!fgets(line, sizeof line, f) || strcmp(line, want)) {
            ok = 0;
            break;
        }
        snprintf(path, sizeof path, "/sys/class/mtd/mtd%u/offset", i);
        FILE *attr = fopen(path, "re");
        if (!attr) {
            ok = 0;
            break;
        }
        snprintf(want, sizeof want, "%u\n", offset);
        ok = fgets(line, sizeof line, attr) && !strcmp(line, want) &&
             fgetc(attr) == EOF && !ferror(attr);
        if (fclose(attr)) ok = 0;
        offset += size;
    }
    ok = ok && fgetc(f) == EOF && !ferror(f);
    return !fclose(f) && ok;
}

static int boot_node(int fd) {
    struct stat st;
    struct mtd_info_user m;
    return !fstat(fd, &st) && S_ISCHR(st.st_mode) && st.st_rdev == makedev(MTD_CHAR_MAJOR, 0) &&
           !ioctl(fd, MEMGETINFO, &m) && m.type == MTD_NANDFLASH && m.flags == MTD_CAP_NANDFLASH &&
           m.size == sizeof boot && m.erasesize == BLOCK_SIZE_BYTES &&
           m.writesize == PAGE_BYTES && m.oobsize == OOB_BYTES;
}

static int clean_ecc(int fd) {
    struct mtd_ecc_stats s;
    if (ioctl(fd, ECCGETSTATS, &s)) return 0;
    if (!s.failed && !s.corrected && !s.badblocks && !s.bbtblocks) return 1;
    fprintf(stderr, "ECC mtd0: failed=%u corrected=%u bad=%u bbt=%u\n",
            s.failed, s.corrected, s.badblocks, s.bbtblocks);
    return 0;
}

/* Check the driver's bad-block table AND the spare markers. The kernel's
 * in-memory table need not reflect a new marker. No logical boot view. */
static int good_block(int fd, off_t start) {
    _Static_assert(sizeof start == 8, "MEMGETBADBLOCK requires a 64-bit offset");
    if (ioctl(fd, MEMGETBADBLOCK, &start)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned char spare[OOB_BYTES] = {0};
        struct mtd_oob_buf64 oob = {.start = start + i * PAGE_BYTES,
            .length = sizeof spare, .usr_ptr = (uintptr_t)spare};
        if (ioctl(fd, MEMREADOOB64, &oob) || oob.length != sizeof spare || spare[0] != 0xff)
            return 0;
    }
    return 1;
}

/* X2000 SPI header CRC-7/MMC, unshifted, as in spl/factory.py. */
static unsigned char crc7(unsigned start, unsigned end) {
    unsigned char v = 0;
    for (unsigned i = start; i < end; ++i) {
        v ^= boot[i];
        for (unsigned j = 0; j < 8; ++j) v = (v << 1) ^ ((v & 128) ? 0x12 : 0);
    }
    return v >> 1;
}

static enum boot_image identity(void) {
    unsigned char digest[SHA_LEN];
    char hex[65];
    if (boot[9] != crc7(0x800, 0x40e4) || boot[14] != crc7(0x100, 0x200) ||
        boot[15] != crc7(0, 15) || hash_block(boot, sizeof boot, digest)) return BOOT_UNKNOWN;
    sha_text(digest, hex);
    if (!strcmp(hex, STOCK_BOOT_SHA)) return BOOT_STOCK;
    if (!strcmp(hex, CUSTOM_BOOT_SHA)) return BOOT_CUSTOM;
    return BOOT_UNKNOWN;
}

static const char *read_boot(int fd, enum boot_image *installed) {
    if (!clean_ecc(fd)) return "Cannot confirm clean SPL ECC";
    for (unsigned pos = 0; pos < sizeof boot; pos += BLOCK_SIZE_BYTES) {
        if (!good_block(fd, pos)) return "Bad or unreadable boot block";
        if (pread(fd, boot + pos, BLOCK_SIZE_BYTES, pos) != BLOCK_SIZE_BYTES)
            return "Cannot read boot partition";
    }
    if (!clean_ecc(fd)) return "SPL ECC check failed";
    *installed = identity();
    return *installed == BOOT_UNKNOWN ? "Unknown SPL or damaged boot data" : NULL;
}

/* The guard outlives a worker killed during erase, program or verification.
 * Never clear it on an error, nor blindly retry a failed write. */
int spl_unsafe(void) {
    struct stat st;
    return !lstat(ERASE_GUARD, &st) || errno != ENOENT;
}

static const char *open_boot(int *fd, int write_access, enum boot_image *installed) {
    *installed = BOOT_UNKNOWN;
    if (spl_unsafe()) return "SPL unsafe - do not reboot";
    if (install_state() != NO_REQUEST) return "OS installation pending";
    const char *err = check_nand_profile();
    if (err) return err;
    if (!layout_matches()) return "Unexpected NAND partitions";
    *fd = open("/dev/mtd0", (write_access ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (*fd < 0 || !boot_node(*fd)) return "Wrong or inaccessible boot device";
    return read_boot(*fd, installed);
}

const char *spl_review(enum boot_image *installed) {
    int fd = -1;
    const char *err = open_boot(&fd, 0, installed);
    if (fd >= 0) close(fd);
    return err;
}

static const char *save_spl(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return errno == EEXIST ? NULL : "Cannot create SPL backup";
    int ok = write(fd, boot, sizeof boot) == sizeof boot && !fsync(fd);
    if (close(fd) || !ok) {
        unlink(path);
        return "Cannot save SPL backup";
    }
    fd = open(CARD, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return "Cannot open SD card";
    ok = !fsync(fd) && !syncfs(fd);
    return close(fd) || !ok ? "Cannot sync SD card" : NULL;
}

static const char *open_spl_copy(struct image *copy, enum boot_image source) {
    int stock = source == BOOT_STOCK;
    if (image_open(copy, stock ? BOOT_BACKUP : CUSTOM_BACKUP, sizeof boot))
        return stock ? "Need stock-spl.bin on SD" : "Cannot read custom-spl.bin";
    char hex[65];
    sha_text(copy->sha, hex);
    if (copy->size != sizeof boot || strcmp(hex, stock ? STOCK_BOOT_SHA : CUSTOM_BOOT_SHA)) {
        close(copy->fd);
        return stock ? "Invalid stock-spl.bin" : "Invalid custom-spl.bin";
    }
    return NULL;
}

static const char *verify_spl_copy(enum boot_image source, unsigned char sha[SHA_LEN]) {
    struct image copy;
    const char *err = open_spl_copy(&copy, source);
    if (err) return err;
    memcpy(sha, copy.sha, SHA_LEN);
    return close(copy.fd) ? "Cannot close SPL backup" : NULL;
}

const char *spl_backup(enum boot_image *installed, unsigned char sha[SHA_LEN]) {
    const char *err = check_power();
    if (!err) err = spl_review(installed);
    if (!err) err = save_spl(*installed == BOOT_STOCK ? BOOT_BACKUP : CUSTOM_BACKUP);
    if (!err) err = verify_spl_copy(*installed, sha);
    return err;
}

const char *spl_review_backup(unsigned char sha[SHA_LEN]) {
    return verify_spl_copy(BOOT_STOCK, sha);
}

/* Never accept a replacement SPL from the card. Only the exact original
 * full mtd0 is a rescue copy, including when a backup already existed. */
static const char *prepare(int fd, enum boot_image expected) {
    const char *err = expected == BOOT_STOCK ? save_spl(BOOT_BACKUP) : NULL;
    if (err) return err;
    struct image stock;
    err = open_spl_copy(&stock, BOOT_STOCK);
    if (err) return err;
    enum boot_image live;
    err = read_boot(fd, &live);
    if (!err && live != expected) err = "SPL changed since approval";
    if (!err && expected == BOOT_CUSTOM) err = image_read_block(&stock, 0, boot);
    if (close(stock.fd) && !err) err = "Cannot close SPL backup";
    if (err) return err;
    if (expected == BOOT_STOCK) {
        memcpy(boot + 0x2940, custom_spl_patch, sizeof custom_spl_patch);
        boot[9] = crc7(0x800, 0x40e4);
        boot[15] = crc7(0, 15);
    }
    return NULL;
}

/* The ROM consumes physical addresses, not mtdblock_bbt_ro's compacted
 * stream. Verify every physical block including the table and untouched
 * tail in fresh storage, then require the independent full-image pin. */
static const char *verify_boot(int fd, enum boot_image target) {
    static unsigned char block[BLOCK_SIZE_BYTES];
    const char *err = NULL;
    unsigned verified = 0;
    hash_ctx *hash = hash_begin();
    if (!hash) return "Cannot verify SPL hash";
    for (unsigned pos = 0; pos < sizeof boot; pos += BLOCK_SIZE_BYTES) {
        if (!good_block(fd, pos) || pread(fd, block, sizeof block, pos) != sizeof block ||
            !clean_ecc(fd) || hash_update(hash, block, sizeof block)) {
            err = "SPL readback failed";
            break;
        }
        if (memcmp(boot + pos, block, sizeof block)) {
            unsigned char sha[SHA_LEN];
            char expected[65], actual[65];
            if (!hash_block(boot + pos, sizeof block, sha)) {
                sha_text(sha, expected);
                if (!hash_block(block, sizeof block, sha)) {
                    sha_text(sha, actual);
                    fprintf(stderr, "Mismatch mtd0: physical=%u expected_sha256=%s raw_sha256=%s\n",
                            verified, expected, actual);
                }
            }
            err = "SPL block mismatch";
            break;
        }
        ++verified;
    }
    unsigned char digest[SHA_LEN];
    if (hash_end(hash, digest) && !err) err = "Cannot hash SPL readback";
    if (!err) {
        char actual[65];
        sha_text(digest, actual);
        fprintf(stderr, "Verify mtd0: physical_sha256=%s\n", actual);
        if (strcmp(actual, target == BOOT_CUSTOM ? CUSTOM_BOOT_SHA : STOCK_BOOT_SHA))
            err = "SPL digest mismatch";
    }
    for (unsigned pos = 0; !err && pos < sizeof boot; pos += BLOCK_SIZE_BYTES)
        if (!good_block(fd, pos)) err = "SPL block map changed";
    if (!err && !clean_ecc(fd)) err = "SPL ECC check failed";
    fprintf(stderr, "NAND mtd0: raw_verified=%u erase_attempts=1 retries=0 result=%s\n",
            verified, err ? err : "verified");
    return err;
}

static const char *program(int fd, enum boot_image target) {
    struct erase_info_user erase = {.start = 0, .length = BLOCK_SIZE_BYTES};
    if (ioctl(fd, MEMERASE, &erase)) return "SPL erase failed - do not reboot";
    if (!good_block(fd, 0)) return "Bad SPL block - do not reboot";
    for (unsigned pos = 0; pos < BLOCK_SIZE_BYTES; pos += PAGE_BYTES) {
        unsigned i = 0;
        while (i < PAGE_BYTES && boot[pos + i] == 0xff) ++i;
        if (i == PAGE_BYTES) continue;
        if (pwrite(fd, boot + pos, PAGE_BYTES, pos) != PAGE_BYTES)
            return "SPL write failed - do not reboot";
    }
    return verify_boot(fd, target);
}

const char *spl_apply(enum boot_image expected) {
    if (expected != BOOT_STOCK && expected != BOOT_CUSTOM) return "No approved SPL action";
    enum boot_image live, target = expected == BOOT_STOCK ? BOOT_CUSTOM : BOOT_STOCK;
    int fd = -1;
    const char *err = open_boot(&fd, 1, &live);
    if (!err && live != expected) err = "SPL changed since approval";
    if (!err) err = check_power();
    if (!err) err = prepare(fd, expected);
    if (!err && identity() != target) err = "Unexpected SPL candidate";
    if (!err && install_state() != NO_REQUEST) err = "OS installation pending";
    if (!err) err = check_power();
    if (!err && (!good_block(fd, 0) || !clean_ecc(fd))) err = "Cannot confirm clean SPL block";
    if (!err) {
        int guard = open(ERASE_GUARD, O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_WRONLY, 0600);
        if (guard < 0 || close(guard)) err = "Cannot guard SPL erase";
    }
    if (!err) {
        fprintf(stderr, "Flash mtd0: physical=0 bytes=%u expected_sha256=%s\n",
                BLOCK_SIZE_BYTES, target == BOOT_CUSTOM ? CUSTOM_BOOT_SHA : STOCK_BOOT_SHA);
        fsync(STDERR_FILENO);
        err = program(fd, target);
    }
    if (fd >= 0 && close(fd) && !err) err = "SPL close failed - do not reboot";
    if (!err && unlink(ERASE_GUARD)) err = "SPL guard stuck - do not reboot";
    return err;
}
