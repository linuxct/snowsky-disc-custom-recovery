/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include "spl-read.h"
#include "nand-profile.h"
#include "boot-matrix.h"
#include "stock-id.h"
#include "actions.h"
#include "backup.h"
#include "device.h"
#include "custom-spl.h"

#define LEGACY_STOCK "stock-spl.bin"
#define ERASE_GUARD "/tmp/.disc-spl-unsafe"

_Static_assert(sizeof custom_spl_patch == 0x2a0c - 0x2940, "DISC selector");
static unsigned char boot[SPL_BYTES];
static unsigned char boot_sha[SHA_LEN];
static unsigned char block[BLOCK_SIZE_BYTES];

/* Never infer a unique chip from geometry after the probe log rotates.
 * Permit an SPL only if it supports every possible matching device. */
static const char *check_nand_profile(unsigned spare, unsigned *support) {
    static const unsigned char masks[] = {
#define NAND(id, oob, ecc, bits, bad, addr, planes) DISC_SPL_MASK(id),
#include "nand_profiles.h"
#undef NAND
    };
    _Static_assert(sizeof masks == DISC_PROFILE_COUNT, "Missing NAND support mask");
    struct disc_nand profile;
    const char *err = disc_nand_probe(spare, (char *)boot, sizeof boot, &profile);
    if (err) return err;
    *support = DISC_DEC | DISC_MAR | DISC_JUL;
    for (unsigned i = 0; i < DISC_PROFILE_COUNT; ++i)
        if (disc_nand_matches(&profile, &disc_profiles[i])) *support &= masks[i];
    return NULL;
}

