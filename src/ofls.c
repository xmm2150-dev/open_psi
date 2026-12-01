/* ofls.c - OFLS command server merged from open_flasher (dwdtoolsrc/flasher).
 * Frames: magic 'OFLS' (0x534C464F) + cmd/addr/length, 16 bytes packed.
 * Replies: magic 'RESP' (0x50534552) + status/bytes_done/crc32.
 */
#include "agent.h"
#include "onenand.h"
#include "usb.h"
#include "crc32.h"
#include "board.h"

#define PROTOCOL_VERSION    AGENT_PROTOCOL_VERSION

/* Command IDs */
#define CMD_PING            0x01U
#define CMD_FLASH_ID        0x02U
#define CMD_BLOCK_ERASE     0x03U
#define CMD_PAGE_WRITE      0x04U
#define CMD_PAGE_READ       0x05U
#define CMD_RESET           0x06U
#define CMD_TEST_ECC        0x07U
#define CMD_PAGE_READ_RAW   0x08U
#define CMD_PAGE_WRITE_RAW  0x09U
#define CMD_PAGES_WRITE     0x0AU
#define CMD_PAGES_WRITE_RAW 0x0BU
#define CMD_PAGES_READ      0x0CU
#define CMD_PAGES_READ_RAW  0x0DU
#define CMD_RAM_WRITE       0x0EU
#define CMD_RAM_EXEC        0x0FU

/* Scratch buffer for batched page transfers: above code, SP (0x60020000)
 * and CPUID stash (0x60070000). 64 raw pages + 64 B status/CRC trailer. */
#define SDRAM_BATCH_BUF     ((uint8_t *)0x60100000U)

struct __attribute__((packed)) flasher_cmd {
    uint32_t magic;    /* 'OFLS' */
    uint32_t cmd;      /* CMD ID */
    uint32_t addr;     /* OneNAND Block / Target address */
    uint32_t length;   /* Page index, block count, or byte len */
};

struct __attribute__((packed)) flasher_resp {
    uint32_t magic;    /* 'RESP' */
    uint32_t status;   /* 0 = OK, !0 = Error code */
    uint32_t bytes_done;
    uint32_t crc32;
};

/* Statically allocated buffers for 2048-byte page operations */
static uint8_t page_buffer[ONENAND_PAGE_SIZE] __attribute__((aligned(4)));

/* 2048 main + 64 spare, used only to compute the raw-page CRC. */
static uint8_t raw_buffer[ONENAND_RAW_PAGE_SIZE] __attribute__((aligned(4)));

static int ensure_onenand_ready(void) {
    return agent_ensure_onenand();
}

