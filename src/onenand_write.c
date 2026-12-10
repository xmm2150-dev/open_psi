/* onenand_write.c - Samsung KFM1G16Q2C OneNAND control/write path for PMB8815
 *
 * Init, unlock, erase, program and the destructive self-tests. This file is
 * NOT linked into psi_flash (Block 0 image), so the flash-resident Stage-1
 * carries no code path that could modify the NAND. It is linked into the
 * RAM-resident agent (psi_ram) and the Stage-2 agents.
 *
 * Strictly uses 16-bit halfword access (ldrh/strh) for all registers and DataRAM.
 * Ported from open_flasher (dwdtoolsrc/flasher/src/onenand.c)
 */
#include "onenand.h"

int onenand_unlock_all(void) {
    /* 1. Set START_BLOCK_ADDRESS (0x1E498) to 0 */
    onenand_write16(ONENAND_REG_START_BLOCK_ADDRESS, 0x0000);

    /* 2. Clear Interrupt status */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);

    /* 3. Send UNLOCK_ALL command (0x0027) into COMMAND (0x1E440) */
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_UNLOCK_ALL);

    /* 4. Wait for INT_MASTER (0x8000) */
    return onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, 100000);
}

int onenand_init(void) {
    /* 1. Probe OneNAND MMIO register base (0x4001E000) */
    volatile uint16_t initial_probe = onenand_read16(ONENAND_REG_MANUF_ID);
    (void)initial_probe;

    /* 2. Issue software reset to OneNAND controller */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_RESET);

    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, 200000) != 0) {
        return -1;
    }

    /* 3. Validate Samsung Manufacturer ID (0x00EC) */
    uint16_t mfr = 0, dev = 0;
    onenand_read_ids(&mfr, &dev);
    if (mfr != 0x00EC) {
        return -2;
    }

    /* 4. Configure SYS_CFG1 (0x1E442): Ensure hardware ECC is enabled (bit 8 = 0) */
    uint16_t cfg = onenand_read16(ONENAND_REG_SYS_CFG1);
    cfg &= ONENAND_SYS_CFG1_ECC_MASK;
    onenand_write16(ONENAND_REG_SYS_CFG1, cfg);

    /* 5. Unlock all blocks globally (UNLOCK_ALL 0x0027) */
    if (onenand_unlock_all() != 0) {
        return -3;
    }

    return 0;
}

int onenand_unlock_block(uint32_t block) {
    if (block >= ONENAND_TOTAL_BLOCKS)
        return -1;

    if (ONENAND_IS_PROTECTED_BLOCK(block))
        return -ERR_NVRAM_PROTECTED;

    /* 1. Set START_BLOCK_ADDRESS (0x1E498) and END_BLOCK_ADDRESS (0x1E49A) */
    onenand_write16(ONENAND_REG_START_BLOCK_ADDRESS, (uint16_t)block);
    onenand_write16(ONENAND_REG_END_BLOCK_ADDRESS, (uint16_t)block);

    /* 2. Clear Interrupt status */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);

    /* 3. Send Unlock command (0x0023) into COMMAND (0x1E440) */
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_UNLOCK);

    /* 4. Wait for INT_MASTER (0x8000) in INT_STATUS */
    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, 100000) != 0) {
        return -1;
    }

    /* 5. Check WP_STATUS (0x1E49C): write block into START_ADDR1 (0x1E200) to select */
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));
    uint16_t wp = onenand_read16(ONENAND_REG_WP_STATUS);
    g_onenand_last_wp_stat = wp;

    /* Verify bit 2 (ONENAND_WP_US = 0x0004) is set */
    if (!(wp & ONENAND_WP_US)) {
        return -2; /* Block still locked */
    }

    return 0;
}

