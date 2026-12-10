#ifndef CRC32_H
#define CRC32_H

#include <stdint.h>
#include <stddef.h>

uint32_t crc32(const void *data, size_t len);

/* Incremental CRC32 over the un-finalised internal state (start with
 * 0xFFFFFFFFU, finalise with ~state). Lets callers stream-hash without a
 * second table copy. */
uint32_t crc32_update(uint32_t state, const void *data, size_t len);

/* Advance two independent CRC states over the same bytes in one pass
 * (per-page state and whole-stream state for NAND_WRITE_AT trailers).
 * States are un-finalised, exactly as in crc32_update(). */
void crc32_pair_update(uint32_t page_state, uint32_t total_state,
                       const uint8_t *p, size_t len,
                       uint32_t *page_out, uint32_t *total_out);

#endif /* CRC32_H */
