/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Rescue indices are NOT physical NAND addresses. The first 264 blocks
 * cover only kernel2 and rootfs2. MainOS is a read-only identity anchor. */
#define KERNEL_START (0x08a00000u / BLOCK)
#define PAIR_COUNT (OTA_BLOCK - KERNEL_START)
#define BOOT_INDEX PAIR_COUNT
#define MAIN_INDEX (BOOT_INDEX + 16u)
#define MAIN_START (0x00200000u / BLOCK)
#define MAIN_COUNT (0x00800000u / BLOCK)
_Static_assert(PAIR_COUNT == 264 && ROOT_START == KERNEL_START + 64, "Recovery slots");
_Static_assert(MAIN_START == 16 && MAIN_COUNT == 64 && READ_BATCH == 8, "rescue batches");

#ifdef READ_RESCUE
#define RESCUE_CMD 0x52534352u
static int rescue_read(const struct chip *chip, u32 index) {
    if (index % READ_BATCH || index >= MAIN_INDEX + MAIN_COUNT) return BAD_REQUEST;
    u32 block = index < PAIR_COUNT ? KERNEL_START + index : index - BOOT_INDEX;
    int err = read_blocks(chip, block, READ_BATCH, READBACK);
    if (!err && M->pb && index >= BOOT_INDEX) return index < MAIN_INDEX ? BOOT_ECC : RESCUE_MAIN;
    return err;
}
#else
#define RESCUE_CMD 0x52534357u
static int erased(const u32 *data, u32 words) {
    while (words--) if (*data++ != 0xffffffffu) return 0;
    return 1;
}

static int rescue_write(const struct chip *chip, u32 index, u32 protection) {
    if (index > BOOT_INDEX || index != APPROVAL->index || ~index != APPROVAL->inverse)
        return BAD_REQUEST;
    if (M->flag != APPROVAL->flag) return CHANGED;
    if (same(APPROVAL->before, APPROVAL->after, 32) || !matches(INCOMING, APPROVAL->after))
        return RECOVERY_DATA;
    int boot = index == BOOT_INDEX;
    if (boot && chip->id == DISC_KERNEL_ONLY_ID) return CHIP;
    if (boot && (!same(APPROVAL->after, stock_block, 32) ||
                 !same(APPROVAL->before, APPROVAL->boot, 32))) return RESCUE_BOOT;
    if (boot && (M->held != PLAY || M->bouncing)) return BUTTON;

    /* Bind every erase to the preflighted physical block zero. The host
     * validates a torn SPL against the two known page streams and hashes
     * the complete MainOS uImage. Recheck its first block on the player. */
    int err = read_boot(chip, BOOT_DATA, boot ? BOOT_BLOCKS : 1);
    if (err) return err;
    if (!matches(BOOT_DATA, APPROVAL->boot)) return RESCUE_BOOT;
    if (boot && !erased(BOOT_DATA + BLOCK / 4, (BOOT_BLOCKS - 1) * (BLOCK / 4)))
        return RESCUE_BOOT;
    if (!same(APPROVAL->boot, stock_block, 32) && !same(APPROVAL->boot, custom_block, 32)) {
        /* An interrupted approved program ends before the layout page.
         * Never substitute an alternative partition table. */
        if (!erased(BOOT_DATA + 0x5800 / 4, (BLOCK - 0x5800) / 4)) return LAYOUT;
        err = read_blocks(chip, MAIN_START, 1, SNAPSHOT);
        if (err) return err;
        if (M->pb || SNAPSHOT[0] != 0x56190527u || !matches(SNAPSHOT, APPROVAL->main_prefix))
            return RESCUE_MAIN;
    }
    if (boot) {
        sample();
        if (M->held != PLAY || M->bouncing) return BUTTON;
        return write_verified(chip, 0, protection);
    }
    u32 block = KERNEL_START + index;
    err = read_blocks(chip, block, 1, READBACK);
    if (err) return err;
    if (!matches(READBACK, APPROVAL->before)) return RECOVERY_CHANGED;
    return write_verified(chip, block, protection);
}
#endif

static int rescue_io(const struct chip *chip, u32 protection) {
#ifdef READ_RESCUE
    /* Only the first read-only boot batch may discover the chip. This
     * cannot use INSPECT: a torn boot block can lack its layout page. */
    if (M->expected_id != chip->id && (M->expected_id || M->expected != BOOT_INDEX))
        return BAD_REQUEST;
#else
    if (M->expected_id != chip->id) return BAD_REQUEST;
#endif
    if (!(protection & A0_PROTECT)) return UNPROTECTED;
    int err = read_blocks(chip, OTA_BLOCK, 1, SNAPSHOT);
    if (err) return err;
    if (M->pb) return ECC;
    /* Even pending Recovery must be the exact full record, not a prefix.
     * Preserve it, and never expose the selector to the erase primitive. */
    if (exact_record(MAIN)) M->flag = MAIN;
    else if (exact_record(BACKUP)) M->flag = BACKUP;
    else if (exact_record(RECOVERY)) M->flag = RECOVERY;
    else return RECORD;
#ifdef READ_RESCUE
    return rescue_read(chip, M->expected);
#else
    return rescue_write(chip, M->expected, protection);
#endif
}
