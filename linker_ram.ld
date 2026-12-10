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

    /* Stacks are reserved at fixed SYSRAM addresses in start_ram.S (lowest
     * is the IRQ stack top at 0x0008D108, DMA bounce buffers follow above
     * it). .bss must never grow into them; this link has no MEMORY limit,
     * so guard it here. */
    ASSERT(__bss_end__ < 0x0008D108, "RAM .bss collides with SYSRAM stack reservations (see start_ram.S)")

    /DISCARD/ : {
        *(.ARM.exidx*)
        *(.ARM.extab*)
        *(.comment)
        *(.note*)
    }
}
