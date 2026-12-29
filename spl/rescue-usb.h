/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Rescue indices are NOT physical NAND addresses. Two disjoint writer
 * builds: Recovery + block zero, or MainOS only. Neither can erase OTA. */
#define KERNEL_START (0x08a00000u / BLOCK)
#define PAIR_COUNT (OTA_BLOCK - KERNEL_START)
#define BOOT_INDEX PAIR_COUNT
#define MAIN_INDEX (BOOT_INDEX + 16u)
#define MAIN_START (0x00200000u / BLOCK)
#define MAIN_COUNT (KERNEL_START - MAIN_START)
_Static_assert(PAIR_COUNT == 264 && ROOT_START == KERNEL_START + 64, "Recovery slots");
_Static_assert(MAIN_START == 16 && MAIN_COUNT == 1088 && READ_BATCH == 8, "rescue batches");

#ifdef READ_RESCUE
#define RESCUE_CMD 0x52534352u
#define RESCUE_SCAN 0x5253434du
#define RESCUE_REBOOT 0x52534342u

/* Cloner's VR_REBOOT (0x16) is a U-Boot gadget request, not a ROM
 * command. Use XBurst2's _machine_restart watchdog here, allowing
 * about two seconds instead of 4 ms for the ROM to return our ACK. */
static int rescue_reboot(void) {
    volatile u32 *clkgr = (volatile u32 *)0xb0000020u;
    volatile u32 *tcu = (volatile u32 *)0xb0002000u;
    *clkgr &= ~(1u << 18);           /* enable TCU */
    tcu[0x3c / 4] = 1u << 16;        /* TSCR: start watchdog clock */
    tcu[0x04 / 4] = 0;               /* TCER: stop before reprogramming */
    tcu[0x08 / 4] = 0;               /* TCNT */
    tcu[0x00 / 4] = 1024;            /* TDR */
    tcu[0x0c / 4] = (3u << 3) | 2u;  /* TCSR: RTC / 64 */
    tcu[0x04 / 4] = 1;
    __asm__ volatile("sync" ::: "memory");
    return (tcu[0x04 / 4] & 1) ? OK : REBOOT_FAILED;
}

/* One bit per physical block, LSB first. No data reads from bad blocks.
 * Neither the SPL nor the selector is a relocatable image. */
static int rescue_scan(const struct chip *chip, u32 index) {
    if (index != 0 && index != MAIN_INDEX) return BAD_REQUEST;
    u32 start = index ? MAIN_START : KERNEL_START;
    u32 count = index ? MAIN_COUNT : PAIR_COUNT;
    /* Keep the ROM transfer word-aligned, including the 33-byte Recovery map. */
    u8 *map = (u8 *)READBACK;
    READBACK[(count - 1) / 32] = 0;
    for (u32 i = 0; i < count; i += READ_BATCH) {
        u32 bad = 0;
        for (u32 j = 0; j < READ_BATCH; ++j) {
            int err = rescue_bad(chip, start + i + j);
            if (err == BAD_BLOCK) bad |= 1u << j;
            else if (err) return err;
        }
        map[i / READ_BATCH] = bad;
    }
    return OK;
}

static int rescue_read(const struct chip *chip, u32 request) {
    /* Bits 16..23 omit physical slots in this batch (bad or beyond EOF).
     * Return only the selected blocks, packed in ascending physical order. */
    u32 index = request & 0xffff, omit = request >> 16;
    if (index % READ_BATCH || index >= MAIN_INDEX + MAIN_COUNT || omit >= 255)
        return BAD_REQUEST;
    u32 block = index < PAIR_COUNT ? KERNEL_START + index : index - BOOT_INDEX;
    if (index >= BOOT_INDEX && index < MAIN_INDEX) {
        if (omit) return BAD_REQUEST;
        int err = read_blocks(chip, block, READ_BATCH, READBACK);
        return !err && M->pb ? BOOT_ECC : err;
    }
    u32 mask = 0, fixes = 0, n = 0;
    for (u32 i = 0; i < READ_BATCH; ++i) {
        if (omit & (1u << i)) continue;
        int err = read_blocks(chip, block + i, 1, READBACK + n * (BLOCK / 4));
        if (err) return err;
        mask |= M->pb << n++;
        fixes += M->pe;
    }
    M->pb = mask;
    M->pe = fixes;
    return OK;
}
#else
#define RESCUE_CMD 0x52534357u
static int erased(const u32 *data, u32 words) {
    while (words--) if (*data++ != 0xffffffffu) return 0;
    return 1;
}

static int interrupted_boot(const u8 *digest) {
    for (unsigned i = 0; i < sizeof interrupted / sizeof *interrupted; ++i)
        if (same(digest, interrupted[i], 32)) return 1;
    return 0;
}

