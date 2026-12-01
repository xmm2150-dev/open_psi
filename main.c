/*
 * main.c - Clean-room Stage-1 PSI for PMB8815 / XMM2150 (Samsung GT-S5222)
 *
 * Replicates the verified hardware bring-up sequence of stock psi_flash.bin
 * (ARM1176JZF-S / ARMv6KZ, MIDR=0x410FB767) and loads Stage-2 SLB from
 * OneNAND Block 2, Page 2 (139 pages = 284,672 bytes) into SDRAM 0x60000000,
 * then jumps to 0x60000400.
 *
 * Diagnostics: NO UART dependency (writes "CPSI" marker to SDRAM 0x60070004).
 */

#include <stdint.h>
#include "onenand.h"

/* Hardware register bases */
#define SCU_BASE            0xE4900000U
#define SDRAM_CTRL_BASE     0xE49010A0U
#define TIMER0_REG          0xE4500000U
#define EBU_BASE            0xE8000000U

/* Stage-2 SLB OneNAND layout and SDRAM load target (verified against part_2) */
#define SLB_START_BLOCK     2U
#define SLB_START_PAGE      2U
#define SLB_PAGE_COUNT      139U
#define SLB_SDRAM_ADDR      0x60000000U
#define SLB_ENTRY_ADDR      0x60000400U

/* SDRAM diagnostic marker (no USIF0 UART required) */
#define PSI_MARKER_ADDR     0x60070004U
#define PSI_MARKER_CPSI     0x49535043U /* "CPSI" */
#define PSI_MARKER_FAIL     0x4C494146U /* "FAIL" */

