/* open_psi start.S - Boot-ROM-compatible BSR header + PIC relocator (ARM1176JZF-S / ARMv6KZ)
 * Matches stock psi_flash.bin 512-byte BSR header including 'FAI ' OneNAND Boot ROM table.
 * Dual-entry safe:
 *   - OneNAND boot: Boot ROM loads Block 0 pages into 0x00090000 and jumps to +0x38 (0x00090200).
 *   - USB/UART 0x30 boot: Boot ROM loads into 0x00080000 and jumps to +0x00 (b reset_handler).
 */
    .syntax unified
    .arm
    .section .vectors, "ax"

    .global _start
_start:
    /* +0x000: branch over 512-byte BSR header -> reset_handler at +0x200 */
    b       reset_handler

    /* +0x004: Boot ROM magic */
    .ascii  "liHU"

    /* +0x008: flags (matches stock psi_flash.bin) */
    .word   0xFFFFD003

    /* +0x00C: type (!= 0 && != 0xFFFFFFFF; stock PSI uses 1) */
    .word   0x00000001

    /* +0x010: payload length (filled by pack_bsr.py; <= 0x8000 for 0x90000) */
    .word   0x00000000

    /* +0x014..+0x02C: RSA key/sig absent (0xFFFFFFFF; unsigned accepted on retail GT-S5222) */
    .word   0xFFFFFFFF                  /* +0x014 */
    .word   0xFFFFFFFF                  /* +0x018 */
    .word   0xFFFFFFFF                  /* +0x01C */
    .word   0xFFFFFFFF                  /* +0x020 */
    .word   0xFFFFFFFF                  /* +0x024 */
    .word   0xFFFFFFFF                  /* +0x028 */
    .word   0xFFFFFFFF                  /* +0x02C */

    /* +0x030..+0x03C: load address, ~load, OneNAND entry (0x00090200), 'CJKT' */
    .word   0x00080000                  /* +0x030 */
    .word   0xFFF7FFFF                  /* +0x034 (~0x00080000) */
    .word   0x00090200                  /* +0x038 (Boot ROM OneNAND jump target) */
    .word   0x544B4A43                  /* +0x03C ('CJKT') */

    /* +0x040..+0x04C: reserved (0xFFFFFFFF in stock psi_flash.bin) */
    .word   0xFFFFFFFF                  /* +0x040 */
    .word   0xFFFFFFFF                  /* +0x044 */
    .word   0xFFFFFFFF                  /* +0x048 */
    .word   0xFFFFFFFF                  /* +0x04C */

    /* +0x050..+0x0F8: 'FAI ' OneNAND Boot ROM command script (exact match to psi_flash.bin) */
    .word   0x20494146                  /* +0x050 ('FAI ') */
    .word   0x00000800                  /* +0x054 (2048 B page) */
    .word   0x00000040                  /* +0x058 (64 pages/block) */
    .word   0x00001000                  /* +0x05C */
    .word   0x00000004                  /* +0x060 */
    .word   0x000B0003                  /* +0x064 (11 steps, page inject at step 3) */
    .word   0x0001E200                  /* +0x068 */
    .word   0x00000000                  /* +0x06C */
    .word   0x0001E20E                  /* +0x070 */
    .word   0x0001E400                  /* +0x074 */
    .word   0x00000800                  /* +0x078 */
    .word   0x0001E202                  /* +0x07C */
    .word   0x00000000                  /* +0x080 */
    .word   0x0001E482                  /* +0x084 */
    .word   0x00000000                  /* +0x088 */
    .word   0x0001E440                  /* +0x08C */
    .word   0x00000000                  /* +0x090 */
    .word   0x00000400                  /* +0x094 */
    .word   0x00000004                  /* +0x098 */
    .word   0x00000004                  /* +0x09C */
    .word   0x0001E482                  /* +0x0A0 */
    .word   0x00008000                  /* +0x0A4 */
    .word   0x00008000                  /* +0x0A8 */
    .word   0x0001FE00                  /* +0x0AC */
    .word   0x0000CCCC                  /* +0x0B0 */
    .word   0x00000010                  /* +0x0B4 */
    .word   0x00000000                  /* +0x0B8 */
    .word   0x00000001                  /* +0x0BC */
    .word   0x00000010                  /* +0x0C0 */
    .word   0x00000100                  /* +0x0C4 */
    .word   0x00001000                  /* +0x0C8 */
    .word   0x00000011                  /* +0x0CC */
    .word   0x00000101                  /* +0x0D0 */
    .word   0x00001001                  /* +0x0D4 */
    .word   0x00000110                  /* +0x0D8 */
    .word   0x00001010                  /* +0x0DC */
    .word   0x00001100                  /* +0x0E0 */
    .word   0x00000111                  /* +0x0E4 */
    .word   0x00001011                  /* +0x0E8 */
    .word   0x00001101                  /* +0x0EC */
    .word   0x00001110                  /* +0x0F0 */
    .word   0x00001111                  /* +0x0F4 */
    .word   0x00000000                  /* +0x0F8 (patch count = 0) */

    /* +0x1F0..+0x1F8: trailing 0xFFFFFFFF (matches stock psi_flash.bin) */
    .org    0x1F0
    .word   0xFFFFFFFF
    .word   0xFFFFFFFF
    .word   0xFFFFFFFF

    /* +0x1FC: XOR-32 of first 127 dwords (filled by pack_bsr.py) */
    .word   0x00000000

    /* +0x200: entry code */
    .org    0x200
    .section .text.entry, "ax"
    .global reset_handler
reset_handler:
    /* SVC32, mask IRQ+FIQ */
    msr     cpsr_c, #0xD3

    /* PIC self-relocation: if Boot ROM loaded us at 0x00090000 (OneNAND boot),
     * copy the entire image down to 0x00080000 and jump there. */
    adr     r0, reset_handler
    sub     r0, r0, #0x200
    ldr     r1, =0x00080000
    cmp     r0, r1
    beq     .L_relocated

    ldr     r2, =__image_end__
    sub     r2, r2, r1
    add     r2, r2, #3
    bic     r2, r2, #3
    mov     r3, #0
.L_copy_loop:
    ldr     r4, [r0, r3]
    str     r4, [r1, r3]
    add     r3, r3, #4
    cmp     r3, r2
    bcc     .L_copy_loop

    mov     r0, #0
    mcr     p15, 0, r0, c7, c10, 4      /* Drain write buffer */
    mcr     p15, 0, r0, c7, c5, 0       /* Invalidate I-cache before jumping to 0x0008xxxx */
    ldr     pc, =.L_relocated

.L_relocated:
    /* Initialize banked stacks while keeping IRQ+FIQ masked */
    msr     cpsr_c, #0xD1
    ldr     sp, =0x0008E408
    msr     cpsr_c, #0xD2
    ldr     sp, =0x0008D108
    msr     cpsr_c, #0xD7
    ldr     sp, =0x0008E308
    msr     cpsr_c, #0xDB
    ldr     sp, =0x0008E388
    msr     cpsr_c, #0xD3
    ldr     sp, =0x0008E288
    bic     sp, sp, #7

    /* Zero .bss */
    ldr     r0, =__bss_start__
    ldr     r1, =__bss_end__
    mov     r2, #0
.L_bss_loop:
    cmp     r0, r1
    strcc   r2, [r0], #4
    bcc     .L_bss_loop

    bl      psi_main
.L_halt:
    b       .L_halt
