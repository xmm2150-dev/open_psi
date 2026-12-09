/* saferead.S - Data Abort recovery for the PMB8815 RAM agent
 *
 * The agent runs with the PSI vector table (high vectors at 0xFFFF0000).
 * A read from an unmapped/protected MMIO address raises a Data Abort and,
 * without a handler, kills the USB session. This file installs a tiny
 * recovery handler and provides safe_read32():
 *
 *   - only a fault raised *inside* safe_read32() is recovered: the handler
 *     sets g_abort_flag, returns -1 as the loaded value and resumes at the
 *     recovery label;
 *   - any other (stray) Data Abort sets the error flag and halts
 *     deterministically instead of jumping to a stale recovery address with
 *     corrupted caller state.
 *
 * It does not recover from a permanent AHB wait (no abort is raised in that
 * case); it only handles real Data Aborts.
 */
    .syntax unified
    .arm

    .text

/* void install_abort_handler(uint32_t vector_base)
 * vector_base = 0xFFFF0000 (high vectors) or 0x00000000 (low vectors)
 */
    .global install_abort_handler
install_abort_handler:
    ldr     r1, =0xE51FF004        @ ldr pc, [pc, #-4]
    str     r1, [r0, #0x10]        @ Data Abort vector
    ldr     r1, =safe_abort_handler
    str     r1, [r0, #0x14]        @ reserved word used as the literal
    bx      lr

/* int safe_read32(uint32_t addr, uint32_t *out)
 * Returns 0 on success, -1 if the read raised a Data Abort.
 */
    .global safe_read32
safe_read32:
    mov     r12, r1                @ save out pointer
    ldr     r2, =g_abort_flag
    mov     r3, #0
    str     r3, [r2]
    ldr     r2, =g_recover_pc
    adr     r3, 1f
    str     r3, [r2]
    ldr     r2, =g_safe_read_active
    mov     r3, #1
    str     r3, [r2]
    ldr     r3, [r0]               @ may fault
1:
    str     r3, [r12]              @ store loaded value (or -1 from the handler)
    ldr     r2, =g_safe_read_active
    mov     r3, #0
    str     r3, [r2]
    ldr     r2, =g_abort_flag
    ldr     r2, [r2]
    cmp     r2, #0
    moveq   r0, #0
    movne   r0, #-1
    bx      lr

/* Data Abort handler: recover only when the fault came from safe_read32(). */
    .global safe_abort_handler
safe_abort_handler:
    ldr     r2, =g_safe_read_active
    ldr     r2, [r2]
    cmp     r2, #0
    beq     .L_stray_abort

    ldr     r2, =g_abort_flag
    mov     r3, #1
    str     r3, [r2]
    mov     r3, #-1                @ value written by safe_read32 on fault
    ldr     r2, =g_recover_pc
    ldr     r2, [r2]
    movs    pc, r2

.L_stray_abort:
    /* Unexpected fault outside safe_read32: mark and halt; never jump to an
     * unverified address with the caller's registers. */
    ldr     r2, =g_abort_flag
    mov     r3, #1
    str     r3, [r2]
.L_stray_halt:
    b       .L_stray_halt

    .data
    .align 2
    .global g_abort_flag
g_abort_flag:
    .word   0
    .global g_recover_pc
g_recover_pc:
    .word   0
    .global g_safe_read_active
g_safe_read_active:
    .word   0
