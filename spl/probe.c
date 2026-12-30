/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB RAM SPL for the DISC. Only read-only boot builds can jump to Linux. */
#include "nand.h"
#include "boot-matrix.h"

struct chip {
    u16 id, ecc_bad;
    u8 ecc_bits, cache_addr, two_plane, spl_mask;
};
static const struct chip CHIPS[] = {
#define NAND(id, oob, strength, bits, bad, addr, planes) {id, bad, bits, addr, planes, DISC_SPL_MASK(id)},
#include "nand_profiles.h"
#undef NAND
};
#ifdef BOOT_AUTO
#include "sha256.h"
#endif

#define PB(off) (*(volatile u32 *)(0xb0010100u + (off)))
#define PE_PIN (*(volatile u32 *)0xb0010400u)
#define KEYS (7u << 13)   /* VOL+, VOL-, PLAY; active low */
#define PLAY (1u << 15)
#define OTA_OFFSET 0x0ab00000u
#define PAGES 64u
#define BLOCK (NAND_PAGE * PAGES)
#define OTA_BLOCK (OTA_OFFSET / BLOCK)
/* Uncached DDR, only accessed after the diskOS LPDDR3 bootstrap. */
#define SNAPSHOT ((u32 *)0xa0a00000u)

#define REQUEST 0x31514552u
#define DONE    0x314e4f44u
#define SAMPLE 0u
#define INSPECT 1u
#define SET 0x32544553u
#define LOAD 0x44414f4cu
#define BOOT 0x544f4f42u
#define AUTO 0x4f545541u
#define READ_BOOT 0x3044544du
#define WRITE_CUSTOM_SPL 0x59414c50u

#if defined(BOOT_RECOVERY) + defined(BOOT_AUTO) + defined(SET_RECOVERY) + defined(CHECK_SPL) + \
    defined(INSTALL_CUSTOM_SPL) + defined(READ_RECOVERY) + defined(WRITE_RECOVERY) + \
    defined(READ_RESCUE) + defined(WRITE_RESCUE) > 1
#error "The boot probes and NAND writers must be separate images"
#endif

enum flag { UNKNOWN, MAIN, RECOVERY, BACKUP };
static const char names[][12] = {"", "ota:kernel", "ota:kernel2", "ota:backup"};
enum error { OK, BAD_REQUEST, IO, CHIP, CONFIG, ECC, BAD_BLOCK, LAYOUT,
             RECORD, CHANGED, BUTTON, UNLOCK, ERASE, PROGRAM, VERIFY, RELOCK,
             MARKER, SPACE, PENDING, NOT_LOADED, KEY_CHANGED, MAIN_HASH, RECOVERY_HASH,
             MAIN_SPACE, BOOT_ECC, UNPROTECTED, BOOT_CHANGED, BOOT_CANDIDATE,
             RECOVERY_ECC, RECOVERY_CHANGED, RECOVERY_DATA, RESCUE_BOOT, RESCUE_MAIN,
             REBOOT_FAILED, MASK_ROM_FAILED, POWER_OFF_FAILED };

struct mailbox {
    u32 magic, nonce, command, expected, expected_id;
    u32 pb, pe, held, bouncing, id, flag, erase_attempted, error;
    char selected[12];
};
_Static_assert(sizeof(struct mailbox) == 64, "USB protocol");
#define M ((volatile struct mailbox *)0xb2401000u)

static void sample(void) {
    /* Set input direction before selecting GPIO. Leave PE31 (power) alone. */
    PB(0x34) = KEYS; /* PAT1S */
    PB(0x24) = KEYS; /* MSKS */
    PB(0x18) = KEYS; /* INTC */
    PB(0x98) = KEYS; /* clear pull-down */
    PB(0x84) = KEYS; /* enable pull-up */
    u32 low = KEYS, high = KEYS;
    for (unsigned i = 0; i < 8; ++i) {
        for (unsigned j = 0; j < 2048; ++j) __asm__ volatile("nop");
        u32 pins = PB(0);
        low &= ~pins;
        high &= pins;
        M->pb = pins;
    }
    M->pe = PE_PIN;
    M->held = low;
    M->bouncing = KEYS & ~(low | high);
}

static int same(const void *a, const void *b, unsigned len) {
    const u8 *p = a, *q = b;
    while (len--) if (*p++ != *q++) return 0;
    return 1;
}

#ifndef WRITE_RESCUE
/* Match the complete Cloner table on the 2.73 DISC, not just a hard-coded
 * physical address. The table and OTA flag are both on plane zero. */
