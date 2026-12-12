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

    /* 4-byte unrolled loop. The word is assembled from individual bytes
     * instead of casting `const uint8_t *` to `const uint32_t *`: that cast
     * violated strict aliasing (undefined behaviour at -O2, and GCC could
     * reorder the loads) and made the result depend on the host byte order.
     * Explicit little-endian assembly matches the previous on-target
     * (little-endian ARM) behaviour byte for byte, so the CRC value is
     * unchanged, and it also drops the alignment prologue. */
    while (len >= 4U) {
        uint32_t w = (uint32_t)p[0]
                   | ((uint32_t)p[1] << 8)
                   | ((uint32_t)p[2] << 16)
                   | ((uint32_t)p[3] << 24);
        p += 4U;
        crc ^= w;
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        crc = s_crc_table[crc & 0xFFU] ^ (crc >> 8);
        len -= 4U;
    }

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
