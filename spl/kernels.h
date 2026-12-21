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
#if defined(BOOT_AUTO) && !defined(TRACE_UI)
static const struct kernel main_os = {
    1, 0x438040, main_args,
    "\x74\xc0\x21\xb7\x0d\x2f\x13\xc1\x5f\xb0\xb6\x6f\x98\xfe\xf0\xe2"
    "\x6d\xe4\x9b\x17\x94\x66\xfb\x44\x8b\x0a\x21\x38\x7a\x6c\x81\x53"
};
#endif
