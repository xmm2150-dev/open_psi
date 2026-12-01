/*
 * main.c - Open-source Stage-1 PSI (psi_flash) for PMB8815 / XMM2150 (Samsung GT-S5222)
 *
 * Replicates the verified hardware bring-up sequence of stock psi_flash.bin
 * and loads Stage-2 SLB from OneNAND Block 2, Page 2 (139 pages = 284,672 bytes)
 * into SDRAM 0x60000000, then jumps to 0x60000400.
 */

#include <stdint.h>
#include "board.h"
#include "onenand.h"

/* Stage-2 SLB OneNAND layout and SDRAM load target (verified against part_2) */
#define SLB_START_BLOCK     2U
#define SLB_START_PAGE      2U
#define SLB_PAGE_COUNT      139U
#define SLB_SDRAM_ADDR      0x60000000U
#define SLB_ENTRY_ADDR      0x60000400U

/* SDRAM diagnostic marker (no UART required) */
#define PSI_MARKER_ADDR     0x60070004U
#define PSI_MARKER_CPSI     0x49535043U /* "CPSI" */
#define PSI_MARKER_FAIL     0x4C494146U /* "FAIL" */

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
    board_init_early();
    board_init_clocks_and_mem();

    /* SDRAM diagnostic marker (no UART needed) */
    wr32(PSI_MARKER_ADDR, PSI_MARKER_CPSI);

    if (load_stage2_slb() != 0) {
        wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
        for (;;) {}
    }

    board_prepare_stage2_jump();

    void (*slb_entry)(void) = (void (*)(void))SLB_ENTRY_ADDR;
    slb_entry();

    for (;;) {}
}
