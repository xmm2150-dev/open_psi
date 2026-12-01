OUTPUT_FORMAT("elf32-littlearm")
OUTPUT_ARCH(arm)
ENTRY(_start)

MEMORY { SRAM (rwx) : ORIGIN = 0x00080000, LENGTH = 0x00010000 }

SECTIONS
{
    . = 0x00080000;
    .vectors : { KEEP(*(.vectors)) } > SRAM
    .text.entry : { *(.text.entry) } > SRAM
    .text : { *(.text*) } > SRAM
    .rodata : { . = ALIGN(4); *(.rodata*) } > SRAM
    .data : { . = ALIGN(4); *(.data*) } > SRAM
    . = ALIGN(4);
    __image_end__ = .;
    .bss (NOLOAD) : { . = ALIGN(4); __bss_start__ = .; *(.bss*); *(COMMON); . = ALIGN(4); __bss_end__ = .; } > SRAM
    /DISCARD/ : { *(.comment) *(.note*) *(.ARM.attributes) }
}
