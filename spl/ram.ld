/* 0xb2401000..103f: USB mailbox. Stack grows down below the code. */
OUTPUT_ARCH(mips)
ENTRY(_start)
SECTIONS {
    . = 0xb2401800;
    .text : { KEEP(*(.text.start)) *(.text*) *(.rodata*) *(.selector) }
    .data : { *(.data*) *(.sdata*) }
    .bss : { *(.bss*) *(.sbss*) *(COMMON) }
    /DISCARD/ : { *(.MIPS.*) *(.reginfo) *(.pdr) *(.comment) *(.gnu.*) *(.note*) }
    ASSERT(_start == 0xb2401800, "bad PROGRAM_START1 entry")
    ASSERT(SIZEOF(.bss) == 0, "no C runtime to initialize BSS")
    ASSERT(. <= 0xb2404000, "SPL exceeds the USB TCSM window")
}