struct partition { char name[32]; u32 size, offset, mask, manager; };
static const struct {
    char magic[4];
    u32 count;
    struct partition entries[8];
} layout = {"nand", 8, {
    {"uboot",     2u << 20,          0, 0, 0},
    {"kernel",    8u << 20, 0x00200000, 0, 0},
    {"rootfs",  128u << 20, 0x00a00000, 0, 0},
    {"kernel2",   8u << 20, 0x08a00000, 0, 0},
    {"rootfs2",  25u << 20, 0x09200000, 0, 0},
    {"ota",       1u << 20, OTA_OFFSET, 0, 0},
    {"mac",       1u << 20, 0x0ac00000, 0, 0},
    {"userdata", 83u << 20, 0x0ad00000, 0, 1},
}};
#endif
_Static_assert(OTA_OFFSET % BLOCK == 0 && OTA_BLOCK % 2 == 0, "OTA plane");

static const struct chip *identify(void) {
    for (int addr = 1; addr >= 0; --addr) {
        u32 id;
        if (nand_reset() || nand_read_id(addr, &id)) return 0;
        M->id = id;
        for (unsigned i = 0; i < sizeof CHIPS / sizeof *CHIPS; ++i)
            if (CHIPS[i].id == id) return &CHIPS[i];
    }
    return 0;
}

static u32 ecc_code(const struct chip *chip, u32 status) {
    return (status >> 4) & ((1u << chip->ecc_bits) - 1);
}

static u32 plane(const struct chip *chip, u32 block) {
    return chip->two_plane && (block & 1) ? 4096 : 0;
}

#ifndef WRITE_RESCUE
static int page_read(const struct chip *chip, u32 page) {
    u32 status;
    if (nand_page_read(page, &status) || (status & ST_OIP)) return IO;
    return (chip->ecc_bad >> ecc_code(chip, status)) & 1u ? ECC : OK;
}

static int check_block(const struct chip *chip, u32 block) {
    u32 first = 0;
    for (int i = 0; i < 2; ++i) {
        u32 marker;
        int err = page_read(chip, block * PAGES);
        if (err) return err;
        if (nand_read_cache(plane(chip, block) | NAND_PAGE, &marker, 4)) return IO;
        if (i && first != (marker & 255)) return MARKER;
        first = marker & 255;
    }
    return first == 255 ? OK : BAD_BLOCK;
}

static int snapshot(const struct chip *chip) {
    int err = check_block(chip, OTA_BLOCK);
    if (err) return err;
    for (u32 i = 0; i < PAGES; ++i) {
        err = page_read(chip, OTA_BLOCK * PAGES + i);
        if (err) return err;
        if (nand_read_cache(0, SNAPSHOT + i * (NAND_PAGE / 4), NAND_PAGE)) return IO;
    }
    return OK;
}

#endif

/* The installer and the captured factory record use 256 space-padded bytes.
 * Never erase anything else in the flag block, even if the prefix matches. */
static int exact_record(u32 flag) {
    const u8 *p = (const u8 *)SNAPSHOT;
    unsigned n = flag == RECOVERY ? 11 : 10;
    if (!same(p, names[flag], n)) return 0;
    for (unsigned i = n; i < 256; ++i) if (p[i] != ' ') return 0;
    for (unsigned i = 256 / 4; i < BLOCK / 4; ++i)
        if (SNAPSHOT[i] != 0xffffffffu) return 0;
    return 1;
}

#ifdef SET_RECOVERY
static int write_flag(u32 protection) {
    u32 val, status;
    u8 *page = (u8 *)SNAPSHOT;
    for (unsigned i = 0; i < 11; ++i) page[i] = names[RECOVERY][i];
    if (!exact_record(RECOVERY)) return RECORD;
    if (nand_set_feature(FEAT_PROTECT, protection & ~A0_PROTECT) ||
        nand_get_feature(FEAT_PROTECT, &val) || (val & A0_PROTECT) ||
        nand_get_feature(FEAT_CONFIG, &val) || !(val & CFG_ECC_EN)) return UNLOCK;
    M->erase_attempted = 1;
    if (nand_erase(OTA_BLOCK, &status) || (status & ST_EFAIL)) return ERASE;
    if (nand_program(OTA_BLOCK * PAGES, 0, SNAPSHOT, &status) || (status & ST_PFAIL))
        return PROGRAM;
    return OK;
}
#endif

#if defined(BOOT_RECOVERY) || defined(BOOT_AUTO)
#include "kernels.h"
#ifdef BOOT_RECOVERY
static volatile u32 staged = ~0u;
#endif

/* Match the DISC SPL: 32 KiB I/D, 512 KiB secondary, then drain writes.
 * Run before uncached staging as well, so no old dirty alias can overwrite it. */
static void flush_caches(void) {
    for (u32 p = 0x80000000; p < 0x80008000; p += 32)
        __asm__ volatile("cache 0, 0(%0)" :: "r"(p) : "memory");
    for (u32 p = 0x80000000; p < 0x80008000; p += 32)
        __asm__ volatile("cache 1, 0(%0)" :: "r"(p) : "memory");
    __asm__ volatile("sync" ::: "memory");
    for (u32 p = 0x80000000; p < 0x80080000; p += 64)
        __asm__ volatile("cache 3, 0(%0)" :: "r"(p) : "memory");
    __asm__ volatile("sync; lw $0, 0(%0)" :: "r"(0xa0000000u) : "memory");
}

