/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DISC 2.73 uImages. Both kernels decompress from the same address. */
#include "panel.h"

#define KERNEL_ENTRY 0x80f00000u
#define IMAGE_START  ((KERNEL_ENTRY | 0x20000000u) - 64)
struct kernel {
    u32 partition, bytes;
    const char *args;
    u8 sha256[32];  /* complete uImage including the header */
};

static const struct kernel recovery = {
    3, 0x3dd040, recovery_args,
    "\x95\x61\xcc\xb7\xad\x1b\xd7\x52\xeb\x42\x15\x09\x84\x77\x60\xa5"
    "\xa8\x8d\x4c\xcb\x49\xc8\xa7\x5e\xb6\x71\x0b\x1e\x9a\xaf\x91\x13"
};
#ifdef BOOT_AUTO
/* RAM diagnostics only. The branded 2.73 uImage differs by the verified
 * SDCR splash and checksums. Neither Recovery digest is valid for MainOS. */
static int kernel_matches(const struct kernel *k, const u8 digest[32]) {
    static const u8 sdcr[32] =
        "\x19\xe8\x61\xa5\xc5\x6a\x85\x32\x3c\x6f\x9f\x5c\x93\x59\xdc\xa4"
        "\xa9\x18\xfc\x10\x3f\xcd\x2f\x98\x36\xbd\x1e\x19\x3d\x80\x2d\xa2";
    u32 stock_diff = 0, sdcr_diff = 0;
    for (unsigned i = 0; i < sizeof sdcr; ++i) {
        stock_diff |= digest[i] ^ k->sha256[i];
        sdcr_diff |= digest[i] ^ sdcr[i];
    }
    return !stock_diff || (k == &recovery && !sdcr_diff);
}
#endif
#if defined(BOOT_AUTO) && !defined(TRACE_UI)
static const struct kernel main_os = {
    1, 0x438040, main_args,
    "\x74\xc0\x21\xb7\x0d\x2f\x13\xc1\x5f\xb0\xb6\x6f\x98\xfe\xf0\xe2"
    "\x6d\xe4\x9b\x17\x94\x66\xfb\x44\x8b\x0a\x21\x38\x7a\x6c\x81\x53"
};
#endif