static void handle_pages_read(uint32_t block, uint32_t packed_len, int raw, struct flasher_resp *resp) {
    uint32_t start_page = (packed_len >> 16) & 0xFFFFU;
    uint32_t page_count = packed_len & 0xFFFFU;

    if (block >= ONENAND_TOTAL_BLOCKS || page_count == 0 ||
        page_count > ONENAND_PAGES_PER_BLOCK ||
        start_page > (ONENAND_PAGES_PER_BLOCK - page_count)) {
        resp->status     = 1U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    if (ensure_onenand_ready() != 0) {
        resp->status     = 7U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    uint32_t stride        = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t payload_bytes = page_count * stride;
    uint8_t *status_arr    = SDRAM_BATCH_BUF + payload_bytes;

    for (uint32_t i = 0; i < ONENAND_PAGES_PER_BLOCK; i++) {
        status_arr[i] = 0;
    }

    int any_ecc = 0;
    int any_err = 0;
    for (uint32_t i = 0; i < page_count; i++) {
        uint8_t *dst = SDRAM_BATCH_BUF + i * stride;
        int err = onenand_read_page_raw(block, start_page + i, dst,
                                        raw ? (dst + ONENAND_PAGE_SIZE) : 0);
        if (err == 0) {
            status_arr[i] = 0;
        } else if (err == -4) {
            status_arr[i] = 5;
            any_ecc = 1;
        } else {
            status_arr[i] = 6;
            any_err = 1;
            for (uint32_t j = 0; j < stride; j++) {
                dst[j] = 0xFFU;
            }
        }
    }

    resp->status     = any_err ? 6U : (any_ecc ? 5U : 0U);
    resp->bytes_done = payload_bytes;
    resp->crc32      = crc32(SDRAM_BATCH_BUF, payload_bytes + ONENAND_PAGES_PER_BLOCK);

    usb_send(resp, sizeof(*resp));
    usb_send(SDRAM_BATCH_BUF, payload_bytes + ONENAND_PAGES_PER_BLOCK);
}

static void handle_pages_write(uint32_t block, uint32_t packed_len, int raw, struct flasher_resp *resp) {
    uint32_t start_page = (packed_len >> 16) & 0xFFFFU;
    uint32_t page_count = packed_len & 0xFFFFU;

    if (page_count == 0 || page_count > ONENAND_PAGES_PER_BLOCK ||
        start_page > (ONENAND_PAGES_PER_BLOCK - page_count)) {
        resp->status     = 1U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    uint32_t stride        = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t payload_bytes = page_count * stride;

    /* Always drain Bulk OUT payload (+ 4-byte CRC32 trailer) before error checks */
    if (usb_recv(SDRAM_BATCH_BUF, payload_bytes + 4U) != 0) {
        resp->status     = 3U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    const uint8_t *tr = SDRAM_BATCH_BUF + payload_bytes;
    uint32_t host_crc = (uint32_t)tr[0]
                      | ((uint32_t)tr[1] << 8)
                      | ((uint32_t)tr[2] << 16)
                      | ((uint32_t)tr[3] << 24);

    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        resp->status     = ERR_NVRAM_PROTECTED;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    if (block >= ONENAND_TOTAL_BLOCKS) {
        resp->status     = 1U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    uint32_t calc_crc = crc32(SDRAM_BATCH_BUF, payload_bytes);
    if (calc_crc != host_crc) {
        resp->status     = 8U; /* USB payload CRC mismatch before OneNAND write */
        resp->bytes_done = 0;
        resp->crc32      = calc_crc;
        usb_send(resp, sizeof(*resp));
        return;
    }

    if (ensure_onenand_ready() != 0) {
        resp->status     = 7U;
        resp->bytes_done = 0;
        resp->crc32      = 0;
        usb_send(resp, sizeof(*resp));
        return;
    }

    for (uint32_t i = 0; i < page_count; i++) {
        const uint8_t *src = SDRAM_BATCH_BUF + i * stride;
        int err = onenand_write_page_raw(block, start_page + i, src,
                                         raw ? (src + ONENAND_PAGE_SIZE) : 0);
        if (err != 0) {
            resp->status     = 4U;
            resp->bytes_done = i * stride;
            resp->crc32      = 0;
            usb_send(resp, sizeof(*resp));
            return;
        }
    }

    resp->status     = 0U;
    resp->bytes_done = payload_bytes;
    resp->crc32      = calc_crc;
    usb_send(resp, sizeof(*resp));
}


void ofls_handle(const uint32_t *raw) {
    struct flasher_cmd cmd;
    struct flasher_resp resp;

    cmd.magic  = raw[0];
    cmd.cmd    = raw[1];
    cmd.addr   = raw[2];
    cmd.length = raw[3];

    resp.magic      = MAGIC_RESP;
    resp.status     = 0;
    resp.bytes_done = 0;
    resp.crc32      = 0;

    (void)MAGIC_OFLS_CMD;
    (void)CMD_PING;
        switch (cmd.cmd) {
            case CMD_PING: {
                resp.status     = 0;
                resp.bytes_done = PROTOCOL_VERSION;
                resp.crc32      = MAGIC_PONG;
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_FLASH_ID: {
                int init_err = ensure_onenand_ready();
                uint16_t mfr = 0, dev = 0;
                if (init_err == 0) {
                    onenand_read_ids(&mfr, &dev);
                }
                resp.status     = (init_err == 0 && mfr == 0x00EC) ? 0 : 1;
                resp.bytes_done = ((uint32_t)mfr << 16) | (uint32_t)dev;
                resp.crc32      = 0;
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_BLOCK_ERASE: {
                uint32_t start_block = cmd.addr;
                uint32_t count       = cmd.length;

                if (count == 0) count = 1;

                /* Validate NVRAM protection boundary: allow Block 995 if count == 1 */
                int range_protected = 0;
                if (start_block == ONENAND_BOOT_FLAG_BLOCK && count == 1) {
                    range_protected = 0;
                } else if (start_block >= ONENAND_PROTECTED_BLOCK_START ||
                           (start_block + count) > ONENAND_PROTECTED_BLOCK_START) {
                    range_protected = 1;
                }

                if (range_protected) {
                    resp.status = ERR_NVRAM_PROTECTED;
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                if (ensure_onenand_ready() != 0) {
                    resp.status = 7; /* OneNAND init failure */
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                uint32_t erased = 0;
                int err = 0;
                for (uint32_t b = start_block; b < start_block + count; b++) {
                    err = onenand_erase_block(b);
                    if (err != 0) {
                        break;
                    }
                    erased++;
                }

                if (err == 0) {
                    resp.status = 0;
                    resp.bytes_done = erased;
                    resp.crc32 = 0;
                } else if (err == -ERR_NVRAM_PROTECTED) {
                    resp.status = ERR_NVRAM_PROTECTED;
                    resp.bytes_done = 0;
                    resp.crc32 = 0;
                } else {
                    resp.status = 2; /* OFLS_ERR_ERASE_FAIL */
                    resp.bytes_done = ((uint32_t)g_onenand_last_ctrl_stat << 16) | (uint32_t)g_onenand_last_wp_stat;
                    resp.crc32 = (uint32_t)g_onenand_last_int_stat;
                }
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_PAGE_WRITE: {
                uint32_t block = cmd.addr;
                uint32_t page  = cmd.length;

                /* Receive page payload from host */
                if (usb_recv(page_buffer, ONENAND_PAGE_SIZE) != 0) {
                    resp.status = 3;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                /* Validate NVRAM protection boundary */
                if (ONENAND_IS_PROTECTED_BLOCK(block)) {
                    resp.status = ERR_NVRAM_PROTECTED;
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                if (ensure_onenand_ready() != 0) {
                    resp.status = 7;
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                int err = onenand_write_page(block, page, page_buffer, ONENAND_PAGE_SIZE);
                resp.status     = (err == 0) ? 0 : 4;
                resp.bytes_done = (err == 0) ? ONENAND_PAGE_SIZE : 0;
                resp.crc32      = crc32(page_buffer, ONENAND_PAGE_SIZE);
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_PAGE_READ: {
                uint32_t block = cmd.addr;
                uint32_t page  = cmd.length;

                if (ensure_onenand_ready() != 0) {
                    resp.status     = 7;
                    resp.bytes_done = 0;
                    resp.crc32      = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                int err = onenand_read_page(block, page, page_buffer, ONENAND_PAGE_SIZE);
                uint32_t chk = crc32(page_buffer, ONENAND_PAGE_SIZE);

                if (err == 0 || err == -4) { /* 0 = OK, -4 = Uncorrectable ECC (data still returned) */
                    resp.status     = (err == 0) ? 0 : 5; /* 5 indicates ECC warning */
                    resp.bytes_done = ONENAND_PAGE_SIZE;
                    resp.crc32      = chk;

                    /* 1. Send response header */
                    usb_send(&resp, sizeof(resp));

                    /* 2. Stream page data */
                    usb_send(page_buffer, ONENAND_PAGE_SIZE);
                } else {
                    resp.status     = 6;
                    resp.bytes_done = 0;
                    resp.crc32      = 0;
                    usb_send(&resp, sizeof(resp));
                }
                break;
            }

            case CMD_TEST_ECC: {
                uint32_t test_block = cmd.addr ? cmd.addr : 10U;

                if (ensure_onenand_ready() != 0) {
                    resp.status     = 7;
                    resp.bytes_done = 0;
                    resp.crc32      = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                uint8_t spare_buf[ONENAND_SPARE_SIZE];
                int err = onenand_test_ecc(test_block, spare_buf);

                resp.status     = (err == 0) ? 0 : (uint32_t)(-err);
                resp.bytes_done = ONENAND_SPARE_SIZE;
                resp.crc32      = crc32(spare_buf, ONENAND_SPARE_SIZE);

                /* 1. Send response header */
                usb_send(&resp, sizeof(resp));

                /* 2. Stream 64 bytes of Spare Area dump back to host */
                usb_send(spare_buf, ONENAND_SPARE_SIZE);
                break;
            }

            case CMD_PAGE_READ_RAW: {
                uint32_t block = cmd.addr;
                uint32_t page  = cmd.length;

                if (ensure_onenand_ready() != 0) {
                    resp.status     = 7;
                    resp.bytes_done = 0;
                    resp.crc32      = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                uint8_t spare_buf[ONENAND_SPARE_SIZE];
                int err = onenand_read_page_raw(block, page, page_buffer, spare_buf);

                if (err == 0 || err == -4) {
                    resp.status     = (err == 0) ? 0 : 5; /* 5 indicates ECC warning */
                    resp.bytes_done = ONENAND_RAW_PAGE_SIZE; /* 2112 bytes */

                    /* CRC covers main + spare so the host can validate both. */
                    for (uint32_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
                        raw_buffer[i] = page_buffer[i];
                    }
                    for (uint32_t i = 0; i < ONENAND_SPARE_SIZE; i++) {
                        raw_buffer[ONENAND_PAGE_SIZE + i] = spare_buf[i];
                    }
                    resp.crc32 = crc32(raw_buffer, ONENAND_RAW_PAGE_SIZE);

                    /* 1. Send response header */
                    usb_send(&resp, sizeof(resp));

                    /* 2. Stream 2048 bytes of page data */
                    usb_send(page_buffer, ONENAND_PAGE_SIZE);

                    /* 3. Stream 64 bytes of spare area */
                    usb_send(spare_buf, ONENAND_SPARE_SIZE);
                } else {
                    resp.status     = 6;
                    resp.bytes_done = 0;
                    resp.crc32      = 0;
                    usb_send(&resp, sizeof(resp));
                }
                break;
            }

            case CMD_PAGE_WRITE_RAW: {
                uint32_t block = cmd.addr;
                uint32_t page  = cmd.length;

                if (usb_recv(raw_buffer, ONENAND_RAW_PAGE_SIZE) != 0) {
                    resp.status = 3;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                if (ONENAND_IS_PROTECTED_BLOCK(block)) {
                    resp.status     = ERR_NVRAM_PROTECTED;
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                if (ensure_onenand_ready() != 0) {
                    resp.status     = 7;
                    resp.bytes_done = 0;
                    usb_send(&resp, sizeof(resp));
                    break;
                }

                int err = onenand_write_page_raw(block, page, raw_buffer,
                                                 raw_buffer + ONENAND_PAGE_SIZE);
                resp.status     = (err == 0) ? 0 : 4;
                resp.bytes_done = (err == 0) ? ONENAND_RAW_PAGE_SIZE : 0;
                resp.crc32      = (err == 0) ? crc32(raw_buffer, ONENAND_RAW_PAGE_SIZE) : 0;
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_PAGES_WRITE: {
                handle_pages_write(cmd.addr, cmd.length, 0, &resp);
                break;
            }

            case CMD_PAGES_WRITE_RAW: {
                handle_pages_write(cmd.addr, cmd.length, 1, &resp);
                break;
            }

            case CMD_PAGES_READ: {
                handle_pages_read(cmd.addr, cmd.length, 0, &resp);
                break;
            }

            case CMD_PAGES_READ_RAW: {
                handle_pages_read(cmd.addr, cmd.length, 1, &resp);
                break;
            }

            case CMD_RAM_WRITE: {
                uint32_t target = cmd.addr;
                uint32_t len    = cmd.length;
                if (len == 0U || len > (16U * 1024U * 1024U) ||
                    (target & 3U) != 0U ||
                    target < 0x60000000U || target >= 0x64000000U ||
                    len > (0x64000000U - target)) {
                    resp.status = 1U;
                    usb_send(&resp, sizeof(resp));
                    break;
                }
                if (usb_recv((void *)target, len) != 0) {
                    resp.status = 3U;
                    usb_send(&resp, sizeof(resp));
                    break;
                }
                resp.status     = 0U;
                resp.bytes_done = len;
                resp.crc32      = crc32((const void *)target, len);
                usb_send(&resp, sizeof(resp));
                break;
            }

            case CMD_RAM_EXEC: {
                uint32_t entry = cmd.addr;
                if (!((entry >= 0x60000000U && entry < 0x64000000U) ||
                      (entry >= 0x00080000U && entry < 0x000C0000U))) {
                    resp.status = 1U;
                    usb_send(&resp, sizeof(resp));
                    break;
                }
                resp.status     = 0U;
                resp.bytes_done = entry;
                resp.crc32      = 0U;
                usb_send(&resp, sizeof(resp));
                for (volatile uint32_t d = 0U; d < 100000U; d++) {}
                DWC2_DCTL |= 2U;
                board_prepare_stage2_jump();
                void (*entry_fn)(void) = (void (*)(void))entry;
                entry_fn();
                for (;;) {}
            }

            case CMD_RESET: {
                resp.status     = 0;
                resp.bytes_done = 0;
                resp.crc32      = 0;
                usb_send(&resp, sizeof(resp));

                /* Disconnect USB and loop */
                DWC2_DCTL |= 2;
                while (1) {}
                break;
            }

            default: {
                resp.status = 0xFFFFFFFFU;
                usb_send(&resp, sizeof(resp));
                break;
            }
        }
}