static inline uint32_t rd32(uint32_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void wr32(uint32_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

static inline void wr16(uint32_t addr, uint16_t val) {
    *(volatile uint16_t *)addr = val;
}

static inline uint32_t cp15_read_c1(void) {
    uint32_t val;
    __asm__ volatile ("mrc p15, 0, %0, c1, c0, 0" : "=r" (val));
    return val;
}

static inline void cp15_write_c1(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c1, c0, 0" : : "r" (val) : "memory");
}

static inline void cp15_c9_c2_0(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c9, c2, 0" : : "r" (val) : "memory");
}

static inline void cp15_c9_c1_2(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c9, c1, 2" : : "r" (val) : "memory");
}

static inline void cp15_c9_c1_3(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c9, c1, 3" : : "r" (val) : "memory");
}

static inline void cp15_c9_c1_0(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c9, c1, 0" : : "r" (val) : "memory");
}

static inline void cp15_c9_c1_1(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c9, c1, 1" : : "r" (val) : "memory");
}

static inline void cp15_drain_write_buffer(void) {
    uint32_t zero = 0U;
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 4" : : "r" (zero) : "memory");
}

static inline void cp15_inval_icache(void) {
    uint32_t zero = 0U;
    __asm__ volatile ("mcr p15, 0, %0, c7, c5, 0" : : "r" (zero) : "memory");
}

/* FUN_00081720: passworded SCU+0x24 WDT unlock */
static void wdt_scu24_unlock(void) {
    uint32_t r1 = rd32(SCU_BASE + 0x24U);
    uint32_t src = ((r1 & 1U) != 0U) ? rd32(SCU_BASE + 0x2CU) : rd32(SCU_BASE + 0x28U);
    wr32(SCU_BASE + 0x24U, (r1 & ~0xFFFEU) | (src & 0xCU) | 0xF0U);
}

/* FUN_0008178C */
static void scu_wdt_clear_bit0(void) {
    wdt_scu24_unlock();
    uint32_t v = (uint16_t)rd32(SCU_BASE + 0x24U);
    v = (v | 0xF2U) & ~1U;
    wr32(SCU_BASE + 0x24U, v);
}

/* FUN_000817C4 */
static void scu_wdt_set_bit0(void) {
    wdt_scu24_unlock();
    uint32_t v = (uint16_t)rd32(SCU_BASE + 0x24U);
    v |= 0xF3U;
    wr32(SCU_BASE + 0x24U, v);
}

/* FUN_000817FC */
static void scu_wdt_init(void) {
    scu_wdt_clear_bit0();
    uint32_t v = rd32(SCU_BASE + 0x28U);
    v &= ~4U;
    wr32(SCU_BASE + 0x28U, v);
    v = (v & ~8U) | 8U;
    wr32(SCU_BASE + 0x28U, v);
    scu_wdt_set_bit0();
}

/* FUN_00081394: initialize banked stacks while keeping IRQ/FIQ masked */
static void setup_all_stacks(void) {
    __asm__ volatile (
        "msr cpsr_c, #0xD1\n\t"
        "ldr sp, =0x0008E408\n\t"
        "msr cpsr_c, #0xD2\n\t"
        "ldr sp, =0x0008D108\n\t"
        "msr cpsr_c, #0xD7\n\t"
        "ldr sp, =0x0008E308\n\t"
        "msr cpsr_c, #0xDB\n\t"
        "ldr sp, =0x0008E388\n\t"
        "msr cpsr_c, #0xD3\n\t"
        "ldr sp, =0x0008E288\n\t"
        :
        :
        : "memory"
    );
}

/* FUN_0008129C: TCM and CP15 SCTLR setup */
static void cp15_cache_tcm_init(void) {
    cp15_c9_c2_0(0U);
    cp15_c9_c1_2(0U);
    cp15_c9_c1_3(0U);
    cp15_c9_c1_0(0xFFFE0019U);
    cp15_c9_c1_1(0xFFFF000DU);

    cp15_c9_c2_0(1U);
    cp15_c9_c1_2(0U);
    cp15_c9_c1_3(0U);
    cp15_c9_c1_0(0xFFFE8019U);
    cp15_c9_c1_1(0xFFFF100DU);

    uint32_t s = cp15_read_c1();
    s = (s & 0xCC1F0078U) | (0x0045500CU & 0x33E0FF87U);
    cp15_write_c1(s);

    s = cp15_read_c1() | 0x2100U;
    cp15_write_c1(s);

    s = cp15_read_c1() | 0x1000U;
    cp15_write_c1(s);

    wr32(SCU_BASE + 0x88U, 1U);
}

/* FUN_00081DF4: SDRAM controller (0xE49010A0) + SCU+0x44 handshake */
static void sdram_init(void) {
    wr32(SDRAM_CTRL_BASE + 0x00U, 0x00071313U);
    wr32(SDRAM_CTRL_BASE + 0x0CU, 0x11210A0DU);
    wr32(SDRAM_CTRL_BASE + 0x10U, 0x0303000AU);
    wr32(SDRAM_CTRL_BASE + 0x14U, 0x00000003U);
    wr32(SDRAM_CTRL_BASE + 0x18U, 0x0A0A0A0AU);
    wr32(SDRAM_CTRL_BASE + 0x1CU, 0x0202000AU);
    wr32(SDRAM_CTRL_BASE + 0x20U, 0x81E11492U);
    wr32(SDRAM_CTRL_BASE + 0x24U, 0x01000000U);

    wr32(SCU_BASE + 0x44U, rd32(SCU_BASE + 0x44U) | 2U);
    wr32(SCU_BASE + 0x44U, rd32(SCU_BASE + 0x44U) | 0x10U);
    while ((rd32(SCU_BASE + 0x44U) & 0x200U) == 0U) {}
    wr32(SCU_BASE + 0x44U, rd32(SCU_BASE + 0x44U) & ~0x10U);
}

/* FUN_00081C04: EBU (0xE8000000) + OneNAND SYS_CFG1 */
static void ebu_init(void) {
    wr32(EBU_BASE + 0x0CU, 0x0000F051U);
    wr32(EBU_BASE + 0x60U, 0x0341F815U);
    wr32(EBU_BASE + 0x20U, 0x84300001U);
    wr32(EBU_BASE + 0x28U, 0x84300001U);
    wr32(EBU_BASE + 0x24U, 0U);
    wr32(EBU_BASE + 0x2CU, 0U);
    wr32(EBU_BASE + 0x54U, 0x00003F00U);

    wr32(EBU_BASE + 0x70U, (rd32(EBU_BASE + 0x70U) & ~0x07000000U) | 0x03000000U);
    wr32(EBU_BASE + 0x70U, rd32(EBU_BASE + 0x70U) & ~0x4000U);
    wr32(EBU_BASE + 0x70U, (rd32(EBU_BASE + 0x70U) & ~0x8000U) | 0x8000U);
    wr32(EBU_BASE + 0x70U, rd32(EBU_BASE + 0x70U) & ~0x1000U);

    wr32(EBU_BASE + 0x68U, rd32(EBU_BASE + 0x68U) & ~0x2000U);
    wr32(EBU_BASE + 0x68U, rd32(EBU_BASE + 0x68U) & ~0x1000U);
    wr32(EBU_BASE + 0x68U, (rd32(EBU_BASE + 0x68U) & ~0x400U) | 0x400U);

    for (volatile uint32_t i = 0U; i < 0x2710U; i++) {}

    wr32(EBU_BASE + 0x64U, 0x40008033U);
    wr32(EBU_BASE + 0x68U, 0x00140013U);
    wr16(ONENAND_REG_SYS_CFG1, 0xC6F2U);

    wr32(EBU_BASE + 0x10U, 0x35940C01U);
    wr32(EBU_BASE + 0x18U, 0x34040001U);
    wr32(EBU_BASE + 0x14U, 0x21110291U);
    wr32(EBU_BASE + 0x1CU, 0x21110291U);
    wr32(EBU_BASE + 0x50U, 0x00000908U);
}

/* FUN_00081A64 & FUN_00081AAC: 0xE4500000 timer calibration/sync */
static void timer_init_wait(void) {
    if (rd32(TIMER0_REG) != 0x100U) {
        wr32(TIMER0_REG, 0x100U);
        while ((rd32(TIMER0_REG) & 2U) != 0U) {}
    }
    wr32(TIMER0_REG, 3U);
    while ((rd32(TIMER0_REG) & 2U) == 0U) {}
}

/* Install high exception vector stubs (subs pc, lr, #8) at 0xFFFF0000..0xFFFF001C */
static void install_high_vectors(void) {
    for (uint32_t i = 0U; i < 8U; i++) {
        wr32(0xFFFF0000U + i * 4U, 0xE25EF008U);
    }
}

static int load_stage2_slb(void) {
    uint16_t mfr = 0U, dev = 0U;
    onenand_read_ids(&mfr, &dev);
    if (mfr != 0x00ECU) {
        return -1;
    }

    uint32_t block = SLB_START_BLOCK;
    uint32_t page = SLB_START_PAGE;
    uint8_t *dst = (uint8_t *)SLB_SDRAM_ADDR;

    for (uint32_t i = 0U; i < SLB_PAGE_COUNT; i++) {
        int rc = onenand_read_page(block, page, dst, ONENAND_PAGE_SIZE);
        if (rc != 0 && rc != -4) {
            return -2;
        }
        dst += ONENAND_PAGE_SIZE;
        page++;
        if (page >= ONENAND_PAGES_PER_BLOCK) {
            page = 0U;
            block++;
        }
    }

    uint32_t entry_word = rd32(SLB_ENTRY_ADDR);
    if (entry_word == 0xFFFFFFFFU || entry_word == 0x00000000U) {
        return -3;
    }

    return 0;
}

void psi_main(void) {
    /* FUN_0008119C */
    wr32(SCU_BASE + 0x78U, rd32(SCU_BASE + 0x78U) | 0x80000000U);

    /* FUN_000817FC: WDT unlock / clear */
    scu_wdt_init();

    /* FUN_0008A360: platform strap check */
    uint32_t strap = rd32(SCU_BASE + 0x718U) & 3U;
    if (strap == 1U || strap == 3U) {
        for (;;) {}
    }

    /* FUN_000811C8: SCU clock & boot stage registers */
    wr32(SCU_BASE + 0x88U, 1U);
    wr32(SCU_BASE + 0x78U, 0x81800000U);
    wr32(SCU_BASE + 0x7CU, 0U);

    setup_all_stacks();
    cp15_cache_tcm_init();
    sdram_init();
    ebu_init();
    timer_init_wait();

    /* FUN_00081F68 + FUN_00081F88(6) */
    wr32(SCU_BASE + 0x78U, rd32(SCU_BASE + 0x78U) & ~0x01000000U);
    wr32(SCU_BASE + 0x78U, (rd32(SCU_BASE + 0x78U) & ~0x01000000U) | (6U << 25));

    install_high_vectors();

    /* SDRAM diagnostic marker (no UART needed) */
    wr32(PSI_MARKER_ADDR, PSI_MARKER_CPSI);

    if (load_stage2_slb() != 0) {
        wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
        for (;;) {}
    }

    /* Prepare CPU state matching stock psi_flash before jumping to SLB (0x60000400) */
    cp15_write_c1(cp15_read_c1() & ~4U); /* Disable D-cache */
    cp15_drain_write_buffer();
    cp15_inval_icache();

    void (*slb_entry)(void) = (void (*)(void))SLB_ENTRY_ADDR;
    slb_entry();

    for (;;) {}
}