int onenand_erase_block(uint32_t block) {
    /* NVRAM Protection Directives (AGENTS.md Section 2) */
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        return -ERR_NVRAM_PROTECTED;
    }

    if (block >= ONENAND_TOTAL_BLOCKS) {
        return -1;
    }

    /* Check initial WP_STATUS */
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));
    g_onenand_last_wp_stat = onenand_read16(ONENAND_REG_WP_STATUS);

    /* 1. Unlock block before erase */
    int unlock_err = onenand_unlock_block(block);
    if (unlock_err != 0) {
        g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
        g_onenand_last_int_stat = onenand_read16(ONENAND_REG_INT_STATUS);
        onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));
        g_onenand_last_wp_stat = onenand_read16(ONENAND_REG_WP_STATUS);
        return -OFLS_ERR_ERASE_FAIL;
    }

    /* 2. Strictly set START_ADDR2 (0x1E202) to 0x0000 first (Die 0 / Single Die) */
    onenand_write16(ONENAND_REG_START_ADDR2, 0x0000);

    /* 3. Set Block address (FBA) into START_ADDR1 (0x1E200) */
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));

    /* 4. Clear Interrupt status (0x1E482 = 0x0000) */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);

    /* 5. Issue Block Erase Command (0x0094) into COMMAND (0x1E440) */
    onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_ERASE);

    /* 6. Wait for Erase Completion by INT_STATUS (0x8000) */
    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, 1000000) != 0) {
        g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
        g_onenand_last_int_stat = onenand_read16(ONENAND_REG_INT_STATUS);
        onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));
        g_onenand_last_wp_stat = onenand_read16(ONENAND_REG_WP_STATUS);
        return -OFLS_ERR_ERASE_FAIL;
    }

    /* 7. Check Controller Status: bit 10 (0x0400 Erase error) or bit 8 (0x0100 Locked error) */
    g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
    g_onenand_last_int_stat = onenand_read16(ONENAND_REG_INT_STATUS);
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));
    g_onenand_last_wp_stat = onenand_read16(ONENAND_REG_WP_STATUS);

    if ((g_onenand_last_ctrl_stat & 0x0400) || (g_onenand_last_ctrl_stat & 0x0100)) {
        return -OFLS_ERR_ERASE_FAIL;
    }

    return 0;
}

int onenand_write_page_raw(uint32_t block, uint32_t page, const uint8_t *data, const uint8_t *spare) {
    /* NVRAM Protection Directives (AGENTS.md Section 5) */
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        return -ERR_NVRAM_PROTECTED;
    }

    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        return -1;
    }

    /* 1. Strictly set START_ADDR2 (0x1E202) = 0x0000 FIRST (matches EBL line 33930).
     * This selects Die 0 and ensures BufferRAM is properly mapped before memory copy. */
    onenand_write16(ONENAND_REG_START_ADDR2, 0x0000);

    /* 2. Copy Data payload (2048 bytes) into DataRAM 0 (0x40000400) strictly via 16-bit halfwords (matches EBL line 33937) */
    volatile uint16_t *data_ram = (volatile uint16_t *)ONENAND_DATA_BUFFER_RAM0;
    if (data != 0) {
        for (uint32_t i = 0; i < (ONENAND_PAGE_SIZE / 2); i++) {
            uint16_t val = (uint16_t)data[i * 2] | ((uint16_t)data[i * 2 + 1] << 8);
            data_ram[i] = val;
        }
    } else {
        for (uint32_t i = 0; i < (ONENAND_PAGE_SIZE / 2); i++) {
            data_ram[i] = 0xFFFF;
        }
    }

    /* 3. Copy Spare payload (64 bytes) into SpareRAM 0 (0x40010020) strictly via 16-bit halfwords (matches EBL line 33943) */
    volatile uint16_t *spare_ram = (volatile uint16_t *)ONENAND_SPARE_BUFFER_RAM0;
    if (spare != 0) {
        for (uint32_t i = 0; i < (ONENAND_SPARE_SIZE / 2); i++) {
            uint16_t val = (uint16_t)spare[i * 2] | ((uint16_t)spare[i * 2 + 1] << 8);
            spare_ram[i] = val;
        }
    } else {
        for (uint32_t i = 0; i < (ONENAND_SPARE_SIZE / 2); i++) {
            spare_ram[i] = 0xFFFF;
        }
    }

    /* 4. Set Block Address (FBA) into START_ADDR1 (0x1E200) (matches EBL line 33951) */
    onenand_write16(ONENAND_REG_START_ADDR1, (uint16_t)(block & 0x3FF));

    /* 5. Set Page Address (FPA: page << 2) strictly in START_ADDR8 (0x1E20E) (matches EBL line 33954) */
    onenand_write16(ONENAND_REG_START_ADDR8, (uint16_t)((page & 0x3F) << 2));

    /* 6. Select BufferRAM 0 (0x0800 = DataRAM 0, all 4 sectors + spare) (matches EBL line 33957) */
    onenand_write16(ONENAND_REG_START_BUFFER, 0x0800);

    /* 7. Configure Hardware ECC in SYS_CFG1 (0x1E442) (matches EBL lines 33962-33967):
     * For full page programming (data != NULL), bit 8 MUST be cleared (0) so internal
     * hardware ECC generator calculates parity for the 2048 data bytes and writes it into
     * SpareRAM sectors during flash programming.
     * If spare-only programming (data == NULL), bit 8 is set (1) to bypass ECC. */
    uint16_t cfg = onenand_read16(ONENAND_REG_SYS_CFG1);
    if (data != 0) {
        cfg &= ONENAND_SYS_CFG1_ECC_MASK; /* Bit 8 = 0: Enable HW ECC */
    } else {
        cfg |= ONENAND_SYS_CFG1_NO_ECC;    /* Bit 8 = 1: Disable HW ECC for raw spare */
    }
    onenand_write16(ONENAND_REG_SYS_CFG1, cfg);

    /* 8. Clear Interrupt status (matches EBL line 33969) */
    onenand_write16(ONENAND_REG_INT_STATUS, 0x0000);

    /* 9. Issue Command (matches EBL lines 33970-33975):
     * 0x0080 (PROG_PAGE) for full page, 0x001A (PROG_SPARE) for spare only */
    if (data != 0) {
        onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_PROG_PAGE);
    } else {
        onenand_write16(ONENAND_REG_COMMAND, ONENAND_CMD_PROG_SPARE);
    }

    /* 10. Wait for Program Completion (INT_MASTER 0x8000) */
    if (onenand_wait_ready(ONENAND_REG_INT_STATUS, ONENAND_INT_MASTER, 500000) != 0) {
        g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
        g_onenand_last_int_stat  = onenand_read16(ONENAND_REG_INT_STATUS);
        return -2;
    }

    /* 11. Check Controller Status for Program error (bit 10 0x0400 or bit 8 0x0100) */
    g_onenand_last_ctrl_stat = onenand_read16(ONENAND_REG_CTRL_STATUS);
    g_onenand_last_int_stat  = onenand_read16(ONENAND_REG_INT_STATUS);
    if ((g_onenand_last_ctrl_stat & 0x0400) || (g_onenand_last_ctrl_stat & 0x0100)) {
        return -3;
    }

    return 0;
}

