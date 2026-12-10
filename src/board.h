#ifndef BOARD_H
#define BOARD_H

#include <stdint.h>

#define SCU_BASE            0xE4900000U
#define SDRAM_CTRL_BASE     0xE49010A0U
#define TIMER0_REG          0xE4500000U
#define EBU_BASE            0xE8000000U

static inline uint32_t rd32(uint32_t addr) {
    return *(volatile uint32_t *)(uintptr_t)addr;
}

static inline void wr32(uint32_t addr, uint32_t val) {
    *(volatile uint32_t *)(uintptr_t)addr = val;
}

static inline void wr16(uint32_t addr, uint16_t val) {
    *(volatile uint16_t *)(uintptr_t)addr = val;
}

static inline uint32_t cp15_read_c1(void) {
    uint32_t val;
    __asm__ volatile ("mrc p15, 0, %0, c1, c0, 0" : "=r" (val));
    return val;
}

static inline void cp15_write_c1(uint32_t val) {
    __asm__ volatile ("mcr p15, 0, %0, c1, c0, 0" : : "r" (val) : "memory");
}

static inline void cp15_drain_write_buffer(void) {
    uint32_t zero = 0U;
    __asm__ volatile ("mcr p15, 0, %0, c7, c10, 4" : : "r" (zero) : "memory");
}

static inline void cp15_inval_icache(void) {
    uint32_t zero = 0U;
    __asm__ volatile ("mcr p15, 0, %0, c7, c5, 0" : : "r" (zero) : "memory");
}

/* Board bring-up failure code (0 = ok): 1 = SDRAM controller ready timeout,
 * 2 = timer sync timeout, 3 = unsupported SCU strap configuration. The code
 * is also mirrored to a SYSRAM scratch word (see board.c) so a failure
 * before SDRAM exists is still diagnosable. */
extern volatile uint32_t g_board_error;

void board_init_early(void);
void board_init_clocks_and_mem(void);
void board_prepare_stage2_jump(void);

#endif
