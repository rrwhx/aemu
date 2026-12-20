ENTRY(_start)

PHDRS
{
    image PT_LOAD FLAGS(5);
}

SECTIONS
{
    /* Keep the whole loadable probe in the guest RAM, including linker notes. */
    . = 0x80200000;
    .text : { *(.text .text.*) } :image
    .rodata : { *(.rodata .rodata.*) } :image
    .note.gnu.build-id : { *(.note.gnu.build-id) } :image
}
