ENTRY(_ram_start)

SECTIONS
{
    . = 0x00080000;

    .text.boot : {
        KEEP(*(.text.boot))
    }

    . = 0x00081D54;
    .psi_abi_1d54 : {
        KEEP(*(.psi_abi_1d54))
    }

    . = 0x000831E8;
    .psi_abi_31e8 : {
        KEEP(*(.psi_abi_31e8))
    }

    . = 0x00083234;
    .psi_abi_3234 : {
        KEEP(*(.psi_abi_3234))
    }

    . = 0x00083280;
    .text : {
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
