/* dump.c - Memory / Boot ROM / OTP / NAND dump command server.
 * Merged from dwdtoolsrc/ram_dumper into the single Stage-2 agent.
 *
 * Frames (16 bytes packed): magic, addr/block/page, length, checksum
 * where checksum = magic ^ addr ^ length. Responses are raw payload bytes.
 */
#include "agent.h"
#include "onenand.h"
#include "usb.h"

#define MAX_CHUNK_SIZE      2048U

typedef struct __attribute__((packed)) {
    uint32_t magic;     /* "READ", "NAND", "BROM", "OTPR", "PING", "REBT" */
    uint32_t addr;      /* Source address / block / OTP page */
    uint32_t length;    /* Byte count / page index */
    uint32_t checksum;  /* magic ^ addr ^ length */
} dumper_cmd_t;

static uint8_t dump_buf[MAX_CHUNK_SIZE] __attribute__((aligned(4)));

static uint8_t *scratch(void) {
    return dump_buf;
}

static void fill_ff(uint8_t *dst, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        dst[i] = 0xFFU;
    }
}

static void copy_out(uint8_t *dst, const uint8_t *src, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        dst[i] = src[i];
    }
}

void dump_handle(const uint32_t *raw) {
    dumper_cmd_t cmd;

    cmd.magic    = raw[0];
    cmd.addr     = raw[1];
    cmd.length   = raw[2];
    cmd.checksum = raw[3];

    if (cmd.magic == MAGIC_CMD_PING) {
        uint32_t pong = MAGIC_PONG;
        usb_send(&pong, sizeof(pong));
        return;
    }

    if (cmd.checksum != (cmd.magic ^ cmd.addr ^ cmd.length)) {
        return;
    }

    if (cmd.magic == MAGIC_CMD_READ) {
        uint32_t len = cmd.length;
        if (len == 0U) {
            return;
        }
        if (len > MAX_CHUNK_SIZE) {
            len = MAX_CHUNK_SIZE;
        }

        /* One word at a time: a Data Abort turns that word into 0xFFFFFFFF
         * instead of killing the USB session (handy for MMIO scans). */
        uint8_t *dst = scratch();
        for (uint32_t i = 0; i < len; i += 4U) {
            uint32_t v = 0xFFFFFFFFU;
            (void)safe_read32(cmd.addr + i, &v);
            const uint8_t *vb = (const uint8_t *)&v;
            for (uint32_t j = 0; j < 4U && (i + j) < len; j++) {
                dst[i + j] = vb[j];
            }
        }
        usb_send(dst, len);
        return;
    }

    if (cmd.magic == MAGIC_CMD_NAND_READ) {
        uint32_t block = cmd.addr;
        uint32_t page  = cmd.length;

        if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
            return;
        }

        uint8_t *dst = scratch();
        if (agent_ensure_onenand() == 0 &&
            onenand_read_page(block, page, dst, ONENAND_PAGE_SIZE) == 0) {
            usb_send(dst, ONENAND_PAGE_SIZE);
        } else {
            fill_ff(dst, ONENAND_PAGE_SIZE);
            usb_send(dst, ONENAND_PAGE_SIZE);
        }
        return;
    }

    if (cmd.magic == MAGIC_CMD_DUMP_BOOTROM) {
        uint32_t len = cmd.length;
        if (len == 0U) {
            return;
        }
        if (len > MAX_CHUNK_SIZE) {
            len = MAX_CHUNK_SIZE;
        }

        uint8_t *dst = scratch();
        copy_out(dst, (const uint8_t *)cmd.addr, len);
        usb_send(dst, len);
        return;
    }

    if (cmd.magic == MAGIC_CMD_OTP_READ) {
        uint8_t *dst = scratch();
        if (agent_ensure_onenand() != 0 ||
            onenand_read_otp_page(cmd.addr & 0x3FU, dst) != 0) {
            fill_ff(dst, ONENAND_PAGE_SIZE);
        }
        /* OTP access ends with a NAND core reset: force UNLOCK_ALL again. */
        agent_invalidate_onenand();
        usb_send(dst, ONENAND_PAGE_SIZE);
        return;
    }

    if (cmd.magic == MAGIC_CMD_REBOOT) {
        DWC2_DCTL |= 2U; /* soft disconnect */
        for (;;) {
        }
    }
}
