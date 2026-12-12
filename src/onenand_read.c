/* onenand_read.c - Samsung KFM1G16Q2C OneNAND read path for PMB8815
 *
 * Read-only half of the driver. The flash-resident Stage-1 (psi_flash) links
 * ONLY this file, so the image stored in OneNAND Block 0 physically cannot
 * program or erase anything.
 *
 * Also holds the low-level halfword accessors and the diagnostic globals that
 * both halves use (see onenand_write.c for init/erase/program/test).
 *
 * Strictly uses 16-bit halfword access (ldrh/strh) for all registers and DataRAM.
 * Ported from open_flasher (dwdtoolsrc/flasher/src/onenand.c)
 * OneNAND_BASE = 0x40000000 (VERIFIED from psi_flash.bin disassembly)
 */
#include "onenand.h"

/* Hardware Diagnostic Globals */
uint16_t g_onenand_last_ctrl_stat = 0;
uint16_t g_onenand_last_int_stat  = 0;
uint16_t g_onenand_last_wp_stat   = 0;

uint16_t onenand_read16(uint32_t addr) {
    return *(volatile uint16_t *)addr;
}

void onenand_write16(uint32_t addr, uint16_t val) {
    *(volatile uint16_t *)addr = val;
}

int onenand_wait_ready(uint32_t reg, uint16_t expected_flag, uint32_t timeout_loops) {
    while (timeout_loops--) {
        uint16_t status = onenand_read16(reg);
        if (status & expected_flag) {
            /* The completion flag is set; report success only once the
             * controller has also dropped ONGO (CTRL_STATUS bit 15). Some
             * revisions raise the interrupt while the operation is still
             * draining, so keep polling instead of touching registers while
             * the device is busy. */
            if (!(onenand_read16(ONENAND_REG_CTRL_STATUS) & ONENAND_STAT_ONGO)) {
                return 0;
            }
        }
    }
    return ONENAND_ERR_TIMEOUT;
}

void onenand_read_ids(uint16_t *mfr_id, uint16_t *dev_id) {
    if (mfr_id) *mfr_id = onenand_read16(ONENAND_REG_MANUF_ID);
    if (dev_id) *dev_id = onenand_read16(ONENAND_REG_DEV_ID);
}

int onenand_read_page_raw(uint32_t block, uint32_t page, uint8_t *data, uint8_t *spare) {
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        return ONENAND_ERR_ARG;
    }

    /* 1. Strictly write 0x0000 into START_ADDR2 (0x1E202) first (Die 0 / Single Die) */
    onenand_write16(ONENAND_REG_START_ADDR2, 0x0000);

    /* 2. Set Block Address (FBA) into START_ADDR1 (0x1E200) */
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));

    /* 3. Set Page Address (FPA: page << 2) strictly in START_ADDR8 (0x1E20E) */
    onenand_write16(ONENAND_REG_START_ADDR8, (uint16_t)((page & 0x3F) << 2));

    /* 4. Select BufferRAM 0 (0x0800 = DataRAM 0, all 4 sectors + spare) */
    onenand_write16(ONENAND_REG_START_BUFFER, 0x0800);

    /* 5. Ensure hardware ECC engine is enabled for reading */
    uint16_t cfg = onenand_read16(ONENAND_REG_SYS_CFG1);
    cfg &= ONENAND_SYS_CFG1_ECC_MASK;
    onenand_write16(ONENAND_REG_SYS_CFG1, cfg);

    /* 6. Clear Interrupt status */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);

    /* 7. Issue Load Page Command (0x0000) */
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_READ_PAGE);

    /* 8. Wait for Load Completion (INT_MASTER 0x8000); on timeout return
     * without touching DataRAM (the buffer contents would be stale). */
    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, ONENAND_TMO_PAGE_LOAD) != 0) {
        g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
        g_onenand_last_int_stat  = onenand_read16(ONENAND_REG_INT_STATUS);
        return ONENAND_ERR_TIMEOUT;
    }

    g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
    g_onenand_last_int_stat  = onenand_read16(ONENAND_REG_INT_STATUS);

    /* 8. Read Data from DataRAM 0 (0x40000400) strictly via 16-bit halfword loads */
    if (data != 0) {
        volatile uint16_t *data_ram = (volatile uint16_t *)ONENAND_DATA_BUFFER_RAM0;
        for (uint32_t i = 0; i < (ONENAND_PAGE_SIZE / 2); i++) {
            uint16_t val = data_ram[i];
            data[i * 2]     = (uint8_t)(val & 0xFF);
            data[i * 2 + 1] = (uint8_t)((val >> 8) & 0xFF);
        }
    }

    /* 9. Read Spare from SpareRAM 0 (0x40010020) strictly via 16-bit halfword loads */
    if (spare != 0) {
        volatile uint16_t *spare_ram = (volatile uint16_t *)ONENAND_SPARE_BUFFER_RAM0;
        for (uint32_t i = 0; i < (ONENAND_SPARE_SIZE / 2); i++) {
            uint16_t val = spare_ram[i];
            spare[i * 2]     = (uint8_t)(val & 0xFF);
            spare[i * 2 + 1] = (uint8_t)((val >> 8) & 0xFF);
        }
    }

    /* 10. Check Controller Status for uncorrectable ECC error (bit 10) */
    if (g_onenand_last_ctrl_stat & ONENAND_STAT_ERROR_MASK) {
        return ONENAND_ERR_ECC; /* Uncorrectable ECC error (data still returned) */
    }

    return 0;
}

