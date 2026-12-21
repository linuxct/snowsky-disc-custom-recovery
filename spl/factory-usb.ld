/* X2000 PM 40.2, 40.3, 40.7. Leave the SPL and its BSS through 0xb240511b
 * alone. Calls inherit the cached alias of the original board_init. */
OUTPUT_ARCH(mips)
ENTRY(factory_start)
stock_parse = 0xb2403054;
stock_halt = 0xb2404060;
stock_linux = 0xb2402fec;
SECTIONS {
    . = 0xb2405120;
    .start : { KEEP(*(.text.start)) }
    . = 0xb2405130;
    .check : { KEEP(*(.text.check_header)) }
    . = 0xb24051c0;
    .text : { KEEP(*(.text.diagnose)) *(.text*) *(.rodata*) }
    .data : { *(.data*) *(.sdata*) }
    .bss : { *(.bss*) *(.sbss*) *(COMMON) }
    /DISCARD/ : { *(.MIPS.*) *(.reginfo) *(.pdr) *(.comment) *(.gnu.*) *(.note*) }
    ASSERT(check_header == 0xb2405130 && diagnose == 0xb24051c0, "bad factory hooks")
    ASSERT(SIZEOF(.bss) == 0 && SIZEOF(.data) == 0, "unexpected mutable data")
    ASSERT(. <= 0xb2406000, "exceeds 20 KiB USB stage one")
}
