/*
 * icu_probe_asm.S - DEV ONLY (temporary): stock-style IRQ dispatcher
 * replica for the ICU probe (see icu_probe.c).
 *
 * Faithful copy of the boot-stage dispatcher at psi_ram.bin+0xE05C
 * (identical in EBL/tag_0c): save regs/SPSR, switch to SVC keeping the
 * interrupted I/F/T bits, read active source (+0x484) and its priority
 * (+0x488), raise the threshold (+0x470) to prio+1 (cap 15) around the
 * handler call, restore the threshold, re-mask IRQ in the current mode,
 * restore CPSR/SPSR and return with ldm {pc}^. (Stock also writes 1 to
 * *0xF2800014 as EOI ack; omitted here - see note at .Lprobe_out.)
 *
 * The only change vs stock: the table-handler call is replaced by a
 * direct call to icu_probe_hit(src) which just counts the entry.
 */

    .section .text.irqprobe, "ax"
    .global icu_probe_dispatcher
    .align 3
icu_probe_dispatcher:
    sub     lr, lr, #4
    stmfd   sp!, {lr}
    mrs     lr, SPSR
    push    {r0, r1, r2, r3, r4, lr}
    mrs     r0, CPSR
    mov     r2, r0
    and     r0, r0, #0xE0
    orr     r0, r0, #0x13           /* SVC32, keep interrupted I/F/T */
    msr     CPSR_c, r0
    stmfd   sp!, {r2}               /* saved CPSR */
    ldr     r3, =0xE0000484
    ldr     r4, [r3]
    and     r4, r4, #0xFF           /* r4 = active source number */
    ldr     r3, =0xE0000488
    ldr     r0, [r3]                /* r0 = active priority */
    tst     r0, r0
    beq     .Lprobe_out             /* prio 0: spurious, skip handler */
    ldr     r3, =0xE0000470
    ldr     r2, [r3]                /* r2 = old threshold */
    stmfd   sp!, {r2}
    cmp     r0, #15
    addne   r0, r0, #1
    str     r0, [r3]                /* threshold = min(prio+1, 15) */
    push    {r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, sl, fp, ip, lr}
    mov     r0, r4
    bl      icu_probe_hit
    pop     {r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, sl, fp, ip, lr}
    ldmfd   sp!, {r2}
    ldr     r3, =0xE0000470
    str     r2, [r3]                /* restore threshold */
.Lprobe_out:
    ldmfd   sp!, {r2}               /* saved CPSR */
    orr     r2, r2, #0x80
    msr     CPSR_c, r2              /* mask IRQ in current mode */
    /* NOTE(dev): the stock tail writes 1 to *0xF2800014 here (boot-stage
     * EOI ack). First hardware run hung at icu_probe_start before the
     * response: suspect that store aborting (unmapped on this product -
     * boot stages never actually enable IRQ, so the path is untested in
     * stock too) into the stray-abort halt. EOI for this probe =
     * threshold restore above + source masking in icu_probe_hit(). */
    pop     {r0, r1, r2, r3, r4, lr}
    msr     SPSR_fc, lr
    ldm     sp!, {pc}^
