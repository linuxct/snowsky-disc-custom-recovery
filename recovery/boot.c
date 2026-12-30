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
#include "backup.h"
#include "device.h"
#include "custom-spl.h"

#define LEGACY_STOCK "stock-spl.bin"
#define ERASE_GUARD "/tmp/.disc-spl-unsafe"
#define PAGE_BYTES 2048u
#define MIB (1024u * 1024u)

_Static_assert(BLOCK_SIZE_BYTES == 64 * PAGE_BYTES, "DISC eraseblock");
_Static_assert(sizeof custom_spl_patch == 0x2a0c - 0x2940, "DISC selector");
static unsigned char boot[2 * MIB];
static unsigned char boot_sha[SHA_LEN];
static unsigned char block[BLOCK_SIZE_BYTES];

/* Linux uses the bound driver's SFC operations, never raw chip commands.
 * The driver publishes ecc_max - 1 as the partition's ECC strength. */
static const struct { uint16_t id; uint8_t spare, strength; } profiles[] = {
#define NAND(id, oob, ecc, bits, bad, addr, planes) {id, oob, ecc - 1},
#include "../spl/nand_profiles.h"
#undef NAND
};
#define PROFILE_COUNT (sizeof profiles / sizeof *profiles)
#define PROBE_PREFIX "Found Supported device, id_manufactory"

static unsigned probe_id(const char *text) {
    char expected[96];
    for (unsigned i = 0; i < PROFILE_COUNT; ++i) {
        unsigned id = profiles[i].id;
        snprintf(expected, sizeof expected, PROBE_PREFIX " = 0x%02x, id_device = 0x%02x",
                 id >> 8, id & 255);
        if (!strcmp(text, expected)) return id;
    }
    return 0;
}

enum nand_support { BOTH_REVISIONS, JULY_ONLY, POSSIBLY_JULY_ONLY };

