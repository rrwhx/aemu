ENTRY(_start)
SECTIONS {
    . = LOAD_ADDR;
    .text : { *(.text.entry) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    . = ALIGN(0x1000);
    .data : { *(.data .data.* .sdata .sdata.*) }
    .bss : { *(.bss .bss.* .sbss .sbss.* COMMON) }
    stack_top = ALIGN(16) + 0x8000;
}
