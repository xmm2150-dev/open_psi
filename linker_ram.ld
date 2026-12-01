ENTRY(_ram_start)

SECTIONS
{
    . = 0x00080000;

    .text.boot : {
        KEEP(*(.text.boot))
    }

    .text : ALIGN(4) {
        *(.text*)
    }

    .rodata : ALIGN(4) {
        *(.rodata*)
    }

    .data : ALIGN(4) {
        *(.data*)
    }

    . = ALIGN(4);
    __bss_start__ = .;
    .bss (NOLOAD) : {
        *(.bss*)
        *(COMMON)
    }
    . = ALIGN(4);
    __bss_end__ = .;

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
