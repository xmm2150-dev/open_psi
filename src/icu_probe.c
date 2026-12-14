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
#define IRQ_VECTOR      0xFFFF0018U
#define IRQ_LITERAL     0xFFFF001CU
#define CPSR_IRQ_MASK   0x80U

extern void icu_probe_dispatcher(void);

volatile uint32_t icu_probe_counts[128];

typedef struct {
    uint32_t irq_instruction;
    uint32_t irq_literal;
    uint32_t priorities[127]; /* sources 1..127; source 0 is not changed */
    uint32_t masks[4];
    uint32_t threshold;
    uint32_t global_enable;
    uint32_t cpsr; /* only CPSR.I is restored */
} icu_probe_context_t;

static icu_probe_context_t s_saved;
static int s_active;

/* Change only CPSR.I and return the incoming CPSR for the START snapshot. */
static uint32_t irq_set_cpu(int unmask) {
    uint32_t previous;
    uint32_t cpsr;
    __asm__ volatile ("mrs %0, CPSR" : "=r" (previous));
    cpsr = previous;
    if (unmask) {
        cpsr &= ~CPSR_IRQ_MASK;
    } else {
        cpsr |= CPSR_IRQ_MASK;
    }
    __asm__ volatile ("msr CPSR_c, %0" :: "r" (cpsr) : "memory");
    return previous;
}

static void irq_restore_cpu(uint32_t previous) {
    uint32_t cpsr;
    __asm__ volatile ("mrs %0, CPSR" : "=r" (cpsr));
    cpsr = (cpsr & ~CPSR_IRQ_MASK) | (previous & CPSR_IRQ_MASK);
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
    uint32_t entry_cpsr = irq_set_cpu(0);
    uint32_t previous_cpsr = s_active ? s_saved.cpsr : entry_cpsr;

    /* A repeated START begins from the context saved by the first START,
     * not from the probe's own modified registers. STOP leaves s_saved
     * intact; mask IRQ again because STOP may have restored CPSR.I=0. */
    icu_probe_stop();
    (void)irq_set_cpu(0);

    s_saved.irq_instruction = rd32(IRQ_VECTOR);
    s_saved.irq_literal = rd32(IRQ_LITERAL);
    for (n = 1U; n < 128U; n++) {
        s_saved.priorities[n - 1U] = rd32(ICU_PRIO_BASE + n * 4U);
    }
    for (n = 0U; n < 4U; n++) {
        s_saved.masks[n] = rd32(ICU_BASE + n * 4U);
    }
    s_saved.threshold = rd32(ICU_THRESHOLD);
    s_saved.global_enable = rd32(ICU_GLOBAL_EN);
    s_saved.cpsr = previous_cpsr;

    icu_probe_reset();

    /* IRQ high-vector slot (+0x18) -> dispatcher, same trick as
     * install_abort_handler: ldr pc,[pc,#-4] + literal in next word. */
    wr32(IRQ_VECTOR, 0xE51FF004U);
    wr32(IRQ_LITERAL, (uint32_t)(uintptr_t)&icu_probe_dispatcher);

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

    s_active = 1;
    (void)irq_set_cpu(1);
    return (uint32_t)(uintptr_t)icu_probe_counts;
}

void icu_probe_stop(void) {
    uint32_t n;

    /* No active probe means there is no context to restore. In particular,
     * the STOP called by the first START must not clear live ICU state. */
    if (!s_active) {
        return;
    }
    (void)irq_set_cpu(0);
    s_active = 0;

    wr32(IRQ_VECTOR, s_saved.irq_instruction);
    wr32(IRQ_LITERAL, s_saved.irq_literal);
    for (n = 1U; n < 128U; n++) {
        wr32(ICU_PRIO_BASE + n * 4U, s_saved.priorities[n - 1U]);
    }
    for (n = 0U; n < 4U; n++) {
        wr32(ICU_BASE + n * 4U, s_saved.masks[n]);
    }
    wr32(ICU_THRESHOLD, s_saved.threshold);
    wr32(ICU_GLOBAL_EN, s_saved.global_enable);

    /* Restore the entry CPSR.I last, after the original IRQ vector and ICU
     * configuration are again coherent. The saved snapshot itself remains
     * intact so START can safely use STOP for restart normalization. */
    irq_restore_cpu(s_saved.cpsr);
}