int onenand_write_page(uint32_t block, uint32_t page, const uint8_t *data, uint32_t len) {
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        return -ERR_NVRAM_PROTECTED;
    }

    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK || !data || len == 0) {
        return -1;
    }

    if (len == ONENAND_PAGE_SIZE) {
        return onenand_write_page_raw(block, page, data, 0);
    }

    /* Static, not on the stack (see onenand_read_page). */
    static uint8_t buf[ONENAND_PAGE_SIZE];
    uint32_t copy_len = (len > ONENAND_PAGE_SIZE) ? ONENAND_PAGE_SIZE : len;
    for (uint32_t i = 0; i < copy_len; i++) {
        buf[i] = data[i];
    }
    for (uint32_t i = copy_len; i < ONENAND_PAGE_SIZE; i++) {
        buf[i] = 0xFF;
    }

    return onenand_write_page_raw(block, page, buf, 0);
}

/* Static test buffers to prevent stack exhaustion in SYSRAM */
static uint8_t s_test_data[ONENAND_PAGE_SIZE];
static uint8_t s_test_spare[ONENAND_SPARE_SIZE];
static uint8_t s_read_data[ONENAND_PAGE_SIZE];
static uint8_t s_read_spare[ONENAND_SPARE_SIZE];

int onenand_self_test(uint32_t test_block) {
    /* 1. Boundary & Safety Check: protect Boot (0..2) and NVRAM/BBM (>= 978) */
    if (test_block < 3 || test_block >= ONENAND_PROTECTED_BLOCK_START) {
        return -1; /* Forbidden block */
    }

    /* 2. Erase the test block */
    int rc = onenand_erase_block(test_block);
    if (rc != 0) {
        return -2; /* Erase failure */
    }

    /* 3. Prepare data pattern: walking bytes and index mixing */
    for (uint32_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
        s_test_data[i] = (uint8_t)((i ^ (i >> 8) ^ 0x5A) & 0xFF);
    }

    /* 4. Prepare spare pattern: distinct test signature and descriptors */
    for (uint32_t i = 0; i < ONENAND_SPARE_SIZE; i++) {
        s_test_spare[i] = (uint8_t)(0xA5 ^ (i * 7 + 0x33));
    }
    /* Embed distinct ASCII magic in sector 0 spare */
    s_test_spare[0] = 'S';
    s_test_spare[1] = 'P';
    s_test_spare[2] = 'A';
    s_test_spare[3] = 'R';
    s_test_spare[4] = 'T';
    s_test_spare[5] = 'E';
    s_test_spare[6] = 'S';
    s_test_spare[7] = 'T';

    /* 5. Write raw page (page 0 of test_block) with data + spare */
    rc = onenand_write_page_raw(test_block, 0, s_test_data, s_test_spare);
    if (rc != 0) {
        return -3; /* Raw write failure */
    }

    /* 6. Read back raw page */
    rc = onenand_read_page_raw(test_block, 0, s_read_data, s_read_spare);
    if (rc != 0 && rc != -4) {
        return -4; /* Raw read failure */
    }

    /* 7. Verify Data area */
    for (uint32_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
        if (s_read_data[i] != s_test_data[i]) {
            return -5; /* Data mismatch */
        }
    }

    /* 8. Verify Spare area: check user metadata positions (bytes 0..5 of each 16-byte sector).
     * Note: bytes 6..9 are automatically populated with hardware ECC parity by the OneNAND controller. */
    for (uint32_t sec = 0; sec < 4; sec++) {
        uint32_t base = sec * 16;
        for (uint32_t i = 0; i < 6; i++) {
            if (s_read_spare[base + i] != s_test_spare[base + i]) {
                return -6; /* Spare metadata mismatch */
            }
        }
    }

    /* 9. Erase test block again to leave flash clean */
    rc = onenand_erase_block(test_block);
    if (rc != 0) {
        return -7; /* Final erase cleanup failure */
    }

    return 0; /* All checks passed successfully */
}