int onenand_read_page(uint32_t block, uint32_t page, uint8_t *data, uint32_t len) {
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK || !data || len == 0) {
        return ONENAND_ERR_ARG;
    }

    if (len >= ONENAND_PAGE_SIZE) {
        return onenand_read_page_raw(block, page, data, 0);
    }

    /* Static, not on the stack: the agent is single-threaded and callers
     * pass len == ONENAND_PAGE_SIZE today (this branch is for partial
     * reads), but a 2 KiB stack frame here is an unnecessary hazard. */
    static uint8_t buf[ONENAND_PAGE_SIZE];
    int rc = onenand_read_page_raw(block, page, buf, 0);
    if (rc == 0 || rc == ONENAND_ERR_ECC) {
        for (uint32_t i = 0; i < len; i++) {
            data[i] = buf[i];
        }
    }
    return rc;
}

int onenand_read_otp_page(uint32_t page, void *dst) {
    if (page >= ONENAND_OTP_PAGES || dst == 0) {
        return ONENAND_ERR_ARG;
    }

    onenand_write16(ONENAND_REG_START_ADDR1, 0x0000U);
    onenand_write16(ONENAND_REG_START_ADDR2, 0x0000U);
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000U);
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_OTP_ACCESS);

    int rc = 0;
    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, ONENAND_TMO_OTP_ACCESS) != 0) {
        rc = ONENAND_ERR_TIMEOUT;
    }

    if (rc == 0) {
        onenand_write16(ONENAND_REG_START_ADDR2, (uint16_t)((page & 0x3FU) << 2));
        onenand_write16(ONENAND_REG_START_ADDR8, (uint16_t)((page & 0x3FU) << 2));
        onenand_write16(ONENAND_REG_START_BUFFER, 0x0800U);
        onenand_write16(ONENAND_REG_INT_STATUS, 0x0000U);
        onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_READ_PAGE);

        if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_READ, ONENAND_TMO_PAGE_LOAD) != 0) {
            rc = ONENAND_ERR_TIMEOUT;
        }
    }

    uint16_t ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
    if (rc == 0 && (ctrl_stat & ONENAND_STAT_ERROR_MASK)) {
        rc = ONENAND_ERR_ECC; /* data is still returned, as in the read path */
    }

    /* Only expose DataRAM when a load actually completed: after a timeout the
     * buffer holds stale bytes. ECC errors keep the data (same contract as
     * onenand_read_page_raw). */
    if (rc == 0 || rc == ONENAND_ERR_ECC) {
        volatile uint16_t *src16 = (volatile uint16_t *)ONENAND_DATA_BUFFER_RAM0;
        uint8_t *out = (uint8_t *)dst;
        for (uint32_t i = 0; i < (ONENAND_PAGE_SIZE / 2U); i++) {
            uint16_t v = src16[i];
            out[i * 2U]      = (uint8_t)(v & 0xFFU);
            out[i * 2U + 1U] = (uint8_t)((v >> 8) & 0xFFU);
        }
    }

    /* OTP access must always end with a NAND-core reset, even after a failed
     * load; there is nothing left to write afterwards, so the reset-wait
     * result is intentionally not propagated. */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000U);
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_RESET);
    (void)onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_RESET, ONENAND_TMO_RESET);
    return rc;
}
