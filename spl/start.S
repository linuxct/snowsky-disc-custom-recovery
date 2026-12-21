/* SPDX-License-Identifier: GPL-3.0-or-later */
/* USB PROGRAM_START1. Never use the ROM's stack or depend on initialized DDR. */
    .set noreorder
    .section .text.start,"ax"
    .globl _start
_start:
    move    $8, $sp
    lui     $sp, 0xb240
    ori     $sp, $sp, 0x17e0
    sw      $8, 16($sp)
    sw      $ra, 20($sp)
    jal     probe
    nop
    lw      $ra, 20($sp)
    lw      $sp, 16($sp)
    sync
    jr      $ra
    nop