int onenand_test_ecc(uint32_t test_block, uint8_t *spare_out) {
    /* 1. Boundary & Safety Check: protect Boot (0..2) and NVRAM/BBM (>= 978) */
    if (test_block < 3 || test_block >= ONENAND_PROTECTED_BLOCK_START) {
        return -1; /* Forbidden block */
    }

    /* 2. Erase the test block */
    int rc = onenand_erase_block(test_block);
    if (rc != 0) {
        return -2; /* Erase failure */
    }

    /* 3. Prepare data pattern: walking bytes and index mixing */
    for (uint32_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
        s_test_data[i] = (uint8_t)((i ^ (i >> 8) ^ 0x5A) & 0xFF);
    }

    /* 4. Write page 0 with data != NULL and spare == NULL (all 0xFF initially).
     * onenand_write_page_raw sets SpareRAM0 to all 0xFF, enables HW ECC (SYS_CFG1 &= 0xFEFF),
     * and sends ONENAND_CMD_PROG_PAGE (0x0080).
     * The hardware ECC engine must calculate parity and write it to bytes 6..9 of each sector. */
    rc = onenand_write_page_raw(test_block, 0, s_test_data, 0);
    if (rc != 0) {
        return -3; /* Raw write failure */
    }

    /* 5. Read back raw page including 64 bytes of Spare Area */
    rc = onenand_read_page_raw(test_block, 0, s_read_data, s_read_spare);
    if (rc != 0 && rc != -4) {
        return -4; /* Raw read failure */
    }

    /* 6. Copy 64 bytes of Spare Area to output buffer if provided */
    if (spare_out != 0) {
        for (uint32_t i = 0; i < ONENAND_SPARE_SIZE; i++) {
            spare_out[i] = s_read_spare[i];
        }
    }

    /* 7. Verify Data area */
    for (uint32_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
        if (s_read_data[i] != s_test_data[i]) {
            return -5; /* Data mismatch */
        }
    }

    /* 8. CRITICAL HARDWARE ECC CHECK:
     * Check that the OneNAND hardware ECC engine generated parity!
     * In Samsung KFM1G16Q2C:
     * Main Area ECC: bytes +8, +9, +10 of each 16-byte spare sector
     * Spare Area ECC: bytes +11, +12 of each 16-byte spare sector
     * Parity bytes must NOT remain 0xFF! */
    uint32_t valid_ecc_sectors = 0;
    for (uint32_t sec = 0; sec < 4; sec++) {
        uint32_t base = sec * 16;
        if (s_read_spare[base + 8] != 0xFF || s_read_spare[base + 9] != 0xFF ||
            s_read_spare[base + 10] != 0xFF) {
            valid_ecc_sectors++;
        }
    }

    /* 9. Erase test block again to leave flash clean */
    rc = onenand_erase_block(test_block);
    if (rc != 0) {
        return -7; /* Final erase cleanup failure */
    }

    if (valid_ecc_sectors != 4) {
        return -8; /* Hardware ECC generation failed: parity bytes remained 0xFF */
    }

    return 0; /* All checks passed: HW ECC verified! */
}
