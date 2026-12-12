/* exc_stubs.S - distinguishable exception vector stubs for the PMB8815 agent
 *
 * Before this file the agent installed the same one-instruction stub
 * ("subs pc, lr, #8") in all eight high-vector slots at 0xFFFF0000. That is an
 * infinite retry of the faulting instruction: with IRQ/FIQ masked the core
 * simply hangs, and nothing on the device records *which* exception fired.
 * A Prefetch Abort or Undefined instruction (e.g. a bad RAM_EXEC target)
 * therefore looked exactly like a dead USB link.
 *
 * The blob below is copied verbatim into ITCM at 0xFFFF0000 by
 * board_install_high_vectors():
 *
 *   - the first 8 words are the hardware vector slots (one instruction each,
 *     fetched at fixed offsets 0xFFFF0000 + i*4);
 *   - each slot branches to a two-instruction stub that loads its own kind
 *     number into r0 and jumps to the common handler;
 *   - the common handler writes "EXC" | kind to the SYSRAM failure marker and
 *     halts. A host that reads 0x0008E504 (MEM_READ 0x12) after a hang can now
 *     tell reset/undefined/prefetch/data/IRQ/FIQ apart, and no CPU ever spins
 *     on a faulting instruction again.
 *
 * Because the whole blob is copied as one block, every branch and literal load
 * inside it is PC-relative to the blob and stays valid after the move.
 *
 * NOTE: The RAM build deliberately replaces the Data Abort slot later with the
 * abort-tolerant handler from saferead.S (install_abort_handler), because
 * MMIO scanning needs to recover instead of halting. That override must be
 * installed *after* board_install_high_vectors().
 */
    .syntax unified
    .arm

    .section .text.exc_stubs, "ax"
    .align 5

    .global exc_stub_blob
    .global exc_stub_blob_end
exc_stub_blob:
    b       exc_vec_reset
    b       exc_vec_undef
    b       exc_vec_swi
    b       exc_vec_pabt
    b       exc_vec_dabt
    b       exc_vec_reserved
    b       exc_vec_irq
    b       exc_vec_fiq

exc_vec_reset:
    mov     r0, #0
    b       exc_common
exc_vec_undef:
    mov     r0, #1
    b       exc_common
exc_vec_swi:
    mov     r0, #2
    b       exc_common
exc_vec_pabt:
    mov     r0, #3
    b       exc_common
exc_vec_dabt:
    mov     r0, #4
    b       exc_common
exc_vec_reserved:
    mov     r0, #5
    b       exc_common
exc_vec_irq:
    mov     r0, #6
    b       exc_common
exc_vec_fiq:
    mov     r0, #7
    b       exc_common

exc_common:
    ldr     r1, exc_marker_ptr      @ address of the SYSRAM failure marker
    ldr     r2, exc_marker_magic    @ 'EXC\0'
    orr     r2, r2, r0              @ marker magic | exception kind
    str     r2, [r1]
exc_halt:
    b       exc_halt                @ deterministic halt; marker stays readable

    .align 2
exc_marker_ptr:
    .word   0x0008E504              /* own slot; board_fail() uses 0x0008E500 */
exc_marker_magic:
    .word   0x45584300              /* "EXC\0" */
exc_stub_blob_end:
