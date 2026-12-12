#ifndef ONENAND_H
#define ONENAND_H

#include <stdint.h>
#include <stddef.h>

/* Samsung KFM1G16Q2C OneNAND Physical Base Address (EBU Chip Select 0) */
/* VERIFIED: psi_flash.bin uses 0x40000000 as OneNAND base (0x81F58, 0x81A20, 0x8367C) */
#define ONENAND_BASE                    0x40000000U

/* Geometry */
#define ONENAND_PAGE_SIZE               2048U
#define ONENAND_SPARE_SIZE              64U
#define ONENAND_RAW_PAGE_SIZE           (ONENAND_PAGE_SIZE + ONENAND_SPARE_SIZE) /* 2112U */
#define ONENAND_PAGES_PER_BLOCK         64U
#define ONENAND_BLOCK_SIZE              (ONENAND_PAGE_SIZE * ONENAND_PAGES_PER_BLOCK) /* 128 KB */
#define ONENAND_TOTAL_BLOCKS            1024U /* 128 MB */
#define ONENAND_OTP_PAGES               64U

/* NVRAM and Metadata Protection Boundaries (AGENTS.md Section 2) */
#define ONENAND_PROTECTED_BLOCK_START   978U
#define ONENAND_BOOT_FLAG_BLOCK         995U
#define ONENAND_IS_PROTECTED_BLOCK(b)   (((uint32_t)(b)) >= ONENAND_PROTECTED_BLOCK_START && ((uint32_t)(b)) != ONENAND_BOOT_FLAG_BLOCK)
#define ERR_NVRAM_PROTECTED             0xEE01

/* OneNAND Register Offsets (strictly 16-bit halfword access) */
/* Standard Samsung OneNAND register map (KFM1G16Q2C) - NOT individually HW-verified */
#define ONENAND_REG_MANUF_ID            (ONENAND_BASE + 0x1E000U)
#define ONENAND_REG_DEV_ID              (ONENAND_BASE + 0x1E002U)
#define ONENAND_REG_VERSION_ID          (ONENAND_BASE + 0x1E004U)
#define ONENAND_REG_DATA_BUF_SIZE       (ONENAND_BASE + 0x1E006U)
#define ONENAND_REG_BOOT_BUF_SIZE       (ONENAND_BASE + 0x1E008U)
#define ONENAND_REG_BUF_AMOUNT          (ONENAND_BASE + 0x1E00AU)
#define ONENAND_REG_TECH                (ONENAND_BASE + 0x1E00CU)

#define ONENAND_REG_START_ADDR1         (ONENAND_BASE + 0x1E200U) /* Flash Block Address (FBA) */
#define ONENAND_REG_START_ADDR2         (ONENAND_BASE + 0x1E202U) /* BufferRAM / DDP Address */
#define ONENAND_REG_START_ADDR8         (ONENAND_BASE + 0x1E20EU) /* Flash Page Address (FPA: page << 2) */

#define ONENAND_REG_START_BUFFER        (ONENAND_BASE + 0x1E400U) /* BufferRAM Sector Selector */
#define ONENAND_REG_COMMAND             (ONENAND_BASE + 0x1E440U) /* Command Register */
#define ONENAND_REG_SYS_CFG1            (ONENAND_BASE + 0x1E442U) /* System Configuration 1 */
#define ONENAND_SYS_CFG1_NO_ECC         (1U << 8)                 /* 0x0100: Bit 8 = 1 bypasses/disables HW ECC */
#define ONENAND_SYS_CFG1_ECC_MASK       (0xFEFFU)                 /* ~0x0100: Bit 8 = 0 enables internal HW ECC */
#define ONENAND_REG_CTRL_STATUS         (ONENAND_BASE + 0x1E480U) /* Controller Status */
#define ONENAND_REG_INT_STATUS          (ONENAND_BASE + 0x1E482U) /* Interrupt Status */
#define ONENAND_REG_START_BLOCK_ADDRESS (ONENAND_BASE + 0x1E498U) /* Start Block Address for Unlock/Lock (word 0xF24C) */
#define ONENAND_REG_END_BLOCK_ADDRESS   (ONENAND_BASE + 0x1E49AU) /* End Block Address for Unlock/Lock (word 0xF24D) */
#define ONENAND_REG_WP_STATUS           (ONENAND_BASE + 0x1E49CU) /* Write Protection Status (word 0xF24E) */

/* Internal BufferRAM (16-bit halfword access) */
#define ONENAND_DATA_BUFFER_RAM0        (ONENAND_BASE + 0x0400U)  /* 2048 bytes */
#define ONENAND_SPARE_BUFFER_RAM0       (ONENAND_BASE + 0x10020U) /* 64 bytes spare */

/* Commands */
#define ONENAND_CMD_READ_PAGE           0x0000U
#define ONENAND_CMD_PROG_SPARE          0x001AU
#define ONENAND_CMD_PROG_PAGE           0x0080U
#define ONENAND_CMD_ERASE_BLOCK         0x0094U
#define ONENAND_CMD_UNLOCK_BLOCK        0x0023U
#define ONENAND_CMD_UNLOCK              0x0023U
#define ONENAND_CMD_UNLOCK_ALL          0x0027U
#define ONENAND_CMD_LOCK                0x002AU
#define ONENAND_CMD_LOCK_TIGHT          0x002CU
#define ONENAND_CMD_OTP_ACCESS          0x0065U
#define ONENAND_CMD_ERASE               0x0094U
#define ONENAND_CMD_RESET               0x00F0U

