/*
 * icu_probe.c - DEV ONLY (temporary): ICU per-source hit counter probe.
 *
 * See icu_probe.h. Stock facts this relies on (docs/icu_0xE0000000.md):
 * priorities at 0xE0000050+n*4, source masks set bits at
 * 0xE0000000+(n>>5)*4, threshold +0x470, global enable +0x480 bit0,
 * active source +0x484, active priority +0x488. Vectors are high
 * (ITCM 0xFFFF0000, SCTLR.V set by board.c), same as install_abort_handler
 * in saferead.S uses for the Data Abort slot.
 */

#include "icu_probe.h"
#include "board.h"

#define ICU_BASE        0xE0000000U
#define ICU_PRIO_BASE   0xE0000050U
#define ICU_THRESHOLD   0xE0000470U
#define ICU_GLOBAL_EN   0xE0000480U
#define ICU_PROBE_PRIO  5U

extern void icu_probe_dispatcher(void);

volatile uint32_t icu_probe_counts[128];

static void irq_unmask_cpu(int unmask) {
    uint32_t cpsr;
    __asm__ volatile ("mrs %0, CPSR" : "=r" (cpsr));
    if (unmask) {
        cpsr &= ~0x80U;
    } else {
        cpsr |= 0x80U;
    }
    __asm__ volatile ("msr CPSR_c, %0" :: "r" (cpsr) : "memory");
}

void icu_probe_reset(void) {
    for (uint32_t i = 0U; i < 128U; i++) {
        icu_probe_counts[i] = 0U;
    }
}

void icu_probe_hit(uint32_t src) {
    if (src >= 128U) {
        return;
    }
    icu_probe_counts[src]++;
    /* Mask this source off after its first hit: a level-triggered source
     * whose flag we cannot clear in the peripheral would otherwise
     * re-fire immediately after EOI and starve the polling agent loop.
     * One hit per source is enough to identify which source fired. */
    uint32_t a = ICU_BASE + (src >> 5) * 4U;
    wr32(a, rd32(a) & ~(1U << (src & 31U)));
}

uint32_t icu_probe_start(void) {
    uint32_t n;

    icu_probe_stop();
    icu_probe_reset();

    /* IRQ high-vector slot (+0x18) -> dispatcher, same trick as
     * install_abort_handler: ldr pc,[pc,#-4] + literal in next word. */
    wr32(0xFFFF0018U, 0xE51FF004U);
    wr32(0xFFFF001CU, (uint32_t)(uintptr_t)&icu_probe_dispatcher);

    for (n = 1U; n < 128U; n++) {
        wr32(ICU_PRIO_BASE + n * 4U, ICU_PROBE_PRIO);
    }
    /* mask words: bit (n&31) of word (n>>5); sources 1..127 -> words 0..3.
     * word0 bit0 (source 0) left clear. */
    wr32(ICU_BASE + 0x0U, 0xFFFFFFFEU);
    wr32(ICU_BASE + 0x4U, 0xFFFFFFFFU);
    wr32(ICU_BASE + 0x8U, 0xFFFFFFFFU);
    wr32(ICU_BASE + 0xCU, 0xFFFFFFFFU);

    wr32(ICU_THRESHOLD, rd32(ICU_THRESHOLD) & ~0xFU);
    wr32(ICU_GLOBAL_EN, rd32(ICU_GLOBAL_EN) | 1U);

    irq_unmask_cpu(1);
    return (uint32_t)(uintptr_t)icu_probe_counts;
}

void icu_probe_stop(void) {
    irq_unmask_cpu(0);
    wr32(ICU_BASE + 0x0U, 0U);
    wr32(ICU_BASE + 0x4U, 0U);
    wr32(ICU_BASE + 0x8U, 0U);
    wr32(ICU_BASE + 0xCU, 0U);
    wr32(ICU_GLOBAL_EN, rd32(ICU_GLOBAL_EN) & ~1U);
    wr32(ICU_THRESHOLD, rd32(ICU_THRESHOLD) & ~0xFU);
}
