/* SPDX-License-Identifier: GPL-3.0-or-later */
/* RAM-only additions to the captured DISC SPL. No peripheral setup or NAND
 * commands here: FiiO initializes the board, chooses a partition and reads it. */
#define BOOT_AUTO
#include "sha256.h"
#include "kernels.h"

extern void stock_parse(const u32 *header);
extern void stock_halt(void) __attribute__((noreturn));
extern void stock_linux(const char *args) __attribute__((noreturn));

/* The factory parser normally trusts the uImage destination and size and
 * accepts non-Linux payloads. Validate before it sets the transfer bounds. */
void check_header(const u32 *header) {
    u32 size = __builtin_bswap32(header[3]);
    if (__builtin_bswap32(header[0]) != 0x27051956u ||
        (size != main_os.bytes - 64 && size != recovery.bytes - 64) ||
        __builtin_bswap32(header[4]) != KERNEL_ENTRY ||
        __builtin_bswap32(header[5]) != KERNEL_ENTRY ||
        ((const u8 *)header)[28] != 5)
        stock_halt();
    stock_parse(header);
}

/* Enter immediately after select_boot, instead of either factory dispatch.
 * Require the kernel to match the selected root, not merely either digest. */
void diagnose(const char *selected) {
    const struct kernel *k;
    if (selected == (const char *)0xb240473c) k = &main_os;
    else if (selected == (const char *)0xb2404874) k = &recovery;
    else stock_halt();

    struct sha256 ctx;
    u8 digest[32];
    sha256_init(&ctx);
    sha256_update(&ctx, (const void *)(KERNEL_ENTRY - 64), k->bytes);
    sha256_final(&ctx, digest);
    for (u32 i = 0; i < sizeof digest; ++i)
        if (digest[i] != k->sha256[i]) stock_halt();
    stock_linux(k->args);
}
