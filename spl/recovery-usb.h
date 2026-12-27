/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Fixed USB service windows. Only the rescue reader can enumerate gaps;
 * every physical write still requires good markers at its own address. */
#define ROOT_START (0x09200000u / BLOCK)
#define ROOT_COUNT (0x01900000u / BLOCK)
#define READ_BATCH 8u
#define READBACK ((u32 *)0xa0400000u)
#define INCOMING ((const u32 *)0xa0600000u)
_Static_assert(ROOT_START + ROOT_COUNT == OTA_BLOCK, "Recovery boundary");
_Static_assert(ROOT_COUNT % READ_BATCH == 0 && READ_BATCH * BLOCK <= 0x200000, "read staging");

#ifdef RESCUE
/* FiiO and discfw use byte 0 of page 0's spare area with ECC enabled.
 * A factory-bad block can have unreadable data. Confirm the marker itself
 * twice before interpreting any data ECC, never infer a gap from C0. */
static int rescue_marker(const struct chip *chip, u32 page, u32 status[2]) {
    u32 col = plane(chip, page / PAGES) | NAND_PAGE;
    u32 marker[2];
    for (unsigned i = 0; i < 2; ++i) {
        if (nand_page_read(page, &status[i]) || (status[i] & ST_OIP) ||
            nand_read_cache(col, &marker[i], 4)) return IO;
    }
    if ((marker[0] ^ marker[1]) & 255) return MARKER;
    return (marker[0] & 255) == 255 ? OK : BAD_BLOCK;
}

static int rescue_bad(const struct chip *chip, u32 block) {
    u32 status[2];
    return rescue_marker(chip, block * PAGES, status);
}
#endif

static int read_blocks(const struct chip *chip, u32 block, u32 count, u32 *dst) {
    M->pb = M->pe = 0;
    for (u32 p = 0; p < count * PAGES; ++p) {
        u32 page = block * PAGES + p, col = plane(chip, page / PAGES);
        u32 status[2], loads = 1;
#ifdef RESCUE
        /* Page 1 is an additional write guard, not a second BBT rule. */
        if (p % PAGES < 2) {
            int err = rescue_marker(chip, page, status);
            if (err) return err;
            loads = 2;
        } else
#endif
        {
            if (nand_page_read(page, status) || (status[0] & ST_OIP)) return IO;
#ifndef RESCUE
            if (p % PAGES < 2) {
                u32 marker;
                if (nand_read_cache(col | NAND_PAGE, &marker, 4)) return IO;
                if ((marker & 255) != 255) return BAD_BLOCK;
            }
#endif
        }
        /* The correction count can change between loads. Check each code
         * against the chip profile and count the affected page only once. */
        u32 corrected = 0;
        for (u32 i = 0; i < loads; ++i) {
            u32 ecc = ecc_code(chip, status[i]);
            if ((chip->ecc_bad >> ecc) & 1u) {
#ifndef RESCUE
                page -= ROOT_START * PAGES;
#endif
                M->bouncing = page * 256 + (status[i] & 255);
                return RECOVERY_ECC;
            }
            corrected |= ecc;
        }
        if (corrected) {
            M->pb |= 1u << (p / PAGES);
            ++M->pe;
        }
        if (nand_read_cache(col, dst + p * (NAND_PAGE / 4), NAND_PAGE)) return IO;
    }
    return OK;
}

#ifdef READ_RECOVERY
#define RECOVERY_CMD 0x52454352u
static int recovery_io(const struct chip *chip, u32 protection) {
    (void)protection;
    u32 start = M->expected;
    if (start > ROOT_COUNT - READ_BATCH || start % READ_BATCH || M->expected_id != M->id)
        return BAD_REQUEST;
    return read_blocks(chip, ROOT_START + start, READ_BATCH, READBACK);
}
#elif defined(WRITE_RECOVERY) || defined(WRITE_RESCUE)
#include "sha256.h"
#define RECOVERY_CMD 0x52454357u
/* Immediately after the ROM mailbox. Both hashes and the redundant index
 * are checked before lifting protection, independently of USB readback. */
