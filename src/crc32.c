/* crc32.c - Standard IEEE 802.3 CRC32 implementation (table-driven) */
#include "crc32.h"

static uint32_t s_crc_table[256];
static int s_crc_table_ready = 0;

static void crc32_init_table(void) {
    if (s_crc_table_ready) {
        return;
    }
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1U) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
        }
        s_crc_table[i] = c;
    }
    s_crc_table_ready = 1;
}

uint32_t crc32_update(uint32_t crc, const void *data, size_t len) {
    crc32_init_table();

    const uint8_t *p = (const uint8_t *)data;

    while (len > 0 && (((uintptr_t)p & 3U) != 0U)) {
        crc = s_crc_table[(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
        len--;
    }

    const uint32_t *p32 = (const uint32_t *)p;
    while (len >= 4U) {
        crc ^= *p32++;
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        len -= 4U;
    }

    p = (const uint8_t *)p32;
    while (len > 0) {
        crc = s_crc_table[(crc ^ *p++) & 0xFFU] ^ (crc >> 8);
        len--;
    }

    return crc;
}

uint32_t crc32(const void *data, size_t len) {
    return ~crc32_update(0xFFFFFFFFU, data, len);
}

void crc32_pair_update(uint32_t page_state, uint32_t total_state,
                       const uint8_t *p, size_t len,
                       uint32_t *page_out, uint32_t *total_out) {
    crc32_init_table();
    for (size_t i = 0; i < len; i++) {
        uint8_t b = p[i];
        page_state = s_crc_table[(page_state ^ b) & 0xFFU] ^ (page_state >> 8);
        total_state = s_crc_table[(total_state ^ b) & 0xFFU] ^ (total_state >> 8);
    }
    *page_out = page_state;
    *total_out = total_state;
}
