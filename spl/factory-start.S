/* SPDX-License-Identifier: GPL-3.0-or-later */
/* No return to USB. Use the first 4 KiB below the original SPL header for
 * the stack, just as on SFC boot (X2000 PM 40.3). No DDR bootstrap first. */
    .set noreorder
    .section .text.start,"ax",@progbits
    .globl factory_start
factory_start:
    lui $sp, 0xb240
    j   0xb2401800
     ori $sp, $sp, 0x1000
