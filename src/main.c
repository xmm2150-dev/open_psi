/*
 * main.c - Open-source Stage-1 PSI (psi_flash) for PMB8815 / XMM2150 (Samsung GT-S5222)
 *
 * Boots from OneNAND Block 0 (BSR), initializes clocks/SDRAM/EBU, and loads:
 *   1. Open Image (OIMG) from Block 2 Page 0 if valid 'OIMG' header is present
 *      (verifies CRC32, loads payload to load_addr, jumps to entry_addr), OR
 *   2. Fallback: Stock Stage-2 SLB from Block 2 Page 2 (139 pages -> 0x60000000).
 */

#include <stdint.h>
#include "board.h"
#include "onenand.h"
#include "oimg.h"
#include "crc32.h"

/* Fallback Stock Stage-2 SLB layout */
#define SLB_START_BLOCK     2U
#define SLB_START_PAGE      2U
#define SLB_PAGE_COUNT      139U
#define SLB_SDRAM_ADDR      0x60000000U
#define SLB_ENTRY_ADDR      0x60000400U

/* OIMG kernel layout */
#define OIMG_START_BLOCK    2U
#define OIMG_MAX_SIZE       (32U * 1024U * 1024U)
#define SDRAM_BASE          0x60000000U
#define SDRAM_END           0x64000000U

/* SDRAM diagnostic marker (no UART required) */
#define PSI_MARKER_ADDR     0x60070004U
#define PSI_MARKER_CPSI     0x49535043U /* "CPSI" */
#define PSI_MARKER_FAIL     0x4C494146U /* "FAIL" */

static int read_nand_stream(uint32_t start_block, uint32_t start_page,
                            uint32_t skip_first_bytes, uint8_t *dst, uint32_t total_bytes) {
    static uint8_t page_buf[ONENAND_PAGE_SIZE];
    uint32_t block = start_block;
    uint32_t page = start_page;
    uint32_t off = skip_first_bytes;
    uint32_t remaining = total_bytes;

    while (remaining > 0U) {
        if (block >= ONENAND_PROTECTED_BLOCK_START) {
            return -1;
        }
        int rc = onenand_read_page(block, page, page_buf, ONENAND_PAGE_SIZE);
        if (rc != 0 && rc != -4) {
            return -2;
        }
        uint32_t avail = ONENAND_PAGE_SIZE - off;
        uint32_t chunk = (remaining < avail) ? remaining : avail;
        for (uint32_t i = 0U; i < chunk; i++) {
            dst[i] = page_buf[off + i];
        }
        dst += chunk;
        remaining -= chunk;
        off = 0U;
        page++;
        if (page >= ONENAND_PAGES_PER_BLOCK) {
            page = 0U;
            block++;
        }
    }
    return 0;
}

static int try_load_oimg(uint32_t *out_entry) {
    /* Static: keeps a 2 KiB page off the small flash-variant stacks. */
    static uint8_t page0[ONENAND_PAGE_SIZE];
    int rc = onenand_read_page(OIMG_START_BLOCK, 0U, page0, ONENAND_PAGE_SIZE);
    if (rc != 0 && rc != -4) {
        return -1;
    }

    const oimg_header_t *hdr = (const oimg_header_t *)page0;
    if (hdr->magic != OIMG_MAGIC || hdr->version != OIMG_VERSION) {
        return 1; /* Not an OIMG image -> fallback to SLB */
    }
    if (hdr->payload_size == 0U || hdr->payload_size > OIMG_MAX_SIZE) {
        return -2;
    }
    if (hdr->load_addr < SDRAM_BASE || hdr->load_addr >= SDRAM_END ||
        hdr->payload_size > (SDRAM_END - hdr->load_addr)) {
        return -3;
    }
    if (hdr->entry_addr < SDRAM_BASE || hdr->entry_addr >= SDRAM_END) {
        return -4;
    }

    uint8_t *dst = (uint8_t *)hdr->load_addr;
    if (read_nand_stream(OIMG_START_BLOCK, 0U, sizeof(oimg_header_t), dst, hdr->payload_size) != 0) {
        return -5;
    }

    if (crc32(dst, hdr->payload_size) != hdr->crc32) {
        return -6;
    }

    *out_entry = hdr->entry_addr;
    return 0;
}

static int load_stage2_slb(void) {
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

    if (g_board_error != 0U) {
        /* SDRAM may itself be the failure (code 1): only touch the SDRAM
         * marker when the controller came up. The SYSRAM marker word and
         * g_board_error carry the code in every case. */
        if (g_board_error != 1U) {
            wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
        }
        for (;;) {}
    }

    wr32(PSI_MARKER_ADDR, PSI_MARKER_CPSI);

    uint16_t mfr = 0U, dev = 0U;
    onenand_read_ids(&mfr, &dev);
    if (mfr != 0x00ECU) {
        wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
        for (;;) {}
    }

    uint32_t entry_addr = SLB_ENTRY_ADDR;
    int oimg_rc = try_load_oimg(&entry_addr);
    if (oimg_rc < 0) {
        wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
        for (;;) {}
    } else if (oimg_rc > 0) {
        if (load_stage2_slb() != 0) {
            wr32(PSI_MARKER_ADDR, PSI_MARKER_FAIL);
            for (;;) {}
        }
        entry_addr = SLB_ENTRY_ADDR;
    }

    board_prepare_stage2_jump();

    void (*next_entry)(void) = (void (*)(void))entry_addr;
    next_entry();

    for (;;) {}
}
