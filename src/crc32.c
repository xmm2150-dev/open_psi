/* crc32.c - Standard IEEE 802.3 CRC32 implementation (table-driven) */
#include "crc32.h"

static uint32_t s_crc_table[256];
static int s_crc_table_ready = 0;

static void crc32_init_table(void) {
    for (uint32_t i = 0; i < 256U; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1U) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
        }
        s_crc_table[i] = c;
    }
    s_crc_table_ready = 1;
}

uint32_t crc32(const void *data, size_t len) {
    if (!s_crc_table_ready) {
        crc32_init_table();
    }

    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;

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

    return ~crc;
}
