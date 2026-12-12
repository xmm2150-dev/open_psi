/*
 * board.c - Verified PMB8815 / XMM2150 hardware bring-up (Samsung GT-S5222)
 */
#include "board.h"
#include "onenand.h"

/* Failure scratch word in SYSRAM: sits in the free gap above the FIQ stack
 * top (0x0008E408, see start.S/start_ram.S) and below the DWC2 TX bounce
 * buffer (0x0008E600). Usable before SDRAM exists, unlike the SDRAM
 * diagnostic markers used by the callers. Stored value is the ASCII magic
 * 'BORD' plus the failure code, so the word reads BORE (1 = SDRAM ready
 * timeout), BORF (2 = timer sync timeout) or BORG (3 = SCU strap) in a
 * dump. g_board_error itself holds the plain numeric code. */
#define BOARD_FAIL_MARKER_ADDR 0x0008E500U
#define BOARD_FAIL_MAGIC       0x424F5244U /* 'BORD' */

volatile uint32_t g_board_error = 0U;

static void board_fail(uint32_t code) {
    /* First failure wins. In particular an SDRAM timeout (code 1) must not
     * be overwritten by a later timer timeout (code 2): the callers skip
     * the SDRAM marker precisely when g_board_error == 1, because the
     * controller is dead in that case. */
    if (g_board_error != 0U) {
        return;
    }
    g_board_error = code;
    wr32(BOARD_FAIL_MARKER_ADDR, BOARD_FAIL_MAGIC + code);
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

/* FUN_00081720: passworded SCU+0x24 unlock */
static void scu24_unlock(void) {
    uint32_t r1 = rd32(SCU_BASE + 0x24U);
    uint32_t src = ((r1 & 1U) != 0U) ? rd32(SCU_BASE + 0x2CU) : rd32(SCU_BASE + 0x28U);
    wr32(SCU_BASE + 0x24U, (r1 & ~0xFFFEU) | (src & 0xCU) | 0xF0U);
}

static void scu24_clear_bit0(void) {
    scu24_unlock();
    uint32_t v = (uint16_t)rd32(SCU_BASE + 0x24U);
    v = (v | 0xF2U) & ~1U;
    wr32(SCU_BASE + 0x24U, v);
}

static void scu24_set_bit0(void) {
    scu24_unlock();
    uint32_t v = (uint16_t)rd32(SCU_BASE + 0x24U);
    v |= 0xF3U;
    wr32(SCU_BASE + 0x24U, v);
}

/* FUN_000817FC */
static void scu_control_init(void) {
    scu24_clear_bit0();
    uint32_t v = rd32(SCU_BASE + 0x28U);
    v &= ~4U;
    wr32(SCU_BASE + 0x28U, v);
    v = (v & ~8U) | 8U;
    wr32(SCU_BASE + 0x28U, v);
    scu24_set_bit0();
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
    uint32_t wait = 10000000U;
    while ((rd32(SCU_BASE + 0x44U) & 0x200U) == 0U && --wait != 0U) {}
    if (wait == 0U) {
        board_fail(1U); /* SDRAM controller never became ready */
        return;
    }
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

#ifndef PSI_RAM
/* FUN_00081A64 & FUN_00081AAC: 0xE4500000 timer sync */
static void timer_init_wait(void) {
    uint32_t wait = 10000000U;
    if (rd32(TIMER0_REG) != 0x100U) {
        wr32(TIMER0_REG, 0x100U);
        while ((rd32(TIMER0_REG) & 2U) != 0U && --wait != 0U) {}
        if (wait == 0U) {
            board_fail(2U); /* timer sync never completed */
            return;
        }
    }
    wr32(TIMER0_REG, 3U);
    while ((rd32(TIMER0_REG) & 2U) == 0U && --wait != 0U) {}
    if (wait == 0U) {
        board_fail(2U);
    }
}
#endif

/* Install the high exception vectors at 0xFFFF0000 (SCTLR.V=1).
 *
 * The blob (src/exc_stubs.S) keeps the eight hardware vector slots and adds a
 * per-exception stub that records the exception kind in the SYSRAM failure
 * marker (0x0008E504, magic "EXC\0" | kind) and halts. The old code wrote
 * "subs pc, lr, #8" into every slot, which silently re-executed the faulting
 * instruction forever and made a Prefetch Abort look like a dead USB link.
 *
 * The RAM build overrides the Data Abort slot afterwards with the recoverable
 * handler from saferead.S - see install_abort_handler() callers. */
extern const uint32_t exc_stub_blob[];
extern const uint32_t exc_stub_blob_end[];

static void install_high_vectors(void) {
    const uint32_t *src = exc_stub_blob;
    uint32_t dst = 0xFFFF0000U;
    while (src < exc_stub_blob_end) {
        wr32(dst, *src);
        src++;
        dst += 4U;
    }
    /* The vector fetch must see the stores: drain the write buffer (CP15
     * c7,c10,4 - same barrier the DMA paths use). */
    cp15_drain_write_buffer();
}

void board_init_early(void) {
    wr32(SCU_BASE + 0x78U, rd32(SCU_BASE + 0x78U) | 0x80000000U);
    scu_control_init();

    uint32_t strap = rd32(SCU_BASE + 0x718U) & 3U;
    if (strap == 1U || strap == 3U) {
        board_fail(3U); /* unsupported strap configuration: refuse to run */
        for (;;) {}
    }

    wr32(SCU_BASE + 0x88U, 1U);
#ifndef PSI_RAM
    wr32(SCU_BASE + 0x78U, 0x81800000U);
#endif
    wr32(SCU_BASE + 0x7CU, 0U);
}

void board_init_clocks_and_mem(void) {
    cp15_cache_tcm_init();
    sdram_init();
    ebu_init();
#ifndef PSI_RAM
    timer_init_wait();
    wr32(SCU_BASE + 0x78U, rd32(SCU_BASE + 0x78U) & ~0x01000000U);
    wr32(SCU_BASE + 0x78U, (rd32(SCU_BASE + 0x78U) & ~0x01000000U) | (6U << 25));
#else
    cp15_write_c1(cp15_read_c1() & ~4U);
#endif

    install_high_vectors();
}

void board_prepare_stage2_jump(void) {
    cp15_write_c1(cp15_read_c1() & ~4U); /* Disable D-cache */
    cp15_drain_write_buffer();
    cp15_inval_icache();
}
