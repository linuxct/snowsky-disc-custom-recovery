/* SPDX-License-Identifier: GPL-3.0-or-later
 * DISC 256 MiB SFC devices, 2048-byte pages, 64 pages per eraseblock.
 * FiiO's Linux descriptors and deal_ecc_status callbacks (see test_nand_profiles.py).
 * ID, spare bytes, ecc_max, C0[4+] width, rejected codes (bitset),
 * READ FROM CACHE address bytes, odd-block column bit 12.
 * Cache widths also match discfw's chips.h (6814410c44c3).
 * Intentionally included with different NAND definitions by Linux and USB.
 */
/* Linux supports this part, but the verified factory SPL has no matching
 * READID entry. Do not write that bootloader to this part, even in rescue. */
#define DISC_KERNEL_ONLY_ID 0xe5b2u

#ifdef NAND
NAND(0x0b12, 128, 8, 4, 0x8000, 2, 0) /* XT26G02C */
NAND(0x0bf2, 64, 4, 2, 0x000c, 2, 0) /* XT26G02B */
NAND(0x2c24, 64, 8, 3, 0x0004, 2, 1) /* XT26G02E */
NAND(0x9ca1, 64, 8, 2, 0x0008, 2, 0) /* XCSP2AAWH */
NAND(0xa1e2, 128, 8, 2, 0x000c, 2, 0) /* PN26G02AW */
NAND(0xa1e5, 64, 1, 2, 0x000c, 2, 0) /* FM25S02A */
NAND(0xba72, 64, 4, 2, 0x000c, 2, 1) /* ZD35Q2GA */
NAND(0xc222, 64, 4, 2, 0x000c, 2, 1) /* MX35LF2GE4AB */
NAND(0xc226, 64, 8, 2, 0x000c, 2, 0) /* MX35LF2GE4AD */
NAND(0xc2a6, 64, 8, 2, 0x000c, 2, 0) /* MX35UF2GE4AD */
NAND(0xc832, 64, 4, 2, 0x000c, 2, 0) /* GD5F2GQ5UExxH */
NAND(0xc852, 64, 4, 2, 0x000c, 2, 0) /* GD5F2GQ5UE */
NAND(0xc892, 64, 8, 2, 0x000c, 2, 0) /* GD5F2GM7UE */
NAND(0xc8b2, 128, 8, 3, 0x0080, 3, 0) /* GD5F2GQ4UC */
NAND(0xc8d2, 128, 8, 2, 0x000c, 2, 0) /* GD5F2GQ4UB */
NAND(0xc952, 128, 4, 2, 0x000c, 2, 0) /* HYF2GQ4U */
NAND(0xcd72, 64, 1, 2, 0x000c, 2, 0) /* F35SQA002G */
NAND(0xe522, 64, 4, 2, 0x000c, 2, 1) /* DS35Q2GAXXX-1V8 */
NAND(0xe572, 64, 4, 2, 0x000c, 2, 1) /* DS35Q2GAXXX */
NAND(0xe5b2, 128, 8, 3, 0x00d4, 2, 0) /* DS35Q2GBSXX */
NAND(0xe5f2, 128, 8, 3, 0x00d4, 2, 1) /* DS35Q2GBXXX */
#endif
