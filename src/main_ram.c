/*
 * main_ram.c - Open-source Stage-1 PSI RAM (psi_ram replacement) for PMB8815 / GT-S5222
 *
 * Protocol (compatible with openIFWD):
 *   1. Initialize SCU, TCM, SDRAM (0xE49010A0), EBU, Timer, and DWC2 USB (0xE2200000)
 *   2. Send 2-byte readiness token: 0x00 0xAA on EP 0x83
 *   3. Receive 4-byte uint32_le Stage-2 size on EP 0x02
 *   4. Send 2-byte size ACK: 0xCC 0xCC on EP 0x83
 *   5. Receive (size + 1) bytes into SDRAM 0x60000000 (payload + trailing XOR-8)
 *   6. Verify XOR-8 checksum, send 0x17 0xA5 on EP 0x83, jump to 0x60000400
 */

#include <stdint.h>
#include "board.h"
#include "usb.h"

#define STAGE2_LOAD_ADDR    0x60000000U
#define STAGE2_ENTRY_ADDR   0x60000400U
#define STAGE2_MAX_SIZE     0x03000000U /* 48 MB */

static uint8_t compute_xor8(const uint8_t *buf, uint32_t len) {
    uint8_t acc = 0U;
    for (uint32_t i = 0U; i < len; i++) {
        acc ^= buf[i];
    }
    return acc;
}

void psi_ram_main(void) {
    board_init_early();
    board_init_clocks_and_mem();

    if (usb_init() != 0) {
        for (;;) {}
    }

    /* 1. Send PSI readiness token: 0x00 0xAA */
    static const uint8_t ready_tok[2] = { 0x00U, 0xAAU };
    if (usb_send(ready_tok, 2U) != 0) {
        for (;;) {}
    }

    /* 2. Receive 4-byte little-endian Stage-2 size */
    uint8_t sz_buf[4] = { 0U, 0U, 0U, 0U };
    if (usb_recv(sz_buf, 4U) != 0) {
        for (;;) {}
    }
    uint32_t stage2_size = (uint32_t)sz_buf[0] |
                           ((uint32_t)sz_buf[1] << 8) |
                           ((uint32_t)sz_buf[2] << 16) |
                           ((uint32_t)sz_buf[3] << 24);

    if (stage2_size < 0x404U || stage2_size > STAGE2_MAX_SIZE) {
        static const uint8_t err_ack[2] = { 0xFFU, 0xFFU };
        usb_send(err_ack, 2U);
        for (;;) {}
    }

    /* 3. Acknowledge Stage-2 upload request: 0xCC 0xCC */
    static const uint8_t size_ack[2] = { 0xCCU, 0xCCU };
    if (usb_send(size_ack, 2U) != 0) {
        for (;;) {}
    }

    /* 4. Receive Stage-2 payload + 1-byte trailing XOR-8 checksum to SDRAM 0x60000000 */
    uint8_t *dst = (uint8_t *)STAGE2_LOAD_ADDR;
    if (usb_recv(dst, stage2_size + 1U) != 0) {
        for (;;) {}
    }

    uint8_t calc_chk = compute_xor8(dst, stage2_size);
    uint8_t recv_chk = dst[stage2_size];
    if (calc_chk != recv_chk) {
        static const uint8_t bad_chk[2] = { 0xFFU, 0x55U };
        usb_send(bad_chk, 2U);
        for (;;) {}
    }

    /* 5. Send verified handover ACK: 0x17 0xA5 */
    static const uint8_t ok_ack[2] = { 0x17U, 0xA5U };
    if (usb_send(ok_ack, 2U) != 0) {
        for (;;) {}
    }

    /* 6. Hand off execution to Stage-2 at 0x60000400 */
    board_prepare_stage2_jump();

    void (*stage2_entry)(void) = (void (*)(void))STAGE2_ENTRY_ADDR;
    stage2_entry();

    for (;;) {}
}
