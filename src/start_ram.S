/*
 * start_ram.S - Entry point for open_psi_ram (USB Boot ROM 0x30 -> 0x00080000)
 * Also provides Stage-2 USB ABI compatibility shims at 0x00081D54, 0x000831E8, 0x00083234.
 */

    .section .text.boot, "ax"
    .global _ram_start
_ram_start:
    b       reset_handler

    .org    0x200
reset_handler:
    msr     cpsr_c, #0xD1           /* FIQ */
    ldr     sp, =0x0008E408
    msr     cpsr_c, #0xD2           /* IRQ */
    ldr     sp, =0x0008D108
    msr     cpsr_c, #0xD7           /* ABT */
    ldr     sp, =0x0008E308
    msr     cpsr_c, #0xDB           /* UND */
    ldr     sp, =0x0008E388
    msr     cpsr_c, #0xD3           /* SVC32, mask IRQ+FIQ */
    ldr     sp, =0x0008E288
    bic     sp, sp, #7

    /* Zero .bss */
    ldr     r0, =__bss_start__
    ldr     r1, =__bss_end__
    mov     r2, #0
.L_bss_loop:
    cmp     r0, r1
    bcs     .L_bss_done
    str     r2, [r0], #4
    b       .L_bss_loop
.L_bss_done:

    bl      psi_ram_main

.L_halt:
    b       .L_halt

    /* Stage-2 compatibility ABI: **(volatile uint32_t ***)0x00081D54 -> g_psi_desc */
    .section .psi_abi_1d54, "a"
    .word   g_psi_desc_ptr

    /* Stage-2 compatibility ABI: 0x000831E8 = psi_usb_recv */
    .section .psi_abi_31e8, "ax"
    ldr     pc, =psi_abi_recv

    /* Stage-2 compatibility ABI: 0x00083234 = psi_usb_send */
    .section .psi_abi_3234, "ax"
    ldr     pc, =psi_abi_send
