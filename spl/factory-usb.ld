/* X2000 PM 40.2, 40.3, 40.7. FiiO clears BSS through 0xb240511b
 * (December) or 0xb240514b (March/July). Calls inherit board_init's cached alias. */
OUTPUT_ARCH(mips)
ENTRY(factory_start)
stock_parse = 0xb2403054;
stock_halt = 0xb2404060;
stock_linux = 0xb2402fec;
SECTIONS {
    . = 0xb2405150;
    .start : { KEEP(*(.text.start)) }
    . = 0xb2405160;
    .check : { KEEP(*(.text.check_header)) }
    . = 0xb24051f0;
    .text : { KEEP(*(.text.diagnose)) *(.text*) *(.rodata*) }
    .data : { *(.data*) *(.sdata*) }
    .bss : { *(.bss*) *(.sbss*) *(COMMON) }
    /* A previous build can have a valid local checksum but stale addresses. */
    .hooks : { LONG(factory_start) LONG(check_header) LONG(diagnose) }
    /DISCARD/ : { *(.MIPS.*) *(.reginfo) *(.pdr) *(.comment) *(.gnu.*) *(.note*) }
    ASSERT(factory_start == 0xb2405150 && check_header == 0xb2405160 && diagnose == 0xb24051f0, "bad factory hooks")
    ASSERT(SIZEOF(.bss) == 0 && SIZEOF(.data) == 0, "unexpected mutable data")
    ASSERT(. <= 0xb2406000, "exceeds 20 KiB USB stage one")
}