static const char *check_nand_profile(unsigned spare, enum nand_support *support) {
    enum { READ_ALL = 3 };
    char *log = (char *)boot;
    int n = klogctl(READ_ALL, log, sizeof boot - 1);
    unsigned id = 0;
    if (n > 0) {
        /* Resume can repeat the probe. Never let a malformed, conflicting
         * or unknown ID fall through to the missing-log path. */
        for (int i = 0; i < n; ++i) if (!log[i]) log[i] = '?';
        log[n] = 0;
        char *line;
        while ((line = strsep(&log, "\n"))) {
            char *text = strstr(line, PROBE_PREFIX);
            if (!text) continue;
            unsigned found = probe_id(text);
            if (strncmp(line, "<6>", 3) || !log || !found || (id && found != id)) {
                fprintf(stderr, "SPL: conflicting NAND probe: %.96s\n", text);
                return "Unexpected NAND ID";
            }
            id = found;
        }
    }

    FILE *f = fopen("/sys/class/mtd/mtd0/ecc_strength", "re");
    if (!f) return "Cannot read NAND profile";
    int strength = fgetc(f);
    int ok = strength >= '0' && strength <= '9' && fgetc(f) == '\n' &&
             fgetc(f) == EOF && !ferror(f);
    if (fclose(f) || !ok) return "Cannot read NAND profile";
    strength -= '0';
    fprintf(stderr, "SPL: NAND probe=%04x spare=%u ECC strength=%d\n", id, spare, strength);

    /* With the probe rotated out, never infer an ID from geometry.
     * Carry the most restrictive matching profile into the write policy. */
    *support = BOTH_REVISIONS;
    int match = 0;
    for (unsigned i = 0; i < PROFILE_COUNT; ++i) {
        if ((id && profiles[i].id != id) || profiles[i].spare != spare ||
            profiles[i].strength != strength) continue;
        if (profiles[i].id == DISC_JULY_ONLY_ID)
            *support = id ? JULY_ONLY : POSSIBLY_JULY_ONLY;
        match = 1;
    }
    return match ? NULL : "Unexpected NAND profile";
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

static const char *boot_node(int fd, enum nand_support *support) {
    struct stat st;
    struct mtd_info_user m;
    if (fstat(fd, &st) || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(MTD_CHAR_MAJOR, 0) ||
        ioctl(fd, MEMGETINFO, &m) || m.type != MTD_NANDFLASH || m.flags != MTD_CAP_NANDFLASH ||
        m.size != sizeof boot || m.erasesize != BLOCK_SIZE_BYTES || m.writesize != PAGE_BYTES)
        return "Wrong or inaccessible boot device";
    return check_nand_profile(m.oobsize, support);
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
        unsigned char marker = 0;
        struct mtd_oob_buf64 oob = {.start = start + i * PAGE_BYTES,
            .length = 1, .usr_ptr = (uintptr_t)&marker};
        if (ioctl(fd, MEMREADOOB64, &oob) || oob.length != 1 || marker != 0xff)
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
    if (!clean_ecc(fd)) return "Cannot confirm clean SPL ECC";
    for (unsigned pos = 0; pos < sizeof boot; pos += BLOCK_SIZE_BYTES) {
        if (!good_block(fd, pos)) return "Bad or unreadable boot block";
        if (pread(fd, boot + pos, BLOCK_SIZE_BYTES, pos) != BLOCK_SIZE_BYTES)
            return "Cannot read boot partition";
    }
    if (!clean_ecc(fd)) return "SPL ECC check failed";
    return identify(installed);
}

/* The guard outlives a worker killed during erase, program or verification.
 * Never clear it on an error, nor blindly retry a failed write. */
int spl_unsafe(void) {
    struct stat st;
    return !lstat(ERASE_GUARD, &st) || errno != ENOENT;
}

static const char *open_boot(int *fd, int write_access, enum boot_image *installed,
                             enum nand_support *support) {
    *installed = BOOT_UNKNOWN;
    if (spl_unsafe()) return "SPL unsafe - do not reboot";
    if (install_state() != NO_REQUEST) return "OS installation pending";
    if (!layout_matches()) return "Unexpected NAND partitions";
    *fd = open("/dev/mtd0", (write_access ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW);
    if (*fd < 0) return "Cannot open boot device";
    const char *err = boot_node(*fd, support);
    return err ? err : read_boot(*fd, installed);
}

static const char *read_installed(enum boot_image *installed, enum nand_support *support) {
    int fd = -1;
    const char *err = open_boot(&fd, 0, installed, support);
    if (fd >= 0) close(fd);
    return err;
}

const char *spl_review(enum boot_image *installed) {
    enum nand_support support;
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
    enum nand_support support;
    const char *err = check_power();
    if (!err) err = read_installed(installed, &support);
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

/* Both inputs are independently pinned. E5B2 has no December READID
 * entry: the only repair from that combination is explicit July stock. */
static const char *transition(enum boot_image live, enum boot_image target, enum nand_support support) {
    if (live == BOOT_UNKNOWN || target == BOOT_UNKNOWN) return "Unknown SPL or damaged boot data";
    if (live == target)
        return boot_stock(target) ? "Stock SPL already installed" : "Custom SPL already installed";
    int from_dec = live == BOOT_DEC_STOCK || live == BOOT_DEC_CUSTOM;
    if (!from_dec && (target == BOOT_DEC_STOCK || target == BOOT_DEC_CUSTOM))
        return "Cannot downgrade the SPL";
    if (support != BOTH_REVISIONS && from_dec && target != BOOT_JUL_STOCK)
        return support == JULY_ONLY ? "Need July stock SPL for NAND" : "Need NAND ID - reboot Recovery";
    return NULL;
}

const char *spl_check_copy(const struct image *img, enum boot_image *installed, enum boot_image *target) {
    *installed = BOOT_UNKNOWN;
    *target = copy_identity(img);
    if (*target == BOOT_UNKNOWN) return "Unrecognized SPL backup";
    enum nand_support support;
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
    enum nand_support support;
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
