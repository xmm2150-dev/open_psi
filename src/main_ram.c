/*
 * main_ram.c - All-in-one Stage-1 Open PSI RAM for PMB8815 / GT-S5222
 *
 * Loaded directly by Boot ROM (0x30) to 0x00080000, initializes clocks,
 * SDRAM, EBU, and DWC2 USB (0xE2200000), sends the 16-byte OFLS/RESP/PONG
 * readiness beacon on EP 0x83, and serves both OFLS (flashing) and
 * RDMP (memory / Boot ROM / OTP / NAND dump) commands directly over USB.
 */

#include <stdint.h>
#include "board.h"
#include "usb.h"
#include "onenand.h"
#include "agent.h"

static int g_onenand_ready = 0;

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

void psi_ram_main(void) {
    board_init_early();
    board_init_clocks_and_mem();
    install_abort_handler(0xFFFF0000U);

    /* Stash CP15 MIDR (Main ID) into SDRAM for the host-side `openifwd cpuid`
     * command, which reads it over USB with the RDMP READ command. */
    uint32_t midr;
    __asm__ volatile ("mrc p15, 0, %0, c0, c0, 0" : "=r" (midr));
    *(volatile uint32_t *)0x60070000U = midr;

    if (usb_init() != 0) {
        for (;;) {}
    }

    /* Send 16-byte readiness beacon ('RESP', status=0, version, 'PONG') */
    uint32_t beacon[4];
    beacon[0] = MAGIC_RESP;
    beacon[1] = 0U;
    beacon[2] = AGENT_PROTOCOL_VERSION;
    beacon[3] = MAGIC_PONG;
    if (usb_send(beacon, sizeof(beacon)) != 0) {
        for (;;) {}
    }

    uint32_t cmd[4];
    for (;;) {
        if (usb_recv(cmd, sizeof(cmd)) != 0) {
            continue;
        }
        if (cmd[0] == MAGIC_OFLS_CMD) {
            ofls_handle(cmd);
        } else {
            dump_handle(cmd);
        }
    }
}
