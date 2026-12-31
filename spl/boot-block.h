/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Physical mtd0 operations on identified DISC NAND. No relocation,
 * bad-block skipping or host-supplied offsets. */
#define BOOT_DATA ((u32 *)0xa0400000u)
#define BOOT_BLOCKS 16u
#define WORDS_PER_PAGE (NAND_PAGE / 4)
_Static_assert(BOOT_BLOCKS * BLOCK == 0x200000, "mtd0 extent");

#ifndef WRITE_RESCUE
/* Require clean pages, not merely correctable ones. Check the first
 * two spare markers in every block, using the same plane as the data. */
static int read_boot(const struct chip *chip, u32 *dst, u32 blocks) {
    for (u32 page = 0; page < blocks * PAGES; ++page) {
        u32 status, marker;
        if (nand_page_read(page, &status) || (status & ST_OIP)) return IO;
        if (ecc_code(chip, status)) return BOOT_ECC;
        u32 col = plane(chip, page / PAGES);
        if (page % PAGES < 2) {
            if (nand_read_cache(col | NAND_PAGE, &marker, 4)) return IO;
            if ((marker & 255) != 255) return BAD_BLOCK;
        }
        if (nand_read_cache(col, dst + page * WORDS_PER_PAGE, NAND_PAGE)) return IO;
    }
    return OK;
}

#endif

#if defined(INSTALL_CUSTOM_SPL) || defined(WRITE_RESCUE)
#include "sha256.h"
#include "boot-identities.h"

static const struct boot_pin *boot_identity(const u8 *digest) {
    for (unsigned i = 0; i < sizeof pins / sizeof *pins; ++i) {
        if (same(digest, pins[i].stock, 32)) return &pins[i];
#ifdef WRITE_RESCUE
        if (same(digest, pins[i].custom, 32)) return &pins[i];
#endif
    }
    return 0;
}
#endif

#ifdef INSTALL_CUSTOM_SPL
extern const u8 selector[0xcc]; /* custom-spl-patch.S, never the USB diagnostic */
/* The matching host backup pins the release, even if another supported
 * stock image appears between inspection and the final button hold. */
#define APPROVED_STOCK ((const u8 *)(M + 1))

static int block_matches(const u32 *data, const u8 *expected) {
    struct sha256 ctx;
    u8 digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, data, BLOCK);
    sha256_final(&ctx, digest);
    return same(digest, expected, sizeof digest);
}

static int program_boot(u32 protection) {
    u32 value, status;
    if (nand_set_feature(FEAT_PROTECT, protection & ~A0_PROTECT) ||
        nand_get_feature(FEAT_PROTECT, &value) || value != (protection & ~A0_PROTECT) ||
        nand_get_feature(FEAT_CONFIG, &value) || !(value & CFG_ECC_EN)) return UNLOCK;
    M->erase_attempted = 1;
    if (nand_erase(0, &status) || (status & ST_EFAIL)) return ERASE;
    for (u32 page = 0; page < PAGES; ++page) {
        const u32 *p = BOOT_DATA + page * WORDS_PER_PAGE;
        u32 i = 0;
        while (i < WORDS_PER_PAGE && p[i] == 0xffffffffu) ++i;
        if (i == WORDS_PER_PAGE) continue;
        if (nand_program(page, 0, p, &status) || (status & ST_PFAIL)) return PROGRAM;
    }
    return OK;
}

static int install_custom_spl(const struct chip *chip, u32 protection) {
    if (M->flag == RECOVERY) return PENDING;
    if (M->expected_id != M->id || M->expected != M->flag) return CHANGED;
    if (!(protection & A0_PROTECT)) return UNPROTECTED;
    int err = read_boot(chip, BOOT_DATA, BOOT_BLOCKS);
    if (err) return err;
    const struct boot_pin *pin = boot_identity(APPROVED_STOCK);
    if (!pin || !block_matches(BOOT_DATA, pin->stock)) return BOOT_CHANGED;
    if (!(chip->spl_mask & pin->mask)) return CHIP;
    for (u32 i = BLOCK / 4; i < BOOT_BLOCKS * BLOCK / 4; ++i)
        if (BOOT_DATA[i] != 0xffffffffu) return BOOT_CHANGED;

    /* The selector is identical; X2000 table 40-4 covers different extents. */
    const u8 *custom = pin->custom;
    u8 *image = (u8 *)BOOT_DATA;
    for (unsigned i = 0; i < sizeof selector; ++i) image[0x2940 + i] = selector[i];
    image[9] = pin->code_crc;
    image[15] = pin->head_crc;
    __asm__ volatile("sync" ::: "memory");
    if (!block_matches(BOOT_DATA, custom)) return BOOT_CANDIDATE;
    sample();
    if (M->held != PLAY || M->bouncing) return BUTTON;

    err = program_boot(protection);
    u32 check;
    if (nand_set_feature(FEAT_PROTECT, protection) ||
        nand_get_feature(FEAT_PROTECT, &check) || check != protection) return RELOCK;
    if (err) return err;
    /* Fresh physical read into a different buffer. The host then replaces
     * this writer with the read-only binary and checks all 16 blocks. */
    err = read_boot(chip, SNAPSHOT, 1);
    if (err) return err;
    return block_matches(SNAPSHOT, custom) ? OK : VERIFY;
}
#endif