static int load_kernel(const struct chip *chip, const struct kernel *kernel) {
    const struct partition *part = &layout.entries[kernel->partition];
    u32 end = (part->offset + part->size) / BLOCK;
    u32 done = 0;
    flush_caches();
    for (u32 b = part->offset / BLOCK; b < end; ++b) {
        int err = check_block(chip, b);
        if (err == BAD_BLOCK) continue;
        if (err) return err;
        for (u32 i = 0; i < PAGES; ++i) {
            err = page_read(chip, b * PAGES + i);
            if (err) return err;
            u32 n = kernel->bytes - done;
            if (n > NAND_PAGE) n = NAND_PAGE;
            if (nand_read_cache(plane(chip, b), (u32 *)(IMAGE_START + done), n)) return IO;
            done += n;
            if (done == kernel->bytes) return OK;
        }
    }
    return kernel->partition == 1 ? MAIN_SPACE : SPACE;
}

static __attribute__((noreturn)) void boot_kernel(const char *cmdline) {
    const char **argv = (const char **)0x80000800u;
    __asm__ volatile("di; ehb" ::: "memory");
    argv[0] = 0;
    argv[1] = cmdline;
    argv[2] = 0;
    flush_caches();
    ((void (*)(int, const char **, int, int))KERNEL_ENTRY)(2, argv, 0, 0);
    for (;;) {} /* The mask ROM's stack is no longer ours to return to. */
}

#ifdef BOOT_AUTO
static int auto_boot(const struct chip *chip) {
    /* The two samples bracket the layout and flag reads. Latch the decision
     * before loading either image. A pending recovery overrides the keys. */
    const struct kernel *target = &recovery;
#ifdef TRACE_UI
    if (M->flag == RECOVERY) return PENDING;
#else
    if (M->flag != RECOVERY) {
        u32 first = M->held, bouncing = M->bouncing;
        sample();
        if ((bouncing | M->bouncing | (first ^ M->held)) & PLAY) return KEY_CHANGED;
        if (!(M->held & PLAY)) target = &main_os;
    }
#endif
    int err = load_kernel(chip, target);
    if (err) return err;

    /* Drain the uncached stores, then hash the staged bytes through the
     * same cached mapping the CPU will execute. No USB round trip. */
    __asm__ volatile("sync; lw $0, 0(%0)" :: "r"(IMAGE_START) : "memory");
    struct sha256 ctx;
    u8 digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, (const u8 *)(KERNEL_ENTRY - 64), target->bytes);
    sha256_final(&ctx, digest);
    if (!kernel_matches(target, digest)) {
#ifndef TRACE_UI
        if (target == &main_os) return MAIN_HASH;
#endif
        return RECOVERY_HASH;
    }
    boot_kernel(target->args);
}
#endif
#endif

#if defined(CHECK_SPL) || defined(INSTALL_CUSTOM_SPL) || defined(WRITE_RESCUE)
#include "boot-block.h"
#endif

#if defined(READ_RESCUE) || defined(WRITE_RESCUE)
#define RESCUE
#endif
#if defined(READ_RECOVERY) || defined(WRITE_RECOVERY) || defined(RESCUE)
#include "recovery-usb.h"
#endif
#ifdef RESCUE
#include "rescue-usb.h"
#endif

