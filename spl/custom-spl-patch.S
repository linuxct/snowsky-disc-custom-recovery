/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DISC Dec 19 2025, Mar 27 and Jul 24 2026. Replaces 0xb2403940..0xb2403a0b.
 * Enter after stock SFC init, inside the selector's 0xa0-byte frame. The
 * original caller runs through the cached alias; jumps stay in that alias.
 * Use the original table, NAND reader, uImage loader and command lines. */
    .set noreorder
    .set nomacro
    .section .selector,"ax",@progbits
    .globl selector
selector:
    jal     0xb2403790             /* read partition table */
     lui    $s0, 0xb240
    addiu   $a1, $s0, 0x4930      /* ota */
    move    $a0, $v0
    jal     0xb24037d0             /* find partition */
     move   $s1, $v0
    addiu   $v1, $zero, -1
    beq     $v0, $v1, main_os     /* preserve stock missing-OTA fallback */
     move   $a0, $v0
    addiu   $a1, $zero, 128
    jal     0xb24034e4
     addiu  $a2, $sp, 0x10
    addiu   $a0, $s0, 0x4934      /* ota:kernel2 */
    addiu   $a2, $zero, 11
    jal     0xb2404068             /* stock prefix comparison */
     addiu  $a1, $sp, 0x10
    beqz    $v0, recovery         /* pending recovery always wins */
     lui    $t0, 0xb001

    /* PB15 only. Select input before GPIO, clear pull-down, enable pull-up.
     * Require a continuous low: a single released sample takes the stock path. */
    ori     $t1, $zero, 0x8000
    sw      $t1, 0x134($t0)
    sw      $t1, 0x124($t0)
    sw      $t1, 0x118($t0)
    sw      $t1, 0x198($t0)
    sw      $t1, 0x184($t0)
    move    $t2, $t1
sample:
    lw      $t3, 0x100($t0)
    and     $t3, $t3, $t1
    bnez    $t3, main_os
     addiu  $t2, $t2, -1
    bnez    $t2, sample
recovery:
     addiu  $a1, $s0, 0x4938      /* also the loop delay slot: kernel2 */
    b       lookup
     addiu  $s0, $s0, 0x4874      /* rootfs2 */
main_os:
    addiu   $a1, $s0, 0x4850      /* kernel */
    addiu   $s0, $s0, 0x473c      /* rootfs */
lookup:
    jal     0xb24037d0
     move   $a0, $s1
    addiu   $v1, $zero, -1
    bne     $v0, $v1, load
     lui    $a0, 0xb240
    jal     0xb2403bec             /* original missing-kernel error */
     addiu  $a0, $a0, 0x4858
    j       0xb2404060             /* stock halt */
load:
     move   $a0, $v0              /* harmless in halt delay slot */
    jal     0xb2403870
     lw     $s1, 0x98($sp)
    lw      $ra, 0x9c($sp)
    move    $v0, $s0              /* return selected arguments */
    lw      $s0, 0x94($sp)
    jr      $ra
     addiu  $sp, $sp, 0xa0
    .if (. - selector) != 0xcc
    .error "selector must fit the original function exactly"
    .endif