static const char *open_node(int *fd, int write_access, unsigned *spare) {
    if (!layout_matches()) return "Unexpected NAND partitions";
    *fd = open("/dev/mtd0", (write_access ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (*fd < 0) return "Cannot open boot device";
    return boot_node(*fd, spare);
}

/* Linux is already running on this SPL. Filesystem writes require the DISC
 * layout, bound SFC driver and kernel coverage, not a replaceable SPL. */
const char *image_nand_check(int recovery) {
    int fd = -1;
    unsigned spare;
    struct disc_nand profile;
    const char *err = open_node(&fd, 0, &spare);
    if (fd >= 0) close(fd);
    if (!err) err = disc_nand_probe(spare, (char *)boot, sizeof boot, &profile);
    return err ? err : disc_kernel_check(&profile, recovery ? RECOVERY_NAND_IDS : MAIN_NAND_IDS);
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

static enum boot_image pinned(const unsigned char digest[SHA_LEN]) {
    char hex[65];
    sha_text(digest, hex);
    for (unsigned i = 1; i < sizeof spl_pins / sizeof *spl_pins; ++i)
        if (!strcmp(hex, spl_pins[i].sha)) return i;
    return BOOT_UNKNOWN;
}

/* A clean, hashed snapshot can be exported even without a matching pin.
 * A failed hash is never a snapshot, even if boot_sha still holds an old one. */
static const char *identify(enum boot_image *image) {
    *image = BOOT_UNKNOWN;
    if (hash_block(boot, sizeof boot, boot_sha)) return "Cannot hash SPL";
    enum boot_image match = pinned(boot_sha);
    if (match != BOOT_UNKNOWN && (boot[9] != crc7(0x800, spl_pins[match].end) ||
        boot[14] != crc7(0x100, 0x200) || boot[15] != crc7(0, 15))) return "Damaged SPL header";
    *image = match;
    return NULL;
}

static const char *read_boot(int fd, enum boot_image *installed) {
    const char *err = read_physical_boot(fd, boot);
    return err ? err : identify(installed);
}

/* The guard outlives a worker killed during erase, program or verification.
 * Never clear it on an error, nor blindly retry a failed write. */
int spl_unsafe(void) {
    struct stat st;
    return !lstat(ERASE_GUARD, &st) || errno != ENOENT;
}

static const char *open_boot(int *fd, int write_access, enum boot_image *installed,
                             unsigned *support) {
    *installed = BOOT_UNKNOWN;
    if (spl_unsafe()) return "SPL unsafe - do not reboot";
    if (install_state() != NO_REQUEST) return "OS installation pending";
    unsigned spare;
    const char *err = open_node(fd, write_access, &spare);
    if (!err) err = check_nand_profile(spare, support);
    return err ? err : read_boot(*fd, installed);
}

static const char *read_installed(enum boot_image *installed, unsigned *support) {
    int fd = -1;
    const char *err = open_boot(&fd, 0, installed, support);
    if (fd >= 0) close(fd);
    return err;
}

const char *spl_review(enum boot_image *installed) {
    unsigned support;
    const char *err = read_installed(installed, &support);
    if (!err && *installed == BOOT_UNKNOWN) return "Unknown SPL or damaged boot data";
    return err;
}

static const char *write_spl(int fd, void *ctx) {
    return write(fd, ctx, sizeof boot) == sizeof boot ? NULL : "Cannot save SPL backup";
}

static const char *save_spl(void) {
    return backup_save(BACKUP_SPL, ".bin", sizeof boot, boot_sha, write_spl, boot, NULL);
}

const char *spl_backup(enum boot_image *installed, unsigned char sha[SHA_LEN]) {
    *installed = BOOT_UNKNOWN;
    int fd = -1;
    unsigned spare;
    const char *err = check_power();
    if (!err && spl_unsafe()) err = "SPL unsafe - do not reboot";
    if (!err && install_state() != NO_REQUEST) err = "OS installation pending";
    if (!err) err = open_node(&fd, 0, &spare);
    if (!err) err = read_boot(fd, installed);
    if (fd >= 0 && close(fd) && !err) err = "Cannot close boot device";
    if (!err) err = save_spl();
    if (!err) memcpy(sha, boot_sha, SHA_LEN);
    return err;
}

static enum boot_image copy_identity(const struct image *img) {
    if (img->size != sizeof boot || img->file_size != sizeof boot) return BOOT_UNKNOWN;
    return pinned(img->sha);
}

static const char *open_stock(struct image *stock, enum boot_image installed, char relative[BACKUP_PATH]) {
    if (!boot_custom(installed)) return "No custom SPL installed";
    enum boot_image target = spl_pins[installed].partner;
    if (backup_find(BACKUP_SPL, ".bin", spl_pins[target].sha, relative))
        strcpy(relative, LEGACY_STOCK);
    if (backup_open(stock, BACKUP_SPL, relative)) return "Need matching stock SPL backup";
    if (copy_identity(stock) == target) return NULL;
    close(stock->fd);
    return "Wrong stock SPL backup";
}

const char *spl_review_backup(enum boot_image installed, unsigned char sha[SHA_LEN], char relative[BACKUP_PATH]) {
    struct image stock;
    const char *err = open_stock(&stock, installed, relative);
    if (err) return err;
    memcpy(sha, stock.sha, SHA_LEN);
    return close(stock.fd) ? "Cannot close SPL backup" : NULL;
}

/* Both inputs are independently pinned. An incompatible source can only
 * be repaired with a newer, supported factory image, never a custom one. */
static const char *transition(enum boot_image live, enum boot_image target, unsigned support) {
    if (live == BOOT_UNKNOWN || target == BOOT_UNKNOWN) return "Unknown SPL or damaged boot data";
    if (live == target)
        return boot_stock(target) ? "Stock SPL already installed" : "Custom SPL already installed";
    unsigned from = spl_pins[live].revision, to = spl_pins[target].revision;
    if (to < from) return "Cannot downgrade the SPL";
    if (!(support & to)) return "SPL not verified for NAND";
    if (!(support & from) && !boot_stock(target)) return "Need compatible stock SPL";
    return NULL;
}

const char *spl_check_copy(const struct image *img, enum boot_image *installed, enum boot_image *target) {
    *installed = BOOT_UNKNOWN;
    *target = copy_identity(img);
    if (*target == BOOT_UNKNOWN) return "Unrecognized SPL backup";
    unsigned support;
    const char *err = read_installed(installed, &support);
    return err ? err : transition(*installed, *target, support);
}

/* Recheck every approved block against the open file. Only block zero can
 * change: the untouched physical tail must already match the backup. */
static const char *load_spl(const struct image *img) {
    const char *err = image_read_block(img, 0, boot);
    for (unsigned i = 1; !err && i < sizeof boot / BLOCK_SIZE_BYTES; ++i) {
        err = image_read_block(img, i, block);
        if (!err && memcmp(boot + i * BLOCK_SIZE_BYTES, block, sizeof block))
            err = "SPL backup tail mismatch";
    }
    return err;
}

static const char *prepare(int fd, enum boot_image expected, const struct image *img) {
    struct image stock;
    const char *err;
    if (boot_stock(expected)) {
        /* Also require a fresh, read-back verified rescue copy when installing
         * a pinned custom backup rather than the built-in selector. */
        err = save_spl();
        if (err) return err;
    } else if (!img) {
        char relative[BACKUP_PATH];
        err = open_stock(&stock, expected, relative);
        if (err) return err;
        img = &stock;
    }
    enum boot_image live;
    err = read_boot(fd, &live);
    if (!err && live != expected) err = "SPL changed since approval";
    if (!err && img) err = load_spl(img);
    if (img == &stock && close(stock.fd) && !err) err = "Cannot close SPL backup";
    if (err) return err;
    if (!img) {
        memcpy(boot + 0x2940, custom_spl_patch, sizeof custom_spl_patch);
        boot[9] = crc7(0x800, spl_pins[expected].end);
        boot[15] = crc7(0, 15);
    }
    return NULL;
}

/* The ROM consumes physical addresses, not mtdblock_bbt_ro's compacted
 * stream. Verify every physical block including the table and untouched
 * tail in fresh storage, then require the independent full-image pin. */
static const char *verify_boot(int fd, enum boot_image target) {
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
        if (strcmp(actual, spl_pins[target].sha))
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

static const char *change_spl(enum boot_image expected, enum boot_image target, const struct image *img) {
    enum boot_image live;
    unsigned support;
    int fd = -1;
    const char *err = open_boot(&fd, 1, &live, &support);
    if (!err) err = transition(live, target, support);
    if (!err && live != expected) err = "SPL changed since approval";
    if (!err) err = check_power();
    if (!err) err = prepare(fd, live, img);
    enum boot_image candidate;
    if (!err) err = identify(&candidate);
    if (!err && candidate != target) err = "Unexpected SPL candidate";
    if (!err && install_state() != NO_REQUEST) err = "OS installation pending";
    if (!err) err = check_power();
    if (!err && (!good_block(fd, 0) || !clean_ecc(fd))) err = "Cannot confirm clean SPL block";
    if (!err) {
        int guard = open(ERASE_GUARD, O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_WRONLY, 0600);
        if (guard < 0 || close(guard)) err = "Cannot guard SPL erase";
    }
    if (!err) {
        fprintf(stderr, "Flash mtd0: physical=0 bytes=%u expected_sha256=%s\n",
                BLOCK_SIZE_BYTES, spl_pins[target].sha);
        fsync(STDERR_FILENO);
        err = program(fd, target);
    }
    if (fd >= 0 && close(fd) && !err) err = "SPL close failed - do not reboot";
    if (!err && unlink(ERASE_GUARD)) err = "SPL guard stuck - do not reboot";
    return err;
}

const char *spl_apply(enum boot_image expected) {
    if (!boot_stock(expected) && !boot_custom(expected)) return "No approved SPL action";
    return change_spl(expected, spl_pins[expected].partner, NULL);
}

const char *spl_restore(const struct image *img, enum boot_image expected) {
    enum boot_image target = copy_identity(img);
    return target == BOOT_UNKNOWN ? "Unrecognized SPL backup" : change_spl(expected, target, img);
}