static int inspect(void) {
    nand_init();
    const struct chip *chip = identify();
    if (!chip) return CHIP;
    nand_set_cache_addr_bytes(chip->cache_addr);
    u32 config, protection;
    if (nand_get_feature(FEAT_CONFIG, &config) || !(config & CFG_ECC_EN) ||
        nand_get_feature(FEAT_PROTECT, &protection)) return CONFIG;
#ifdef WRITE_RESCUE
    /* Rescue writers only service the approved rescue command. The reader
     * retains legacy INSPECT; the writer checks the pinned boot block. */
    if (M->command != RESCUE_CMD || M->expected_id != chip->id) return BAD_REQUEST;
    if (!(protection & A0_PROTECT)) return UNPROTECTED;
    return rescue_io(chip, protection);
#else
#ifdef READ_RESCUE
    if (M->command == RESCUE_CMD || M->command == RESCUE_SCAN || M->command == RESCUE_REBOOT ||
        M->command == MASK_ROM_RESCUE || M->command == POWER_OFF_RESCUE) {
        if (M->expected_id != chip->id &&
            (M->expected_id || M->command != RESCUE_CMD || M->expected != BOOT_INDEX))
            return BAD_REQUEST;
        int guard = usb_protection(chip->id, config, protection);
        return guard ? guard : rescue_io(chip);
    }
#endif
    int err = check_block(chip, 0);
    if (err) return err;
    err = page_read(chip, 0x5800 / NAND_PAGE);
    if (err) return err;
    if (nand_read_cache(0, SNAPSHOT, sizeof layout)) return IO;
    if (!same(SNAPSHOT, &layout, sizeof layout)) return LAYOUT;
    err = snapshot(chip);
    if (err) return err;
    /* FiiO only tests the first 11 bytes. Never clear a pending recovery. */
    if (same(SNAPSHOT, names[RECOVERY], 11)) M->flag = RECOVERY;
    else if (exact_record(MAIN)) M->flag = MAIN;
    else if (exact_record(BACKUP)) M->flag = BACKUP;
    else return RECORD;
#if defined(READ_RECOVERY) || defined(WRITE_RECOVERY)
    if (M->command == RECOVERY_CMD) return recovery_io(chip, protection);
#endif
#ifdef CHECK_SPL
    if (M->command == READ_BOOT) return read_boot(chip, BOOT_DATA, BOOT_BLOCKS);
#endif
#ifdef INSTALL_CUSTOM_SPL
    if (M->command == WRITE_CUSTOM_SPL) return install_custom_spl(chip, protection);
#endif
#ifdef BOOT_AUTO
    if (M->command == AUTO) return auto_boot(chip);
#endif
    if (M->flag == RECOVERY) return OK;
#ifdef BOOT_RECOVERY
    if (M->command == LOAD) return load_kernel(chip, &recovery);
#endif
#ifdef SET_RECOVERY
    if (M->command == SET) {
        if (M->flag != M->expected || M->id != M->expected_id) return CHANGED;
        sample();
        if (M->held != PLAY || M->bouncing) return BUTTON;
        err = write_flag(protection);
        u32 check;
        if (nand_set_feature(FEAT_PROTECT, protection) ||
            nand_get_feature(FEAT_PROTECT, &check) || check != protection) return RELOCK;
        if (err) return err;
        err = snapshot(chip);
        if (err) return err;
        if (!exact_record(RECOVERY)) return VERIFY;
        M->flag = RECOVERY;
    }
#endif
    return OK;
#endif
}

void probe(void) {
#ifdef READ_RESCUE
    usb_commit_shutdown();
#endif
    if (M->magic != REQUEST) return;
    M->magic = 0; /* consume before acting; a second START1 is not a request */
    M->flag = UNKNOWN;
    M->id = M->erase_attempted = 0;
    M->error = BAD_REQUEST;
    sample();
    switch (M->command) {
    case SAMPLE:
        if (M->expected >= MAIN && M->expected <= BACKUP) {
            M->flag = M->expected;
            M->error = OK;
        }
        break;
#if defined(SET_RECOVERY) || defined(INSTALL_CUSTOM_SPL)
#ifdef INSTALL_CUSTOM_SPL
    case WRITE_CUSTOM_SPL:
#else
    case SET:
#endif
        M->error = (M->held == PLAY && !M->bouncing) ? inspect() : BUTTON;
        break;
#endif
#ifdef BOOT_RECOVERY
    case LOAD:
    case BOOT: {
        u32 previous = staged;
        staged = ~0u;
        M->error = inspect();
        if (M->error) break;
        if (M->flag == RECOVERY) {
            M->error = PENDING;
            break;
        }
        u32 identity = (M->id << 8) | M->flag;
        if (M->command == LOAD) staged = identity;
        else if (previous != identity) M->error = NOT_LOADED;
        else if (M->id != M->expected_id || M->flag != M->expected) M->error = CHANGED;
        else {
            sample();
            if (M->held != PLAY || M->bouncing) M->error = BUTTON;
            else boot_kernel(recovery.args);
        }
        break;
    }
#endif
#if defined(READ_RECOVERY) || defined(WRITE_RECOVERY)
    case RECOVERY_CMD:
#endif
#ifdef READ_RESCUE
    case RESCUE_SCAN:
    case RESCUE_REBOOT:
    case MASK_ROM_RESCUE:
    case POWER_OFF_RESCUE:
#endif
#ifdef RESCUE
    case RESCUE_CMD:
#endif
#ifdef CHECK_SPL
    case READ_BOOT:
#endif
#ifdef BOOT_AUTO
    case AUTO:
#endif
#ifndef WRITE_RESCUE
    case INSPECT:
#endif
        M->error = inspect();
        break;
    }
    u32 selected = M->flag;
    if (!M->error && (M->held & PLAY)) selected = RECOVERY;
    for (unsigned i = 0; i < sizeof M->selected; ++i) M->selected[i] = names[selected][i];
    __asm__ volatile("sync" ::: "memory");
    M->magic = DONE;
}
