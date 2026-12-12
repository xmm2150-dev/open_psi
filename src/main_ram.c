/*
 * main_ram.c - All-in-one Stage-1 Open PSI RAM for PMB8815 / GT-S5222
 *
 * Loaded directly by Boot ROM (0x30) to 0x00080000, initializes clocks,
 * SDRAM, EBU, and DWC2 USB (0xE2200000), sends the 16-byte OFLS/RESP/PONG
 * readiness beacon on EP 0x83, and serves OFLS v4 commands (flashing,
 * dumps, jobs) directly over USB. There is no separate SDRAM Stage-2.
 */

#include <stdint.h>
#include "board.h"
#include "usb.h"
#include "onenand.h"
#include "agent.h"

/* SDRAM diagnostic markers, mirroring the flash variant (main.c):
 * 0x60070000 = CP15 MIDR stash (host `cpuid` reads it via MEM_READ),
 * 0x60070004 = 'FAIL' | startup failure code. The same failure code is
 * mirrored to the SYSRAM scratch word board.c uses, which stays valid
 * even when the SDRAM controller itself is the failure (board code 1). */
#define RAM_SDRAM_MIDR_ADDR   0x60070000U
#define RAM_SDRAM_FAIL_ADDR   0x60070004U
#define RAM_SYSRAM_FAIL_ADDR  0x0008E500U /* same scratch as board.c */
#define RAM_FAIL_MAGIC        0x46414900U /* "FAI\0" + code in low byte */

static int g_onenand_ready = 0;

/* Lazy OneNAND init. onenand_init() no longer issues UNLOCK_ALL (0x0027):
 * the first NAND command used to drop the hardware lock of every block,
 * including the protected 978-1023 range. Only erase/program unlock their
 * target block now, so this call is safe on the read path too. */
int agent_ensure_onenand(void) {
    if (!g_onenand_ready) {
        if (onenand_init() != 0) {
            return -1;
        }
        g_onenand_ready = 1;
    }
    return 0;
}

void agent_invalidate_onenand(void) {
    g_onenand_ready = 0;
}

static void ram_startup_fail(uint32_t code) {
    wr32(RAM_SYSRAM_FAIL_ADDR, RAM_FAIL_MAGIC | code);
    if (g_board_error != 1U) {
        /* SDRAM controller is up (or the failure is not in it): the SDRAM
         * marker is safe to touch and is what a memory dump shows first. */
        wr32(RAM_SDRAM_FAIL_ADDR, RAM_FAIL_MAGIC | code);
    }
    for (;;) {}
}

void psi_ram_main(void) {
    board_init_early();
    board_init_clocks_and_mem();

    if (g_board_error != 0U) {
        ram_startup_fail(0xB0U | g_board_error);
    }

    install_abort_handler(0xFFFF0000U);

    /* Stash CP15 MIDR (Main ID) into SDRAM for the host-side `openifwd cpuid`
     * command, which reads it over USB with OFLS v4 MEM_READ. */
    uint32_t midr;
    __asm__ volatile ("mrc p15, 0, %0, c0, c0, 0" : "=r" (midr));
    *(volatile uint32_t *)(uintptr_t)RAM_SDRAM_MIDR_ADDR = midr;

    if (usb_init() != 0) {
        ram_startup_fail(0x10U);
    }

    /* Send 16-byte readiness beacon ('RESP', status=0, version, 'PONG').
     * If the warm session turns out to be unusable, fall back once to a cold
     * re-init: the device re-enumerates and the host retries the handshake. */
    uint32_t beacon[4];
    beacon[0] = MAGIC_RESP;
    beacon[1] = 0U;
    beacon[2] = AGENT_PROTOCOL_VERSION;
    beacon[3] = MAGIC_PONG;
    int beacon_ok = (usb_send(beacon, sizeof(beacon)) == 0);
    if (!beacon_ok) {
        if (usb_recover_cold() == 0) {
            beacon_ok = (usb_send(beacon, sizeof(beacon)) == 0);
        }
    }
    if (!beacon_ok) {
        ram_startup_fail(0x11U);
    }

    /* OFLS v4 only: 32-byte frames dispatched on the magic word. Anything
     * else (legacy v2/v3/RDMP hosts are intentionally unsupported) is
     * dropped after flushing the RX FIFO so the stream stays aligned. */
    static uint32_t cmd_words[OFLS4_HDR_SIZE / 4U];
    for (;;) {
        if (usb_recv(cmd_words, sizeof(cmd_words)) != 0) {
            continue;
        }
        if (cmd_words[0] == MAGIC_OFLS4_CMD) {
            ofls4_handle((ofls4_req_t *)cmd_words);
        } else {
            usb_flush_rx();
        }
    }
}