static int rescue_write(const struct chip *chip, u32 index, u32 protection) {
#ifdef RESCUE_MAINOS
    if (index < MAIN_INDEX || index >= MAIN_INDEX + MAIN_COUNT) return BAD_REQUEST;
    u32 block = MAIN_START + (index - MAIN_INDEX);
#else
    if (index > BOOT_INDEX) return BAD_REQUEST;
    u32 block = KERNEL_START + index;
#endif
    if (index != APPROVAL->index || ~index != APPROVAL->inverse) return BAD_REQUEST;
    if (M->flag != APPROVAL->flag) return CHANGED;
    if (same(APPROVAL->before, APPROVAL->after, 32) || !matches(INCOMING, APPROVAL->after))
        return RECOVERY_DATA;
    int boot = index == BOOT_INDEX;
    /* Only July stock supports every probe ID, including E5B2. */
    if (boot && (!same(APPROVAL->after, jul_stock_block, 32) ||
                 !same(APPROVAL->before, APPROVAL->boot, 32))) return RESCUE_BOOT;

    /* Bind every erase to the preflighted physical block zero. For an
     * interrupted program the host verifies a complete known kernel.
     * Recheck its immutable first block before lifting protection. */
    int err = read_boot(chip, BOOT_DATA, boot ? BOOT_BLOCKS : 1);
    if (err) return err;
    if (!matches(BOOT_DATA, APPROVAL->boot)) return RESCUE_BOOT;
    if (boot && !erased(BOOT_DATA + BLOCK / 4, (BOOT_BLOCKS - 1) * (BLOCK / 4)))
        return RESCUE_BOOT;
    if (!same(APPROVAL->boot, jul_stock_block, 32) && !same(APPROVAL->boot, jul_custom_block, 32) &&
        !same(APPROVAL->boot, dec_stock_block, 32) && !same(APPROVAL->boot, dec_custom_block, 32)) {
        if (!interrupted_boot(APPROVAL->boot)) return RESCUE_BOOT;
        if (!erased(BOOT_DATA + 0x5800 / 4, (BLOCK - 0x5800) / 4)) return LAYOUT;
        u32 slot = APPROVAL->identity_slot;
        if (slot != MAIN && slot != RECOVERY) return RESCUE_MAIN;
        u32 anchor = slot == MAIN ? MAIN_START : KERNEL_START;
        u32 end = anchor + (ROOT_START - KERNEL_START);
        while (anchor < end) {
            err = rescue_bad(chip, anchor);
            if (!err) break;
            if (err != BAD_BLOCK) return err;
            ++anchor;
        }
        if (anchor == end || (!boot && block == anchor)) return RESCUE_MAIN;
        for (unsigned sample = 0; sample < 2; ++sample) {
            err = read_blocks(chip, anchor, 1, SNAPSHOT);
            if (err) return err;
            if (SNAPSHOT[0] != 0x56190527u || !matches(SNAPSHOT, APPROVAL->kernel_prefix))
                return RESCUE_MAIN;
            if (!M->pb) break;
        }
    }
    if (boot) return write_verified(chip, 0, protection);
    err = read_blocks(chip, block, 1, READBACK);
    if (err) return err;
    if (!matches(READBACK, APPROVAL->before)) return RECOVERY_CHANGED;

    /* As in nand_flash, only a confirmed NAND failure on our just-written
     * block permits another whole-block attempt. No host command replay,
     * no retry on lost I/O, and never retry or relocate the SPL. */
    u32 keys = M->bouncing;
    for (unsigned attempt = 1; ; ++attempt) {
        err = write_verified(chip, block, protection);
        if (attempt == 3 || (err != ERASE && err != PROGRAM && err != VERIFY && err != RECOVERY_ECC))
            return err;
        u32 status[2];
        err = rescue_bad(chip, block);
        if (!err) err = rescue_marker(chip, block * PAGES + 1, status);
        if (err) return err;
        if (!matches(INCOMING, APPROVAL->after)) return RECOVERY_DATA;
        M->bouncing = keys;
    }
}
#endif

static int rescue_io(const struct chip *chip, u32 protection) {
#ifdef READ_RESCUE
    /* Only the first read-only boot batch may discover the chip. This
     * cannot use INSPECT: a torn boot block can lack its layout page. */
    if (M->expected_id != chip->id &&
        (M->expected_id || M->command != RESCUE_CMD || M->expected != BOOT_INDEX))
        return BAD_REQUEST;
#else
    if (M->expected_id != chip->id) return BAD_REQUEST;
#endif
    if (!(protection & A0_PROTECT)) return UNPROTECTED;
    int err = read_blocks(chip, OTA_BLOCK, 1, SNAPSHOT);
    if (err) return err;
    /* Even pending Recovery must be the exact full record, not a prefix.
     * Preserve it, and never expose the selector to the erase primitive. */
    if (exact_record(MAIN)) M->flag = MAIN;
    else if (exact_record(BACKUP)) M->flag = BACKUP;
    else if (exact_record(RECOVERY)) M->flag = RECOVERY;
    else return RECORD;
    if (M->pb) {
        err = read_blocks(chip, OTA_BLOCK, 1, SNAPSHOT);
        if (err) return err;
        if (!exact_record(M->flag)) return CHANGED;
        M->pb = M->pe = 0;
    }
#ifdef READ_RESCUE
    if (M->command == RESCUE_REBOOT) {
        if (M->expected != M->flag) return CHANGED;
        return rescue_reboot();
    }
    if (M->command == RESCUE_SCAN) return rescue_scan(chip, M->expected);
    return rescue_read(chip, M->expected);
#else
    return rescue_write(chip, M->expected, protection);
#endif
}