/* Write Protection Status Bits (WP_STATUS 0x1E49C) */
#define ONENAND_WP_US                   (1U << 2) /* 0x0004: Unlock Status */
#define ONENAND_WP_LS                   (1U << 1) /* 0x0002: Lock Status */
#define ONENAND_WP_LTS                  (1U << 0) /* 0x0001: Lock-Tight Status */

/* Interrupt Status Bits */
#define ONENAND_INT_MASTER              (1U << 15) /* 0x8000 */
#define ONENAND_INT_READ                (1U << 7)
#define ONENAND_INT_WRITE               (1U << 6)
#define ONENAND_INT_ERASE               (1U << 5)
#define ONENAND_INT_RESET               (1U << 4)

/* Controller Status Bits */
#define ONENAND_STAT_ONGO               (1U << 15) /* 0x8000 */
#define ONENAND_STAT_ERROR_MASK         (1U << 10) /* Uncorrectable ECC or Erase/Prog error (0x0400) */
#define ONENAND_STAT_LOCKED_MASK        (1U << 8)  /* Locked Block Error (0x0100) */

/* Error codes */
#define OFLS_ERR_ERASE_FAIL             2U

/* Driver status codes (write/erase/test path). 0 = success, negative = error.
 * The read path additionally uses ONENAND_ERR_ECC for "uncorrectable ECC,
 * data still returned": ofls4.c matches the literal -4, keep it stable. */
#define ONENAND_ERR_ARG        (-1)
#define ONENAND_ERR_TIMEOUT    (-2)
#define ONENAND_ERR_ECC        (-4) /* read path only; data is still valid */
#define ONENAND_ERR_BAD_BLOCK  (-5) /* erase never verified after all retries */
#define ONENAND_ERR_HW         (-6) /* controller reported an operation error */

/* Bounded erase retry policy (a transient erase error often clears on the
 * next attempt; the block is only declared bad after the last one). */
#define ONENAND_ERASE_MAX_ATTEMPTS      3U

/* Busy-poll timeouts, in loop iterations. open_psi has no calibrated delay
 * source on the RAM path (TIMER0 is only synced by the flash variant), so
 * these are iteration counts, not microseconds. One iteration is one 16-bit
 * MMIO read plus loop overhead, i.e. roughly 0.1 us at an assumed >=100 MHz
 * core clock => the bounds below are ~10..100 ms. They are deliberately
 * generous upper bounds (OneNAND page load/program < 1 ms, block erase ~2 ms),
 * not measured timings: a poll that runs out is reported as an error. */
#define ONENAND_TMO_UNLOCK              100000U
#define ONENAND_TMO_RESET               200000U
#define ONENAND_TMO_OTP_ACCESS          100000U
#define ONENAND_TMO_PAGE_LOAD           500000U
#define ONENAND_TMO_PROGRAM             500000U
#define ONENAND_TMO_ERASE              1000000U

/* Hardware Diagnostic Globals */
extern uint16_t g_onenand_last_ctrl_stat;
extern uint16_t g_onenand_last_int_stat;
extern uint16_t g_onenand_last_wp_stat;

/* Low-level halfword register accessors (defined in onenand_read.c).
 * Split out so the read-only half and the write half share one copy. */
uint16_t onenand_read16(uint32_t addr);
void     onenand_write16(uint32_t addr, uint16_t val);

/* Poll reg until expected_flag is set AND the controller is no longer busy
 * (ONGO clear in CTRL_STATUS). Returns 0 on completion, ONENAND_ERR_TIMEOUT
 * if the flag never settles inside timeout_loops iterations. */
int      onenand_wait_ready(uint32_t reg, uint16_t expected_flag, uint32_t timeout_loops);

/* Function Prototypes (read path: onenand_read.c; write path: onenand_write.c) */
int  onenand_init(void);
void onenand_read_ids(uint16_t *mfr_id, uint16_t *dev_id);
/* Explicit/dangerous: clears the hardware lock of EVERY block including the
 * protected 978-1023 range. Nothing calls it by default - onenand_init() no
 * longer runs it, and erase/program unlock only their target block via
 * onenand_unlock_block(). Kept for diagnostic/manual use. */
int  onenand_unlock_all(void);
int  onenand_unlock_block(uint32_t block);
int  onenand_erase_block(uint32_t block);
int  onenand_write_page_raw(uint32_t block, uint32_t page, const uint8_t *data, const uint8_t *spare);
int  onenand_read_page_raw(uint32_t block, uint32_t page, uint8_t *data, uint8_t *spare);
int  onenand_write_page(uint32_t block, uint32_t page, const uint8_t *data, uint32_t len);
int  onenand_read_page(uint32_t block, uint32_t page, uint8_t *data, uint32_t len);
int  onenand_read_otp_page(uint32_t page, void *dst);
int  onenand_self_test(uint32_t test_block);
int  onenand_test_ecc(uint32_t test_block, uint8_t *spare_out);

#endif /* ONENAND_H */