struct approval {
    u32 index, inverse, flag;
    u8 before[32], after[32];
#ifdef WRITE_RESCUE
    u8 boot[32], kernel_prefix[32];
    u32 identity_slot;
#endif
};
#define APPROVAL ((const struct approval *)0xb2401040u)
#ifdef WRITE_RESCUE
_Static_assert(sizeof(struct approval) == 144, "rescue host approval layout");
#endif

static int matches(const u32 *data, const u8 *expected) {
    struct sha256 ctx;
    u8 digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, data, BLOCK);
    sha256_final(&ctx, digest);
    return same(digest, expected, sizeof digest);
}

static int replace_block(const struct chip *chip, u32 block, u32 protection) {
    u32 value, status;
    if (nand_set_feature(FEAT_PROTECT, protection & ~A0_PROTECT) ||
        nand_get_feature(FEAT_PROTECT, &value) || value != (protection & ~A0_PROTECT) ||
        nand_get_feature(FEAT_CONFIG, &value) || !(value & CFG_ECC_EN)) return UNLOCK;
    M->erase_attempted = 1;
    if (nand_erase(block, &status) || (status & ST_OIP)) return IO;
    if (status & ST_EFAIL) return ERASE;
#ifdef WRITE_RESCUE
    if (block) {
        int err = rescue_bad(chip, block);
        if (err) return err;
    }
#endif
    for (u32 page = 0; page < PAGES; ++page) {
        const u32 *data = INCOMING + page * (NAND_PAGE / 4);
        u32 n = 0;
        while (n < NAND_PAGE / 4 && data[n] == 0xffffffffu) ++n;
        if (n == NAND_PAGE / 4) continue;
        if (nand_program(block * PAGES + page, plane(chip, block), data, &status) ||
            (status & ST_OIP)) return IO;
        if (status & ST_PFAIL) return PROGRAM;
    }
    return OK;
}

static int write_verified(const struct chip *chip, u32 block, u32 protection) {
    int err = replace_block(chip, block, protection);
    u32 check;
    if (nand_set_feature(FEAT_PROTECT, protection) || nand_get_feature(FEAT_PROTECT, &check) ||
        check != protection) return RELOCK;
    if (err) return err;
    err = read_blocks(chip, block, 1, READBACK);
    if (err) return err;
    if (!block && M->pb) return BOOT_ECC;
    if (!matches(READBACK, APPROVAL->after)) return VERIFY;
    if (!M->pb) return OK;
    /* A corrected read is not a failed read. Require two independent,
     * digest-matching page loads before advancing. */
    u32 corrected = M->pe;
    err = read_blocks(chip, block, 1, READBACK);
    if (err) return err;
    M->pe += corrected;
    return matches(READBACK, APPROVAL->after) ? OK : VERIFY;
}

#ifdef WRITE_RECOVERY
static int recovery_io(const struct chip *chip, u32 protection) {
    u32 index = M->expected;
    if (index >= ROOT_COUNT || index != APPROVAL->index || ~index != APPROVAL->inverse ||
        M->expected_id != M->id) return BAD_REQUEST;
    if (M->flag != MAIN && M->flag != BACKUP) return PENDING;
    if (M->flag != APPROVAL->flag) return CHANGED;
    if (!(protection & A0_PROTECT)) return UNPROTECTED;
    u32 block = ROOT_START + index;
    int err = read_blocks(chip, block, 1, READBACK);
    if (err) return err;
    if (!matches(READBACK, APPROVAL->before)) return RECOVERY_CHANGED;
    if (!matches(INCOMING, APPROVAL->after) || (!M->pb && same(APPROVAL->before, APPROVAL->after, 32)))
        return RECOVERY_DATA;
    return write_verified(chip, block, protection);
}
#endif
#endif
