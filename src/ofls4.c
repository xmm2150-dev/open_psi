/* ofls4.c - OFLS v4 command server (flashing + dumps + jobs) for open_psi_ram.
 *
 * Clean-break successor of the v2 (ofls.c) and unpublished v3 (ofls3.c)
 * handlers. 32-byte CRC-covered frames, HELLO-negotiated sessions, sequence
 * numbers with an idempotency cache for destructive commands, sliced long
 * operations (BLOCK_ERASE chunks / JOB_*), streaming NAND_READ_AT /
 * NAND_WRITE_AT with ping-pong DMA on the write side, VERIFY_PAGES by CRC
 * list, sparse batch writes, GET_STATS, and the ex-RDMP memory/OTP dumps
 * unified under the same framing. See agent.h for the wire definitions.
 *
 * Payload rules (host must follow exactly):
 *  - reads: response first, payload immediately after (length in bytes_done;
 *    batch reads add the 64-byte per-page status trailer, CRC covers both);
 *  - writes: payload right after the request header, commands that carry a
 *    trailing CRC32 expect it as the last 4 payload bytes. The agent always
 *    receives/drains the announced payload before validating
 *    block/range/CRC, so a rejected write does not desynchronise the Bulk
 *    OUT stream. When the announced length is not protocol-plausible, the
 *    stream cannot be resynchronised: the announced bytes are discarded
 *    exactly while that is bounded (resync_payload(), using the per-chunk
 *    USB timeout), otherwise the RX FIFO is flushed *and the session is
 *    dropped* so the host must re-HELLO instead of silently desyncing. A
 *    bad header CRC or a stale session is the same class - lengths are
 *    untrusted, the FIFO is flushed, the host must re-HELLO.
 *  - BLOCK_ERASE and JOB_CONTINUE(erase) are followed by an 8-byte erase
 *    diagnostic payload {ctrl_status<<16 | wp_status, int_status};
 *  - JOB_STATUS/JOB_START/JOB_CANCEL are followed by a 32-byte job info
 *    payload; JOB_CONTINUE(verify) by 24 bytes {mismatch,ecc,io} bitmaps;
 *  - VERIFY_PAGES is followed by the same 24-byte bitmap payload.
 */
#include "agent.h"
#include "onenand.h"
#include "usb.h"
#include "crc32.h"
#include "board.h"
#include "icu_probe.h"

/* Staging buffers live at the top of SDRAM, outside any plausible kernel
 * load range (the old 0x60100000 spot sat inside the ram-boot load area and
 * corrupted images >1 MiB staged through it). BATCH_BUF and BATCH_BUF2 mark
 * a contiguous 0x22000-byte region each: BATCH_BUF is the single staging
 * buffer used by every payload command, BATCH_BUF2 is only the end marker
 * of that region (the old ping-pong second buffer is gone; the receive path
 * was unified into one usb_recv - see handle_write_at). Each half is large
 * enough for a full raw batch (135232 B) plus a whole WRITE_AT chunk with
 * per-page trailers (135424 B) without spilling into the next half. */
#define BATCH_BUF_ADDR      0x63F00000U
#define BATCH_BUF           ((uint8_t *)BATCH_BUF_ADDR)
#define BATCH_BUF2_ADDR     (BATCH_BUF_ADDR + 0x22000U)
#define BATCH_BUF2          ((uint8_t *)BATCH_BUF2_ADDR)
#define STAGING_END_ADDR    (BATCH_BUF2_ADDR + 0x22000U)

static int staging_overlap(uint32_t target, uint32_t len) {
    uint32_t end = target + len;
    if (end < target) return 1; /* wrap */
    return (target < STAGING_END_ADDR && end > BATCH_BUF_ADDR);
}
#define MAX_PAYLOAD_MAIN    (OFLS4_MAX_BATCH_PAGES * ONENAND_PAGE_SIZE)
#define MAX_PAYLOAD_RAW     (OFLS4_MAX_BATCH_PAGES * ONENAND_RAW_PAGE_SIZE)
#define ERASE_SLICE_MAX     16U
#define IDEM_SLOTS          8U
#define MEM_READ_MAX        65536U
#define OTP_READ_MAX        16U
#define ASYNC_POLL_TIMEOUT  40000000U

/* B15: `1ULL << i` in verify_range() / PAGES_WRITE_SPARSE is only defined
 * for i < 64, so the batch limit must stay inside the bitmap width. */
_Static_assert(OFLS4_MAX_BATCH_PAGES <= 64U,
               "batch page limit must fit the 64-bit mismatch/bitmap words");

/* B14: a worst-case WRITE_AT chunk (data + one CRC32 per page) must fit
 * BATCH_BUF by construction; the old runtime bound check was dead code
 * because the linker-independent constants already guaranteed it. */
_Static_assert(MAX_PAYLOAD_RAW + OFLS4_MAX_BATCH_PAGES * 4U <=
               (BATCH_BUF2_ADDR - BATCH_BUF_ADDR),
               "WRITE_AT staging chunk would spill into BATCH_BUF2");

/* Upper bound on the payload amount resync_payload() is willing to discard
 * for stream resync (matches the historical RAM_WRITE/MEM_WRITE drain
 * bound). Longer claims cannot be drained in bounded time and are not
 * protocol valid, so the session is dropped instead. */
#define DRAIN_HARD_MAX      (16U << 20)

/* The low SYSRAM bank holds the running agent: image, .bss, stacks, DMA
 * scratch (linker_ram.ld ASSERT(< 0x0008D108); SP is at 0x0009FFF0).
 * MEM_WRITE must never target it - see handle_mem_write(). */
#define AGENT_IMAGE_START   0x00080000U
#define AGENT_IMAGE_END     0x000A0000U

/* Session state. */
static uint32_t s_session = 0U;
static uint32_t s_session_counter = 0U;

/* Statistics counters (GET_STATS). */
static uint32_t s_stat_cmds = 0U;
static uint32_t s_stat_erased = 0U;
static uint32_t s_stat_pages_read = 0U;
static uint32_t s_stat_pages_written = 0U;
static uint32_t s_stat_ecc = 0U;
static uint32_t s_stat_io = 0U;
static uint32_t s_stat_jobs_done = 0U;

/* Scratch buffers in SYSRAM (.bss). Batch staging lives in SDRAM. */
static uint8_t s_page[ONENAND_PAGE_SIZE + 4U] __attribute__((aligned(4)));
static uint8_t s_raw[ONENAND_RAW_PAGE_SIZE + 4U] __attribute__((aligned(4)));
static uint8_t s_spare[ONENAND_SPARE_SIZE] __attribute__((aligned(4)));

/* CRC32 pair update lives in crc32.c (crc32_pair_update): one shared table
 * drives crc32(), crc32_update() and the per-page + whole-stream states used
 * by NAND_WRITE_AT trailers. */

/* Division by the raw stride (2112) without libgcc 64-bit helpers.
 *
 * Magic-number division: q = (x * M) >> 41 with M = ceil(2^41 / 2112) =
 * 1041204193 (30 bits, so the UMULL operand fits and the 64-bit product is
 * exact). Correct for EVERY uint32 input: with e = M*2112 - 2^41 = 64,
 * the standard round-up bound e * 2^32 <= 2^41 holds, so the multiplier is
 * provably exact on the whole domain (verified exhaustively over all 2^32
 * inputs on the host, not just sampled).
 *
 * The previous implementation approximated with x>>11 and then corrected
 * with `while ((q + 1U) * 2112U <= x) q++;`. That loop had two fatal
 * properties: the correction was unbounded (up to ~28.4M iterations for
 * x near 0xFFFFFF00), and (q+1U)*2112U is a 32-bit product that wraps.
 * For x = 0xFFFFFFFF the wrapped product kept the condition true forever,
 * so a single 32-byte NAND_WRITE_AT frame with addr = 0xFFFFFFFF hung the
 * agent with no timeout path (USB/DWC2 is not involved in the loop, so
 * only a power cycle recovered it). Callers must also range-check the
 * untrusted frame fields before doing stride arithmetic - see
 * handle_write_at().
 *
 * Cost: one UMULL + shift, branch-free and bounded for any input.
 */
#define DIV_2112_MAGIC 1041204193U /* ceil(2^41 / 2112), 30 bits */
#define DIV_2112_SHIFT 41
static uint32_t div_2112(uint32_t x) {
    return (uint32_t)(((uint64_t)x * (uint64_t)DIV_2112_MAGIC) >> DIV_2112_SHIFT);
}

/* x mod 2112 without a runtime division (no libgcc/aeabi in this image).
 * Derived from the exact quotient above: the product cannot exceed 32 bits
 * because q <= x/2112, so this is branch-free and safe for any input. */
static uint32_t urem_2112(uint32_t x) {
    return x - div_2112(x) * 2112U;
}

/* Global page index of a byte offset for the given stride (no division). */
static uint32_t page_index_of(uint32_t offset, int raw) {
    return raw ? div_2112(offset) : (offset >> 11);
}

/* Global page index for a byte count/offset that may be OUT OF RANGE, used
 * only for sizing a payload drain after a rejected frame. The input is
 * clamped to the chip's byte capacity first, so a hostile frame cannot
 * steer an enormous conversion; correctness for in-range inputs is
 * unchanged because the clamp never triggers below that capacity. */
#define ONENAND_MAX_PAGES_TOTAL \
    (ONENAND_TOTAL_BLOCKS * ONENAND_PAGES_PER_BLOCK) /* 65536 */
static uint32_t page_index_bounded(uint32_t bytes, int raw) {
    uint32_t cap_bytes = ONENAND_MAX_PAGES_TOTAL * (raw ? ONENAND_RAW_PAGE_SIZE
                                                        : ONENAND_PAGE_SIZE);
    return page_index_of((bytes < cap_bytes) ? bytes : cap_bytes, raw);
}

static uint32_t rdle32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wrle32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void wrle64(uint8_t *p, uint64_t v) {
    wrle32(p, (uint32_t)(v & 0xFFFFFFFFU));
    wrle32(p + 4, (uint32_t)(v >> 32));
}

static void byte_copy(void *dst, const void *src, uint32_t len) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0U; i < len; i++) {
        d[i] = s[i];
    }
}

static void fill_byte(void *dst, uint8_t v, uint32_t len) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0U; i < len; i++) {
        d[i] = v;
    }
}

static uint32_t popcount64(uint64_t v) {
    uint32_t n = 0U;
    while (v != 0U) {
        n += (uint32_t)(v & 1U);
        v >>= 1;
    }
    return n;
}

/* B17: every outgoing payload funnels through here. A failed usb_send()
 * used to be dropped silently; count it into the GET_STATS io_errors
 * counter instead (a failed response cannot report its own loss). */
static void send_bytes(const void *buf, uint32_t len) {
    if (usb_send(buf, len) != 0) {
        s_stat_io++;
    }
}

static void send_resp(const ofls4_req_t *req, uint16_t status, uint16_t flags,
                      uint32_t bytes_done, uint32_t progress, uint32_t payload_crc) {
    ofls4_resp_t resp;
    resp.magic = MAGIC_OFLS4_RESP;
    resp.status = status;
    resp.flags = flags;
    resp.seq = req->seq;
    resp.session = req->session;
    resp.bytes_done = bytes_done;
    resp.progress = progress;
    resp.payload_crc = payload_crc;
    resp.hdr_crc = crc32(&resp, OFLS4_HDR_SIZE - 4U);
    send_bytes(&resp, sizeof(resp));
}

/* Receive exactly len payload bytes plus a 4-byte CRC32 trailer.
 * Returns 0 on CRC match, 1 on CRC mismatch, -1 on USB error. */
static int recv_with_trailer(uint8_t *buf, uint32_t len, uint32_t *calc_out) {
    if (usb_recv(buf, len + 4U) != 0) {
        return -1;
    }
    uint32_t calc = crc32(buf, len);
    if (calc_out) {
        *calc_out = calc;
    }
    return (calc == rdle32(buf + len)) ? 0 : 1;
}

/* Drain and discard len bytes (stream resync on rejected writes). */
static int drain_discard(uint32_t len) {
    while (len > 0U) {
        uint32_t chunk = (len > ONENAND_PAGE_SIZE) ? ONENAND_PAGE_SIZE : len;
        if (usb_recv(s_page, chunk) != 0) {
            return -1;
        }
        len -= chunk;
    }
    return 0;
}

/* B2: resynchronise the Bulk OUT stream after a rejected write. `units` of
 * `unit_size` bytes plus `trailer` bytes is the payload claimed by the
 * request header; those fields are untrusted, so the product is range
 * checked before any arithmetic and never overflows. When the claim is
 * bounded and actually arrives (usb_recv() has its own per-chunk USB
 * timeout, so a host that stops sending cannot hang the agent), it is
 * discarded exactly. Otherwise the stream cannot be trusted any more: the
 * RX FIFO is flushed and the session is dropped so the host must re-HELLO
 * instead of silently desyncing every following frame. */
static void resync_payload(uint32_t units, uint32_t unit_size, uint32_t trailer) {
    /* No runtime division here: open_psi links no libgcc/aeabi helpers.
     * __builtin_mul_overflow lowers to umull + compare on ARMv6KZ. */
    uint32_t total = 0U;
    if (unit_size != 0U && trailer <= DRAIN_HARD_MAX &&
        !__builtin_mul_overflow(units, unit_size, &total) &&
        total <= (DRAIN_HARD_MAX - trailer)) {
        if (drain_discard(total + trailer) == 0) {
            return;
        }
    }
    usb_flush_rx();
    s_session = 0U;
}

/* Protected = blocks 978..1023 (with the single-block 995 FUS exception).
 * Returns 0 = allowed, 1 = NVRAM-protected (ERR_NVRAM), 2 = block 995
 * without FLAG_CONFIRM (ERR_ARG): the FUS flag may only be touched by an
 * explicitly consented single-block erase/write. A range that merely spans
 * 995 stays fully protected. */
static int range_protected(uint32_t start, uint32_t count, uint16_t flags) {
    if (count == 1U && start == ONENAND_BOOT_FLAG_BLOCK) {
        return ((flags & OFLS4_FLAG_CONFIRM) != 0U) ? 0 : 2;
    }
    if (start >= ONENAND_PROTECTED_BLOCK_START) {
        return 1;
    }
    if (count > (ONENAND_PROTECTED_BLOCK_START - start)) {
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Idempotency cache for destructive commands.                         */
/* ------------------------------------------------------------------ */
typedef struct {
    int valid;
    uint32_t cmd;
    uint32_t seq;
    uint32_t session;
    uint32_t addr;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t payload_crc;
    uint16_t req_flags;
    uint16_t status;
    uint16_t flags;
    uint32_t bytes_done;
    uint32_t progress;
    uint32_t resp_payload_crc;
    uint32_t diag0;
    uint32_t diag1;
    uint64_t res[3];
    uint32_t job_info[8]; /* JOB_START snapshot for cache replays */
} idem_t;

static idem_t s_idem[IDEM_SLOTS];
static uint32_t s_idem_next = 0U;

static void idem_clear_all(void) {
    for (uint32_t i = 0U; i < IDEM_SLOTS; i++) {
        s_idem[i].valid = 0;
    }
}

/* Match by session+seq+cmd. Returns 1 on an exact hit (fields copied to
 * *hit), 2 when the seq was reused with different parameters, else 0. */
static int idem_lookup(const ofls4_req_t *req, uint32_t payload_crc, idem_t *hit) {
    int conflict = 0;
    for (uint32_t i = 0U; i < IDEM_SLOTS; i++) {
        const idem_t *e = &s_idem[i];
        if (!e->valid) continue;
        if (e->session != req->session || e->seq != req->seq) continue;
        if (e->cmd == (uint32_t)req->cmd && e->addr == req->addr &&
            e->arg0 == req->arg0 && e->arg1 == req->arg1 &&
            e->payload_crc == payload_crc && e->req_flags == req->flags) {
            if (hit) {
                hit->valid = e->valid;
                hit->cmd = e->cmd;
                hit->seq = e->seq;
                hit->session = e->session;
                hit->addr = e->addr;
                hit->arg0 = e->arg0;
                hit->arg1 = e->arg1;
                hit->payload_crc = e->payload_crc;
                hit->req_flags = e->req_flags;
                hit->status = e->status;
                hit->flags = e->flags;
                hit->bytes_done = e->bytes_done;
                hit->progress = e->progress;
                hit->resp_payload_crc = e->resp_payload_crc;
                hit->diag0 = e->diag0;
                hit->diag1 = e->diag1;
                hit->res[0] = e->res[0];
                hit->res[1] = e->res[1];
                hit->res[2] = e->res[2];
                for (uint32_t k = 0U; k < 8U; k++) {
                    hit->job_info[k] = e->job_info[k];
                }
            }
            return 1;
        }
        conflict = 1;
    }
    return conflict ? 2 : 0;
}

static void idem_store(const ofls4_req_t *req, uint32_t payload_crc, uint16_t status,
                       uint16_t flags, uint32_t bytes_done, uint32_t progress,
                       uint32_t resp_payload_crc, uint32_t diag0, uint32_t diag1,
                       const uint64_t *res) {
    idem_t *e = &s_idem[s_idem_next % IDEM_SLOTS];
    s_idem_next++;
    e->valid = 1;
    e->cmd = (uint32_t)req->cmd;
    e->seq = req->seq;
    e->session = req->session;
    e->addr = req->addr;
    e->arg0 = req->arg0;
    e->arg1 = req->arg1;
    e->payload_crc = payload_crc;
    e->req_flags = req->flags;
    e->status = status;
    e->flags = flags;
    e->bytes_done = bytes_done;
    e->progress = progress;
    e->resp_payload_crc = resp_payload_crc;
    e->diag0 = diag0;
    e->diag1 = diag1;
    if (res) {
        e->res[0] = res[0];
        e->res[1] = res[1];
        e->res[2] = res[2];
    } else {
        e->res[0] = e->res[1] = e->res[2] = 0U;
    }
}

/* Attach a JOB_START info snapshot to the entry idem_store just wrote.
 * Call immediately after idem_store() for JOB_START so a replayed start
 * returns the originally created job's info, not the current job's. */
static void idem_attach_job_info(const uint32_t info[8]) {
    if (s_idem_next == 0U) return;
    idem_t *e = &s_idem[(s_idem_next - 1U) % IDEM_SLOTS];
    if (!e->valid) return;
    for (uint32_t k = 0U; k < 8U; k++) {
        e->job_info[k] = info[k];
    }
}

/* Answer a request from a cache hit. Caller sends any follow-up payload
 * (erase diag / verify bitmaps) from the hit entry as documented. */
static void send_cached(const ofls4_req_t *req, const idem_t *hit) {
    send_resp(req, hit->status, (uint16_t)(hit->flags | OFLS4_RESP_CACHED),
              hit->bytes_done, hit->progress, hit->resp_payload_crc);
}

/* ------------------------------------------------------------------ */
/* Erase helpers                                                       */
/* ------------------------------------------------------------------ */
static uint32_t erase_diag0(void) {
    return ((uint32_t)g_onenand_last_ctrl_stat << 16) | (uint32_t)g_onenand_last_wp_stat;
}

static uint32_t erase_diag1(void) {
    return (uint32_t)g_onenand_last_int_stat;
}

static void send_erase_diag(const idem_t *hit) {
    uint32_t diag[2];
    diag[0] = hit ? hit->diag0 : erase_diag0();
    diag[1] = hit ? hit->diag1 : erase_diag1();
    send_bytes(diag, sizeof(diag));
}

/* Erase `count` blocks starting at `start` (caller validated range).
 * Returns an OFLS4 status; *erased_out gets the completed count. */
static uint16_t erase_slice(uint32_t start, uint32_t count, uint32_t *erased_out) {
    *erased_out = 0U;
    if (agent_ensure_onenand() != 0) {
        return OFLS4_ERR_NAND_INIT;
    }
    for (uint32_t b = 0U; b < count; b++) {
        int err = onenand_erase_block(start + b);
        if (err != 0) {
            return (err == -(int)ERR_NVRAM_PROTECTED) ? OFLS4_ERR_NVRAM : OFLS4_ERR_ERASE;
        }
        (*erased_out)++;
        s_stat_erased++;
    }
    return OFLS4_OK;
}

/* ------------------------------------------------------------------ */
/* Jobs (single active job; sliced execution via JOB_CONTINUE)        */
/* ------------------------------------------------------------------ */
#define JOB_TYPE_ERASE  OFLS4_JOB_ERASE
#define JOB_TYPE_VERIFY OFLS4_JOB_VERIFY

typedef struct {
    int valid;
    uint32_t type;
    uint32_t raw; /* FLAG_RAW captured at JOB_START (verify jobs) */
    uint32_t state;
    uint32_t id;
    uint32_t start_addr;   /* erase: start block; verify: start block */
    uint32_t start_page;   /* verify only */
    uint32_t total;        /* blocks (erase) or pages (verify) */
    uint32_t done;
    uint32_t cur_block;
    uint32_t cur_page;
    uint32_t mismatch_count;
    uint32_t err_status;
    uint32_t last_slice; /* pages in the last executed VERIFY slice (retry drain/cache) */
    uint16_t flags;      /* request flags captured at JOB_START (FUS/CONFIRM gating) */
} job_t;

static job_t s_job;
static uint32_t s_job_counter = 0U;

static void job_reset(void) {
    s_job.valid = 0;
    s_job.type = 0U;
    s_job.raw = 0U;
    s_job.state = 0U;
    s_job.id = 0U;
    s_job.start_addr = 0U;
    s_job.start_page = 0U;
    s_job.total = 0U;
    s_job.done = 0U;
    s_job.cur_block = 0U;
    s_job.cur_page = 0U;
    s_job.mismatch_count = 0U;
    s_job.err_status = 0U;
    s_job.last_slice = 0U;
    s_job.flags = 0U;
}

static void send_job_info(void) {
    uint32_t info[8];
    info[0] = s_job.id;
    info[1] = s_job.state;
    info[2] = s_job.done;
    info[3] = s_job.total;
    info[4] = s_job.cur_block;
    info[5] = s_job.cur_page;
    info[6] = s_job.mismatch_count;
    info[7] = s_job.err_status;
    send_bytes(info, sizeof(info));
}

static void job_respond(const ofls4_req_t *req, uint16_t status) {
    uint16_t flags = OFLS4_RESP_DONE;
    if (s_job.valid && s_job.state == OFLS4_JOBSTATE_RUNNING) {
        flags = OFLS4_RESP_MORE;
    }
    send_resp(req, status, flags, s_job.done, s_job.cur_block, s_job.id);
}

/* ------------------------------------------------------------------ */
/* Page helpers                                                        */
/* ------------------------------------------------------------------ */
static int read_page_into(uint32_t block, uint32_t page, int raw, uint8_t *dst) {
    if (raw) {
        int err = onenand_read_page_raw(block, page, dst, dst + ONENAND_PAGE_SIZE);
        return err;
    }
    return onenand_read_page(block, page, dst, ONENAND_PAGE_SIZE);
}

static int write_page_from(uint32_t block, uint32_t page, int raw, const uint8_t *src) {
    if (raw) {
        return onenand_write_page_raw(block, page, src, src + ONENAND_PAGE_SIZE);
    }
    return onenand_write_page(block, page, src, ONENAND_PAGE_SIZE);
}

/* Verify `count` pages starting at global page `gpage0` against the expected
 * CRC list at exp_bytes (count little-endian u32). Fills bitmaps + count. */
static void verify_range(uint32_t gpage0, uint32_t count, const uint8_t *exp_bytes,
                         int raw, uint64_t *mis_out, uint64_t *ecc_out, uint64_t *io_out,
                         uint32_t *mis_count_out) {
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint8_t *stage = raw ? s_raw : s_page;
    *mis_out = 0U;
    *ecc_out = 0U;
    *io_out = 0U;
    *mis_count_out = 0U;
    for (uint32_t i = 0U; i < count; i++) {
        uint32_t gp = gpage0 + i;
        uint32_t block = gp / ONENAND_PAGES_PER_BLOCK;
        uint32_t page = gp % ONENAND_PAGES_PER_BLOCK;
        int err = read_page_into(block, page, raw, stage);
        if (err == -4) {
            *ecc_out |= (1ULL << i);
            s_stat_ecc++;
        } else if (err != 0) {
            *io_out |= (1ULL << i);
            *mis_out |= (1ULL << i);
            (*mis_count_out)++;
            s_stat_io++;
            continue;
        }
        if (crc32(stage, stride) != rdle32(exp_bytes + (size_t)i * 4U)) {
            *mis_out |= (1ULL << i);
            (*mis_count_out)++;
        }
    }
}

static void send_verify_result(const uint64_t *res) {
    uint8_t out[24];
    wrle64(out, res[0]);
    wrle64(out + 8, res[1]);
    wrle64(out + 16, res[2]);
    send_bytes(out, sizeof(out));
}

static uint16_t verify_status(const uint64_t *res) {
    if (res[2] != 0U) {
        return OFLS4_ERR_IO;
    }
    if (res[0] != 0U) {
        return OFLS4_ERR_MISMATCH;
    }
    if (res[1] != 0U) {
        return OFLS4_ERR_ECC;
    }
    return OFLS4_OK;
}

/* ------------------------------------------------------------------ */
/* Command handlers                                                    */
/* ------------------------------------------------------------------ */
static void handle_hello(ofls4_req_t *req) {
    if (req->session == 0U || req->session != s_session) {
        s_session_counter++;
        if (s_session_counter == 0U) {
            s_session_counter = 1U;
        }
        /* Mix in the DWC2 SOF frame number (DSTS[21:8], free-running from
         * host SOFs) so a rebooted agent does not reissue the same session
         * ids (stale-host frames must not collide). TIMER0_REG is a
         * control/status register, not a running timer -- do not use it. */
        s_session = ((rd32(0xE2200808U) >> 8) & 0x3FFFU) ^
                    (s_session_counter * 0x9E3779B9U);
        if (s_session == 0U) {
            s_session = 1U;
        }
        job_reset();
        idem_clear_all();
    }
    req->session = s_session;

    ofls4_hello_info_t info;
    info.version = AGENT_PROTOCOL_VERSION;
    info.features = OFLS4_CAP_HDR_CRC32 | OFLS4_CAP_SEQ | OFLS4_CAP_IDEMPOTENT |
                    OFLS4_CAP_BATCH | OFLS4_CAP_STREAM_AT | OFLS4_CAP_VERIFY |
                    OFLS4_CAP_SPARSE | OFLS4_CAP_JOBS | OFLS4_CAP_STATS |
                    OFLS4_CAP_MEM | OFLS4_CAP_OTP | OFLS4_CAP_MMIO_WRITE |
                    OFLS4_CAP_ICU_PROBE;
    info.max_batch_pages = OFLS4_MAX_BATCH_PAGES;
    info.max_payload = MAX_PAYLOAD_RAW;
    info.header_size = OFLS4_HDR_SIZE;
    info.response_size = OFLS4_HDR_SIZE;
    info.batch_buf_bytes = MAX_PAYLOAD_RAW + ONENAND_PAGES_PER_BLOCK + 4U;
    info.session_id = s_session;

    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, (uint32_t)sizeof(info),
              info.max_payload, info.features);
    send_bytes(&info, sizeof(info));
}

static void handle_block_erase(ofls4_req_t *req) {
    uint32_t start = req->addr;
    uint32_t count = req->arg1 ? req->arg1 : 1U;
    uint32_t slice = (count > ERASE_SLICE_MAX) ? ERASE_SLICE_MAX : count;

    idem_t hit;
    int lk = idem_lookup(req, 0U, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        send_erase_diag(&hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, start, 0U);
        send_erase_diag(NULL);
        return;
    }
    if (start >= ONENAND_TOTAL_BLOCKS || slice > (ONENAND_TOTAL_BLOCKS - start)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, start, 0U);
        send_erase_diag(NULL);
        return;
    }
    int prot = range_protected(start, slice, req->flags);
    if (prot != 0) {
        /* 2 = block 995 (FUS) without FLAG_CONFIRM. */
        send_resp(req, (prot == 2) ? OFLS4_ERR_ARG : OFLS4_ERR_NVRAM, 0U, 0U, start, 0U);
        send_erase_diag(NULL);
        return;
    }
    uint32_t erased = 0U;
    uint16_t st = erase_slice(start, slice, &erased);
    uint16_t flags = (erased < count) ? OFLS4_RESP_MORE : OFLS4_RESP_DONE;
    if (st == OFLS4_OK && erased < count) {
        flags = OFLS4_RESP_MORE;
    }
    send_resp(req, st, flags, erased, start + erased, 0U);
    send_erase_diag(NULL);
    if (st == OFLS4_OK) {
        idem_store(req, 0U, st, flags, erased, start + erased, 0U,
                   erase_diag0(), erase_diag1(), NULL);
    }
}

static void handle_page_write(ofls4_req_t *req, int raw) {
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint8_t *buf = raw ? s_raw : s_page;
    uint32_t calc = 0U;
    int rc = recv_with_trailer(buf, stride, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t block = req->addr;
    uint32_t page = req->arg0;
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, calc);
        return;
    }
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        send_resp(req, OFLS4_ERR_NVRAM, 0U, 0U, 0U, calc);
        return;
    }
    /* B4: block 995 (FUS flag) is outside ONENAND_IS_PROTECTED_BLOCK and may
     * only be written with explicit FLAG_CONFIRM consent. */
    if (block == ONENAND_BOOT_FLAG_BLOCK && (req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, calc);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, 0U, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, 0U, calc);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, calc);
        return;
    }
    int err = write_page_from(block, page, raw, buf);
    uint16_t st = (err == 0) ? OFLS4_OK : OFLS4_ERR_WRITE;
    uint32_t done = (err == 0) ? stride : 0U;
    uint32_t prog = block * ONENAND_PAGES_PER_BLOCK + page;
    if (err == 0) {
        s_stat_pages_written++;
    }
    send_resp(req, st, OFLS4_RESP_DONE, done, prog, calc);
    if (st == OFLS4_OK) {
        idem_store(req, calc, st, OFLS4_RESP_DONE, done, prog, calc, 0U, 0U, NULL);
    }
}

static void handle_page_read(ofls4_req_t *req, int raw) {
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t block = req->addr;
    uint32_t page = req->arg0;
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, 0U);
        return;
    }
    int err;
    if (raw) {
        err = onenand_read_page_raw(block, page, s_raw, s_raw + ONENAND_PAGE_SIZE);
    } else {
        err = onenand_read_page(block, page, s_page, ONENAND_PAGE_SIZE);
    }
    if (err != 0 && err != -4) {
        s_stat_io++;
        send_resp(req, OFLS4_ERR_IO, 0U, 0U, 0U, 0U);
        return;
    }
    const uint8_t *data = raw ? s_raw : s_page;
    if (err == -4) {
        s_stat_ecc++;
    }
    s_stat_pages_read++;
    uint32_t crc = crc32(data, stride);
    send_resp(req, (err == 0) ? OFLS4_OK : OFLS4_ERR_ECC, OFLS4_RESP_DONE,
              stride, block * ONENAND_PAGES_PER_BLOCK + page, crc);
    send_bytes(data, stride);
}

static void handle_pages_write(ofls4_req_t *req, int raw) {
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t block = req->addr;
    uint32_t start = req->arg0;
    uint32_t count = req->arg1;
    uint32_t payload = count * stride;

    int range_ok = (count >= 1U && count <= OFLS4_MAX_BATCH_PAGES &&
                    start <= (ONENAND_PAGES_PER_BLOCK - count));
    if (!range_ok) {
        /* Drain the announced payload (count*stride + CRC32) or drop the
         * session: `payload` may already have wrapped for a bogus count. */
        resync_payload(count, stride, 4U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t calc = 0U;
    int rc = recv_with_trailer(BATCH_BUF, payload, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, 0U, 0U);
        return;
    }
    if (block >= ONENAND_TOTAL_BLOCKS) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, calc);
        return;
    }
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        send_resp(req, OFLS4_ERR_NVRAM, 0U, 0U, 0U, calc);
        return;
    }
    /* B4: block 995 (FUS flag) is outside ONENAND_IS_PROTECTED_BLOCK and may
     * only be written with explicit FLAG_CONFIRM consent. */
    if (block == ONENAND_BOOT_FLAG_BLOCK && (req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, calc);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, 0U, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, 0U, calc);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, calc);
        return;
    }
    uint32_t i = 0U;
    for (i = 0U; i < count; i++) {
        const uint8_t *src = BATCH_BUF + (size_t)i * stride;
        int err = write_page_from(block, start + i, raw, src);
        if (err != 0) {
            send_resp(req, OFLS4_ERR_WRITE, 0U, i * stride,
                      block * ONENAND_PAGES_PER_BLOCK + start + i, calc);
            return;
        }
        s_stat_pages_written++;
    }
    uint32_t prog = block * ONENAND_PAGES_PER_BLOCK + start + count;
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, payload, prog, calc);
    idem_store(req, calc, OFLS4_OK, OFLS4_RESP_DONE, payload, prog, calc, 0U, 0U, NULL);
}

static void handle_pages_write_sparse(ofls4_req_t *req) {
    int raw = (req->flags & OFLS4_FLAG_RAW) != 0U;
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t block = req->addr;
    uint32_t start = req->arg0;
    /* arg1 packs count (low 16) and present-page count (high 16) so the
     * whole payload length is known from the header and can be received
     * in ONE usb_recv: splitting the stream (e.g. an 8-byte bitmap read
     * followed by the data) loses the remainder of the USB packet that
     * straddles the split, because DWC2 DMA stops at the programmed
     * transfer size mid-packet. */
    uint32_t count = req->arg1 & 0xFFFFU;
    uint32_t present = (req->arg1 >> 16) & 0xFFFFU;

    if (present > OFLS4_MAX_BATCH_PAGES) {
        /* Announced wire payload is 8 (bitmap) + present*stride + CRC32. */
        resync_payload(present, stride, 12U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t data_bytes = present * stride;
    uint32_t total = 8U + data_bytes + 4U;
    if (usb_recv(BATCH_BUF, total) != 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, 0U, 0U);
        return;
    }
    uint64_t bitmap = (uint64_t)rdle32(BATCH_BUF) | ((uint64_t)rdle32(BATCH_BUF + 4) << 32);
    int range_ok = (count >= 1U && count <= OFLS4_MAX_BATCH_PAGES &&
                    start <= (ONENAND_PAGES_PER_BLOCK - count) &&
                    block < ONENAND_TOTAL_BLOCKS &&
                    popcount64(bitmap) == present);
    if (count < 64U && (bitmap >> count) != 0U) {
        range_ok = 0;
    }
    if (!range_ok) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t calc = crc32(BATCH_BUF, 8U + data_bytes);
    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        send_resp(req, OFLS4_ERR_NVRAM, 0U, 0U, 0U, calc);
        return;
    }
    /* B4: sparse writes into the FUS block need explicit FLAG_CONFIRM. */
    if (block == ONENAND_BOOT_FLAG_BLOCK && (req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, calc);
        return;
    }
    if (calc != rdle32(BATCH_BUF + 8U + data_bytes)) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, 0U, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, 0U, calc);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, calc);
        return;
    }
    uint32_t src_off = 8U;
    for (uint32_t i = 0U; i < count; i++) {
        if ((bitmap & (1ULL << i)) == 0U) {
            continue;
        }
        int err = write_page_from(block, start + i, raw, BATCH_BUF + src_off);
        if (err != 0) {
            send_resp(req, OFLS4_ERR_WRITE, 0U, src_off - 8U,
                      block * ONENAND_PAGES_PER_BLOCK + start + i, calc);
            return;
        }
        s_stat_pages_written++;
        src_off += stride;
    }
    uint32_t prog = block * ONENAND_PAGES_PER_BLOCK + start + count;
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, data_bytes, prog, calc);
    idem_store(req, calc, OFLS4_OK, OFLS4_RESP_DONE, data_bytes, prog, calc, 0U, 0U, NULL);
}
static void handle_pages_read(ofls4_req_t *req, int raw) {
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t block = req->addr;
    uint32_t start = req->arg0;
    uint32_t count = req->arg1;
    if (block >= ONENAND_TOTAL_BLOCKS || count == 0U || count > OFLS4_MAX_BATCH_PAGES ||
        start > (ONENAND_PAGES_PER_BLOCK - count)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t payload = count * stride;
    uint8_t *status_arr = BATCH_BUF + payload;
    for (uint32_t i = 0U; i < ONENAND_PAGES_PER_BLOCK; i++) {
        status_arr[i] = 0U;
    }
    int any_ecc = 0;
    int any_err = 0;
    for (uint32_t i = 0U; i < count; i++) {
        uint8_t *dst = BATCH_BUF + (size_t)i * stride;
        int err = read_page_into(block, start + i, raw, dst);
        s_stat_pages_read++;
        if (err == 0) {
            status_arr[i] = 0U;
        } else if (err == -4) {
            status_arr[i] = 5U;
            any_ecc = 1;
            s_stat_ecc++;
        } else {
            status_arr[i] = 6U;
            any_err = 1;
            s_stat_io++;
            fill_byte(dst, 0xFFU, stride);
        }
    }
    uint32_t total = payload + ONENAND_PAGES_PER_BLOCK;
    uint32_t crc = crc32(BATCH_BUF, total);
    uint16_t st = any_err ? OFLS4_ERR_IO : (any_ecc ? OFLS4_ERR_ECC : OFLS4_OK);
    send_resp(req, st, OFLS4_RESP_DONE, payload,
              block * ONENAND_PAGES_PER_BLOCK + start + count, crc);
    send_bytes(BATCH_BUF, total);
}

static void handle_ram_write(ofls4_req_t *req) {
    uint32_t target = req->addr;
    uint32_t len = req->arg1;
    if (len == 0U || len > MAX_PAYLOAD_MAIN) {
        /* Announced payload is len + CRC32; drain exactly or drop the
         * session when the claim is out of the trusted range. */
        resync_payload(len, 1U, 4U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, 0U);
        return;
    }
    uint32_t calc = 0U;
    int rc = recv_with_trailer(BATCH_BUF, len, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, target, 0U);
        return;
    }
    if ((target & 3U) != 0U || target < 0x60000000U || target >= 0x64000000U ||
        len > (0x64000000U - target)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, calc);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, target, calc);
        return;
    }
    if (staging_overlap(target, len)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, target, calc);
        return;
    }
    byte_copy((void *)(uintptr_t)target, BATCH_BUF, len);
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, len, target, calc);
    idem_store(req, calc, OFLS4_OK, OFLS4_RESP_DONE, len, target, calc, 0U, 0U, NULL);
}

static void handle_ram_exec(ofls4_req_t *req) {
    uint32_t entry = req->addr;
    if (!((entry >= 0x60000000U && entry < 0x64000000U) ||
          (entry >= 0x00080000U && entry < 0x000C0000U))) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, entry, 0U);
        return;
    }
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, entry, entry, 0U);
    for (volatile uint32_t d = 0U; d < 100000U; d++) {
    }
    DWC2_DCTL |= 2U;
    board_prepare_stage2_jump();
    void (*entry_fn)(void) = (void (*)(void))(uintptr_t)entry;
    entry_fn();
    for (;;) {
    }
}

static void handle_test_ecc(ofls4_req_t *req) {
    if ((req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, req->addr, 0U);
        return;
    }
    if (req->addr < 3U || req->addr >= ONENAND_PROTECTED_BLOCK_START) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, req->addr, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, req->addr, 0U);
        return;
    }
    int err = onenand_test_ecc(req->addr, s_spare);
    /* Map internal test stages to OFLS statuses (raw -err would collide
     * with unrelated codes: -3 write -> ERR_USB, -5 mismatch -> ERR_ECC...).
     * Payload (bytes_done=64) is only promised on success. */
    uint16_t st = OFLS4_OK;
    switch (err) {
        case 0:   st = OFLS4_OK; break;
        case -1:  st = OFLS4_ERR_ARG; break;
        case -2:  st = OFLS4_ERR_ERASE; break;
        case -3:  st = OFLS4_ERR_WRITE; break;
        case -4:  st = OFLS4_ERR_IO; break;
        case -5:  st = OFLS4_ERR_MISMATCH; break;
        case -7:  st = OFLS4_ERR_ERASE; break;
        case -8:  st = OFLS4_ERR_ECC; break;
        default:  st = OFLS4_ERR_IO; break;
    }
    if (st == OFLS4_OK) {
        uint32_t crc = crc32(s_spare, ONENAND_SPARE_SIZE);
        send_resp(req, st, OFLS4_RESP_DONE, ONENAND_SPARE_SIZE, req->addr, crc);
        send_bytes(s_spare, ONENAND_SPARE_SIZE);
    } else {
        send_resp(req, st, OFLS4_RESP_DONE, 0U, req->addr, 0U);
    }
}

static void handle_read_at(ofls4_req_t *req) {
    int raw = (req->flags & OFLS4_FLAG_RAW) != 0U;
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t max_payload = raw ? MAX_PAYLOAD_RAW : MAX_PAYLOAD_MAIN;
    uint32_t total_logical = ONENAND_TOTAL_BLOCKS * ONENAND_PAGES_PER_BLOCK * stride;
    uint32_t offset = req->addr;
    uint32_t len = req->arg1;
    if (len == 0U || len > max_payload || offset > total_logical ||
        len > (total_logical - offset)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, offset, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, offset, 0U);
        return;
    }
    uint32_t gpage = raw ? div_2112(offset) : (offset >> 11);
    uint32_t in_page = offset - gpage * stride;
    uint32_t pos = 0U;
    int any_ecc = 0;
    int any_err = 0;
    uint8_t *stage = raw ? s_raw : s_page;
    while (pos < len) {
        uint32_t seg = stride - in_page;
        if (seg > (len - pos)) {
            seg = len - pos;
        }
        uint32_t block = gpage / ONENAND_PAGES_PER_BLOCK;
        uint32_t page = gpage % ONENAND_PAGES_PER_BLOCK;
        int err = read_page_into(block, page, raw, stage);
        s_stat_pages_read++;
        if (err == -4) {
            any_ecc = 1;
            s_stat_ecc++;
            byte_copy(BATCH_BUF + pos, stage + in_page, seg);
        } else if (err != 0) {
            any_err = 1;
            s_stat_io++;
            fill_byte(BATCH_BUF + pos, 0xFFU, seg);
        } else {
            byte_copy(BATCH_BUF + pos, stage + in_page, seg);
        }
        pos += seg;
        in_page = 0U;
        gpage++;
    }
    uint32_t crc = crc32(BATCH_BUF, len);
    uint16_t st = any_err ? OFLS4_ERR_IO : (any_ecc ? OFLS4_ERR_ECC : OFLS4_OK);
    send_resp(req, st, OFLS4_RESP_DONE, len, offset + len, crc);
    send_bytes(BATCH_BUF, len);
}

static void handle_write_at(ofls4_req_t *req) {
    int raw = (req->flags & OFLS4_FLAG_RAW) != 0U;
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    uint32_t max_payload = raw ? MAX_PAYLOAD_RAW : MAX_PAYLOAD_MAIN;
    uint32_t total_logical = ONENAND_TOTAL_BLOCKS * ONENAND_PAGES_PER_BLOCK * stride;
    uint32_t offset = req->addr;
    uint32_t len = req->arg1;
    uint32_t seg_len = stride + 4U;

    /* Trusted-bound check FIRST, before any stride arithmetic.
     *
     * offset/len come straight from an untrusted frame. The old code ran
     * page_index_of() on them (page_index_of(len) even on a byte count)
     * before validating anything, so a bogus frame drove the offset
     * conversion with an arbitrary 32-bit value. Keep the ordering
     * "validate, then compute": every use of div_2112()/page_index_of()
     * below is fed only by fields that already passed this gate.
     *
     * Page alignment is tested with a remainder, not a division: the image
     * links no libgcc/aeabi helpers, so a runtime `%` on a variable stride
     * would pull in __aeabi_uidivmod. For the raw stride the remainder
     * comes from urem_2112() (magic-number based, exact for any uint32);
     * for the main stride it is a mask, because 2048 is a power of two. */
    uint32_t off_rem = raw ? urem_2112(offset) : (offset & 2047U);
    uint32_t len_rem = raw ? urem_2112(len) : (len & 2047U);

    int basic_ok = (len >= stride && len <= max_payload && len_rem == 0U &&
                    off_rem == 0U && offset <= total_logical &&
                    len <= (total_logical - offset));
    if (!basic_ok) {
        /* The host announces page segments (+1 for a partial page). Its
         * claim is untrusted, so resync_payload() range-checks the drain
         * size with __builtin_mul_overflow before touching the FIFO; if the
         * claim is implausible the session is dropped instead of guessing.
         * The segment count is derived with the same bounded helpers, so no
         * unvalidated field reaches an arithmetic loop or a division. */
        uint32_t segs = page_index_bounded(len, raw) +
                        ((len_rem != 0U) ? 1U : 0U);
        resync_payload(segs, seg_len, 0U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, offset, 0U);
        return;
    }

    uint32_t gpage0 = page_index_of(offset, raw); /* offset is now validated */
    uint32_t npages = page_index_of(len, raw);    /* len is now validated */

    /* Protected-range precheck across every covered block (B4: block 995,
     * the FUS flag, additionally needs FLAG_CONFIRM and is not covered by
     * ONENAND_IS_PROTECTED_BLOCK). */
    uint32_t first_block = gpage0 / ONENAND_PAGES_PER_BLOCK;
    uint32_t last_gpage = gpage0 + npages - 1U;
    uint32_t last_block = last_gpage / ONENAND_PAGES_PER_BLOCK;
    for (uint32_t b = first_block; b <= last_block; b++) {
        if (ONENAND_IS_PROTECTED_BLOCK(b)) {
            resync_payload(npages, seg_len, 0U);
            send_resp(req, OFLS4_ERR_NVRAM, 0U, 0U, offset, 0U);
            return;
        }
    }
    if (first_block <= ONENAND_BOOT_FLAG_BLOCK && ONENAND_BOOT_FLAG_BLOCK <= last_block &&
        (req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        resync_payload(npages, seg_len, 0U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, offset, 0U);
        return;
    }

    /* Receive the whole chunk in ONE usb_recv into the staging buffer.
     * (The previous ping-pong per-page receives split the Bulk OUT stream
     * at seg_len boundaries that are not MPS multiples: DWC2 DMA stops
     * at the programmed transfer size mid-packet and the remainder of
     * that packet is lost, desyncing every following page.) The chunk
     * always fits BATCH_BUF - see the _Static_assert at the top; the old
     * runtime bound check here was unreachable dead code. */
    uint32_t total_wire = len + npages * 4U;
    if (usb_recv(BATCH_BUF, total_wire) != 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, offset, 0U);
        return;
    }

    /* Validate pass: per-page trailer CRCs + running total (single-pass
     * dual CRC). Nothing is programmed before the whole chunk checks out,
     * and an idempotent replay is detected here before programming. */
    uint32_t crc_state = 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < npages; i++) {
        const uint8_t *seg = BATCH_BUF + (size_t)i * seg_len;
        uint32_t page_state = 0xFFFFFFFFU;
        uint32_t new_total = crc_state;
        crc32_pair_update(page_state, crc_state, seg, stride, &page_state, &new_total);
        crc_state = new_total;
        uint32_t calc = ~page_state;
        if (calc != rdle32(seg + stride)) {
            send_resp(req, OFLS4_ERR_CRC, 0U, i * stride, offset + i * stride, calc);
            return;
        }
    }
    uint32_t total_crc = ~crc_state;

    idem_t hit;
    int lk = idem_lookup(req, total_crc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, offset, total_crc);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, offset, total_crc);
        return;
    }

    /* Program pass from the staging buffer. */
    for (uint32_t i = 0U; i < npages; i++) {
        const uint8_t *seg = BATCH_BUF + (size_t)i * seg_len;
        uint32_t gp = gpage0 + i;
        uint32_t block = gp / ONENAND_PAGES_PER_BLOCK;
        uint32_t page = gp % ONENAND_PAGES_PER_BLOCK;
        int err = write_page_from(block, page, raw, seg);
        if (err != 0) {
            send_resp(req, OFLS4_ERR_WRITE, 0U, i * stride, offset + i * stride, total_crc);
            return;
        }
        s_stat_pages_written++;
    }
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, len, offset + len, total_crc);
    idem_store(req, total_crc, OFLS4_OK, OFLS4_RESP_DONE, len, offset + len,
               total_crc, 0U, 0U, NULL);
}

static void handle_mem_read(ofls4_req_t *req) {
    uint32_t addr = req->addr;
    uint32_t len = req->arg1;
    /* The response reports addr + len as progress, and the loop below forms
     * addr + i. Reject a wrapping range before touching any MMIO address. */
    if (len == 0U || len > MEM_READ_MAX || len > (0xFFFFFFFFU - addr)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, addr, 0U);
        return;
    }
    uint32_t aborts = 0U;
    uint32_t word = 0xFFFFFFFFU;
    uint32_t word_addr = 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < len; i++) {
        uint32_t a = addr + i;
        uint32_t wa = a & ~3U;
        if (wa != word_addr) {
            word = 0xFFFFFFFFU;
            if (safe_read32(wa, &word) != 0) {
                aborts++;
                word = 0xFFFFFFFFU;
            }
            word_addr = wa;
        }
        BATCH_BUF[i] = (uint8_t)((word >> ((a & 3U) * 8U)) & 0xFFU);
    }
    if (aborts != 0U) {
        s_stat_io += aborts;
    }
    uint32_t crc = crc32(BATCH_BUF, len);
    send_resp(req, aborts ? OFLS4_ERR_IO : OFLS4_OK, OFLS4_RESP_DONE, len, addr + len, crc);
    send_bytes(BATCH_BUF, len);
}

static void handle_mem_write(ofls4_req_t *req) {
    uint32_t target = req->addr;
    uint32_t len = req->arg1;
    if (len == 0U || len > MAX_PAYLOAD_MAIN) {
        /* Announced payload is len + CRC32; drain exactly or drop the
         * session when the claim is out of the trusted range. */
        resync_payload(len, 1U, 4U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, 0U);
        return;
    }
    uint32_t calc = 0U;
    int rc = recv_with_trailer(BATCH_BUF, len, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, target, 0U);
        return;
    }
    int in_sdram = (target >= 0x60000000U && target < 0x64000000U &&
                    len <= (0x64000000U - target));
    /* Upper SYSRAM bank only (0x000A0000..0x000BFFFF); [AGENT_IMAGE_START,
     * AGENT_IMAGE_END) holds the running agent, .bss, stacks, and DMA bounce. */
    int in_sysram = (target >= AGENT_IMAGE_END && target < 0x000C0000U &&
                     len <= (0x000C0000U - target));
    if (!in_sdram && !in_sysram) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, calc);
        return;
    }
    if (staging_overlap(target, len)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, target, calc);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, target, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, target, calc);
        return;
    }
    byte_copy((void *)(uintptr_t)target, BATCH_BUF, len);
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, len, target + len, calc);
    idem_store(req, calc, OFLS4_OK, OFLS4_RESP_DONE, len, target + len, calc, 0U, 0U, NULL);
}

static void handle_verify_pages(ofls4_req_t *req) {
    int raw = (req->flags & OFLS4_FLAG_RAW) != 0U;
    uint32_t block = req->addr;
    uint32_t start = req->arg0;
    uint32_t count = req->arg1;
    uint32_t list_bytes = count * 4U;
    if (block >= ONENAND_TOTAL_BLOCKS || count == 0U || count > OFLS4_MAX_BATCH_PAGES ||
        start > (ONENAND_PAGES_PER_BLOCK - count)) {
        if (count >= 1U && count <= 4096U) {
            (void)drain_discard(list_bytes + 4U);
        } else {
            usb_flush_rx();
        }
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, 0U, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        (void)drain_discard(list_bytes + 4U);
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, 0U, 0U);
        return;
    }
    uint32_t calc = 0U;
    int rc = recv_with_trailer(BATCH_BUF, list_bytes, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, 0U, 0U);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, 0U, calc);
        return;
    }
    uint64_t res[3];
    uint32_t mis_count = 0U;
    verify_range(block * ONENAND_PAGES_PER_BLOCK + start, count, BATCH_BUF, raw,
                 &res[0], &res[1], &res[2], &mis_count);
    uint8_t res_bytes[24];
    wrle64(res_bytes, res[0]);
    wrle64(res_bytes + 8, res[1]);
    wrle64(res_bytes + 16, res[2]);
    uint32_t result_crc = crc32(res_bytes, sizeof(res_bytes));
    send_resp(req, verify_status(res), OFLS4_RESP_DONE, mis_count,
              block * ONENAND_PAGES_PER_BLOCK + start + count, result_crc);
    send_verify_result(res);
}

static void handle_get_stats(ofls4_req_t *req) {
    ofls4_stats_t st;
    st.cmd_count = s_stat_cmds;
    st.erase_blocks = s_stat_erased;
    st.pages_read = s_stat_pages_read;
    st.pages_written = s_stat_pages_written;
    st.ecc_warnings = s_stat_ecc;
    st.io_errors = s_stat_io;
    st.jobs_done = s_stat_jobs_done;
    st.session_id = s_session;
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, (uint32_t)sizeof(st), 0U,
              crc32(&st, sizeof(st)));
    send_bytes(&st, sizeof(st));
}

static void handle_otp_read(ofls4_req_t *req) {
    uint32_t page = req->addr;
    uint32_t count = req->arg1 ? req->arg1 : 1U;
    if (page >= ONENAND_OTP_PAGES || count > OTP_READ_MAX ||
        count > (ONENAND_OTP_PAGES - page)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, page, 0U);
        return;
    }
    if (agent_ensure_onenand() != 0) {
        send_resp(req, OFLS4_ERR_NAND_INIT, 0U, 0U, page, 0U);
        return;
    }
    uint32_t total = count * ONENAND_PAGE_SIZE;
    int any_err = 0;
    for (uint32_t i = 0U; i < count; i++) {
        uint8_t *dst = BATCH_BUF + (size_t)i * ONENAND_PAGE_SIZE;
        if (onenand_read_otp_page(page + i, dst) != 0) {
            any_err = 1;
            s_stat_io++;
            fill_byte(dst, 0xFFU, ONENAND_PAGE_SIZE);
        }
    }
    /* OTP access ends in a NAND core reset: force re-init on next use. */
    agent_invalidate_onenand();
    uint32_t crc = crc32(BATCH_BUF, total);
    send_resp(req, any_err ? OFLS4_ERR_IO : OFLS4_OK, OFLS4_RESP_DONE,
              total, page + count, crc);
    send_bytes(BATCH_BUF, total);
}

static void handle_job_start(ofls4_req_t *req) {
    idem_t hit;
    int lk = idem_lookup(req, 0U, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        send_bytes(hit.job_info, sizeof(hit.job_info));
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, 0U, 0U);
        return;
    }
    if (s_job.valid && s_job.state == OFLS4_JOBSTATE_RUNNING) {
        send_resp(req, OFLS4_ERR_BUSY, 0U, s_job.done, s_job.cur_block, s_job.id);
        return;
    }
    uint32_t type = req->arg0 & 0xFFFFU;
    uint32_t start_page = (req->arg0 >> 16) & 0xFFFFU;
    uint32_t total = req->arg1;
    int ok = 0;
    if (type == JOB_TYPE_ERASE) {
        ok = (total >= 1U && req->addr < ONENAND_TOTAL_BLOCKS &&
              total <= (ONENAND_TOTAL_BLOCKS - req->addr));
    } else if (type == JOB_TYPE_VERIFY) {
        uint32_t pages_left = (ONENAND_TOTAL_BLOCKS - req->addr) * ONENAND_PAGES_PER_BLOCK;
        ok = (total >= 1U && req->addr < ONENAND_TOTAL_BLOCKS && start_page < 64U &&
              total <= pages_left && total <= (pages_left - start_page));
    }
    if (!ok) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, req->addr, 0U);
        return;
    }
    if (type == JOB_TYPE_ERASE) {
        int prot = range_protected(req->addr, total, req->flags);
        if (prot != 0) {
            /* 2 = block 995 (FUS) without FLAG_CONFIRM. */
            send_resp(req, (prot == 2) ? OFLS4_ERR_ARG : OFLS4_ERR_NVRAM, 0U, 0U, req->addr, 0U);
            return;
        }
    }
    s_job_counter++;
    if (s_job_counter == 0U) {
        s_job_counter = 1U;
    }
    s_job.valid = 1;
    s_job.type = type;
    s_job.raw = (req->flags & OFLS4_FLAG_RAW) != 0U ? 1U : 0U;
    s_job.state = OFLS4_JOBSTATE_RUNNING;
    s_job.id = s_job_counter;
    s_job.start_addr = req->addr;
    s_job.start_page = start_page;
    s_job.total = total;
    s_job.done = 0U;
    s_job.cur_block = req->addr;
    s_job.cur_page = start_page;
    s_job.mismatch_count = 0U;
    s_job.err_status = 0U;
    s_job.flags = req->flags;

    job_respond(req, OFLS4_OK);
    send_job_info();
    idem_store(req, 0U, OFLS4_OK, OFLS4_RESP_MORE, 0U, req->addr, s_job.id, 0U, 0U, NULL);
    {
        uint32_t snap[8];
        snap[0] = s_job.id;
        snap[1] = s_job.state;
        snap[2] = s_job.done;
        snap[3] = s_job.total;
        snap[4] = s_job.cur_block;
        snap[5] = s_job.cur_page;
        snap[6] = s_job.mismatch_count;
        snap[7] = s_job.err_status;
        idem_attach_job_info(snap);
    }
}

static int job_find(ofls4_req_t *req) {
    return s_job.valid && s_job.id == req->arg0;
}

static void handle_job_status(ofls4_req_t *req) {
    if (!job_find(req)) {
        send_resp(req, OFLS4_ERR_NOT_FOUND, 0U, 0U, 0U, 0U);
        return;
    }
    job_respond(req, OFLS4_OK);
    send_job_info();
}

static void handle_job_cancel(ofls4_req_t *req) {
    if (!job_find(req)) {
        send_resp(req, OFLS4_ERR_NOT_FOUND, 0U, 0U, 0U, 0U);
        return;
    }
    if (s_job.state == OFLS4_JOBSTATE_RUNNING) {
        s_job.state = OFLS4_JOBSTATE_CANCELLED;
    }
    job_respond(req, OFLS4_OK);
    send_job_info();
}

static void handle_job_continue(ofls4_req_t *req) {
    if (!job_find(req)) {
        /* A verify payload may already be in flight; drop whatever is in
         * the RX FIFO so the next frame starts aligned. The host must
         * re-HELLO/re-establish the job after NOT_FOUND. */
        usb_flush_rx();
        send_resp(req, OFLS4_ERR_NOT_FOUND, 0U, 0U, 0U, 0U);
        return;
    }

    if (s_job.type == JOB_TYPE_ERASE) {
        /* Cache check BEFORE the state check: a lost response for the
         * final slice must replay from cache (with its diag), not fall
         * through to the generic OK below. */
        idem_t hit;
        int lk = idem_lookup(req, 0U, &hit);
        if (lk == 1) {
            send_cached(req, &hit);
            send_erase_diag(&hit);
            return;
        }
        if (lk == 2) {
            send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, s_job.done, s_job.cur_block, s_job.id);
            send_erase_diag(NULL);
            return;
        }
        if (s_job.state != OFLS4_JOBSTATE_RUNNING) {
            job_respond(req, OFLS4_OK);
            send_erase_diag(NULL);
            return;
        }
        uint32_t remaining = s_job.total - s_job.done;
        uint32_t slice = (remaining > ERASE_SLICE_MAX) ? ERASE_SLICE_MAX : remaining;
        int prot = range_protected(s_job.cur_block, slice, s_job.flags);
        if (prot != 0) {
            /* The job was started with the flags it carries, so a 995 without
             * FLAG_CONFIRM (prot == 2) is an argument-level rejection. */
            uint16_t st_prot = (prot == 2) ? OFLS4_ERR_ARG : OFLS4_ERR_NVRAM;
            s_job.state = OFLS4_JOBSTATE_ERROR;
            s_job.err_status = st_prot;
            send_resp(req, st_prot, 0U, s_job.done, s_job.cur_block, s_job.id);
            send_erase_diag(NULL);
            return;
        }
        uint32_t erased = 0U;
        uint16_t st = erase_slice(s_job.cur_block, slice, &erased);
        s_job.done += erased;
        s_job.cur_block += erased;
        if (st != OFLS4_OK) {
            s_job.state = OFLS4_JOBSTATE_ERROR;
            s_job.err_status = st;
        } else if (s_job.done >= s_job.total) {
            s_job.state = OFLS4_JOBSTATE_DONE;
            s_stat_jobs_done++;
        }
        uint16_t flags = (s_job.state == OFLS4_JOBSTATE_DONE) ? OFLS4_RESP_DONE : OFLS4_RESP_MORE;
        send_resp(req, st, flags, s_job.done, s_job.cur_block, s_job.id);
        send_erase_diag(NULL);
        if (st == OFLS4_OK) {
            idem_store(req, 0U, st, flags, s_job.done, s_job.cur_block, s_job.id,
                       erase_diag0(), erase_diag1(), NULL);
        }
        return;
    }

    /* VERIFY job: payload is the expected-CRC list for the next slice.
     * The payload is drained and the idempotency cache is consulted
     * BEFORE the state check, so a retry of the final slice (same seq,
     * job now DONE) replays the cached response + bitmap instead of
     * being flushed and answered with a bare OK. The slice size for a
     * retry of a finished job comes from last_slice. */
    {
        uint32_t remaining = s_job.total - s_job.done;
        uint32_t slice = (s_job.state == OFLS4_JOBSTATE_RUNNING)
            ? ((remaining > OFLS4_MAX_BATCH_PAGES) ? OFLS4_MAX_BATCH_PAGES : remaining)
            : s_job.last_slice;
        if (slice == 0U) {
            usb_flush_rx();
            job_respond(req, OFLS4_OK);
            return;
        }
        if (s_job.state == OFLS4_JOBSTATE_RUNNING) {
            s_job.last_slice = slice;
        }
        uint32_t list_bytes = slice * 4U;
        uint32_t calc = 0U;
        int rc = recv_with_trailer(BATCH_BUF, list_bytes, &calc);
        if (rc < 0) {
            send_resp(req, OFLS4_ERR_USB, 0U, s_job.done, s_job.cur_block, s_job.id);
            return;
        }
        if (rc == 1) {
            send_resp(req, OFLS4_ERR_CRC, 0U, s_job.done, s_job.cur_block, s_job.id);
            return;
        }
        idem_t hit;
        int lk = idem_lookup(req, calc, &hit);
        if (lk == 1) {
            send_cached(req, &hit);
            send_verify_result(hit.res);
            return;
        }
        if (lk == 2) {
            send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, s_job.done, s_job.cur_block, s_job.id);
            return;
        }
        if (s_job.state != OFLS4_JOBSTATE_RUNNING) {
            /* Drained and not a cache replay: a fresh continue on a
             * finished job carries no new work and no bitmap payload. */
            job_respond(req, OFLS4_OK);
            return;
        }
        if (agent_ensure_onenand() != 0) {
            send_resp(req, OFLS4_ERR_NAND_INIT, 0U, s_job.done, s_job.cur_block, s_job.id);
            return;
        }
        uint64_t res[3];
        uint32_t mis_count = 0U;
        uint32_t gpage0 = s_job.cur_block * ONENAND_PAGES_PER_BLOCK + s_job.cur_page;
        verify_range(gpage0, slice, BATCH_BUF, (int)s_job.raw, &res[0], &res[1], &res[2], &mis_count);
        s_job.done += slice;
        s_job.mismatch_count += mis_count;
        uint32_t adv = s_job.cur_page + slice;
        s_job.cur_block += adv / ONENAND_PAGES_PER_BLOCK;
        s_job.cur_page = adv % ONENAND_PAGES_PER_BLOCK;
        if (s_job.done >= s_job.total) {
            s_job.state = OFLS4_JOBSTATE_DONE;
            s_stat_jobs_done++;
        }
        uint16_t st = verify_status(res);
        uint16_t flags = (s_job.state == OFLS4_JOBSTATE_DONE) ? OFLS4_RESP_DONE : OFLS4_RESP_MORE;
        uint8_t res_bytes[24];
        wrle64(res_bytes, res[0]);
        wrle64(res_bytes + 8, res[1]);
        wrle64(res_bytes + 16, res[2]);
        uint32_t result_crc = crc32(res_bytes, sizeof(res_bytes));
        send_resp(req, st, flags, s_job.done, s_job.cur_block, result_crc);
        send_verify_result(res);
        idem_store(req, calc, st, flags, s_job.done, s_job.cur_block, result_crc,
                   mis_count, 0U, res);
    }
}

static int mmio_window_overlaps(uint32_t addr, uint32_t len, uint32_t win_start, uint32_t win_end) {
    return (addr < win_end) && ((addr + len) > win_start);
}

static int mmio_write_protected(uint32_t addr, uint32_t len) {
    /* Refuse DWC2 USB (0xE2200000), USB PHY (0xE4800000), SCU/SDRAM
     * (0xE4900000), and EBU register window (0xE8000000..0xE8FFFFFF), as
     * documented in agent.h. */
    if (mmio_window_overlaps(addr, len, 0xE2200000U, 0xE2300000U)) return 1;
    if (mmio_window_overlaps(addr, len, 0xE4800000U, 0xE4900000U)) return 1;
    if (mmio_window_overlaps(addr, len, 0xE4900000U, 0xE4A00000U)) return 1;
    if (mmio_window_overlaps(addr, len, 0xE8000000U, 0xE9000000U)) return 1;
    return 0;
}

/* Dev-only MMIO poke: write 4..64 bytes (word multiples) into the
 * peripheral window 0xE0000000..0xEFFFFFFF (excluding SCU/EBU/DWC2/PHY).
 * Requires OFLS4_FLAG_CONFIRM. Payload CRC is verified before any register
 * is touched, and the write is idempotency-cached like other destructive
 * commands. */
static void handle_mmio_write(ofls4_req_t *req) {
    uint32_t addr = req->addr;
    uint32_t len = req->arg1;
    if (len == 0U || len > 64U || (len & 3U) != 0U || (addr & 3U) != 0U) {
        resync_payload(len, 1U, 4U);
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, addr, 0U);
        return;
    }
    uint32_t calc = 0U;
    int rc = recv_with_trailer(BATCH_BUF, len, &calc);
    if (rc < 0) {
        send_resp(req, OFLS4_ERR_USB, 0U, 0U, addr, 0U);
        return;
    }
    if ((req->flags & OFLS4_FLAG_CONFIRM) == 0U ||
        addr < 0xE0000000U || addr >= 0xF0000000U || len > (0xF0000000U - addr) ||
        mmio_write_protected(addr, len)) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, addr, calc);
        return;
    }
    if (rc == 1) {
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, addr, calc);
        return;
    }
    idem_t hit;
    int lk = idem_lookup(req, calc, &hit);
    if (lk == 1) {
        send_cached(req, &hit);
        return;
    }
    if (lk == 2) {
        send_resp(req, OFLS4_ERR_SEQ_CONFLICT, 0U, 0U, addr, calc);
        return;
    }
    for (uint32_t i = 0U; i < len; i += 4U) {
        wr32(addr + i, rdle32(BATCH_BUF + i));
    }
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, len, addr + len, calc);
    idem_store(req, calc, OFLS4_OK, OFLS4_RESP_DONE, len, addr + len, calc, 0U, 0U, NULL);
}

/* DEV TEMPORARY: ICU per-source hit counter probe (see icu_probe.c).
 * addr = subop (ICU_PROBE_START/STOP/RESET); progress = counters address.
 * No payload. Counters are read by the host via MEM_READ. Remove with
 * icu_probe.{c,h} + icu_probe_asm.S once the timer source is identified. */
static void handle_icu_probe(ofls4_req_t *req) {
    if ((req->flags & OFLS4_FLAG_CONFIRM) == 0U) {
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, req->addr, 0U);
        return;
    }
    uint32_t r = 0U;
    switch (req->addr) {
    case ICU_PROBE_START:
        r = icu_probe_start();
        break;
    case ICU_PROBE_STOP:
        icu_probe_stop();
        break;
    case ICU_PROBE_RESET:
        icu_probe_reset();
        break;
    default:
        send_resp(req, OFLS4_ERR_ARG, 0U, 0U, req->addr, 0U);
        return;
    }
    send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, 128U, r, 0U);
}

static void handle_flash_id(ofls4_req_t *req) {
    int init_err = agent_ensure_onenand();
    uint16_t mfr = 0U;
    uint16_t dev = 0U;
    if (init_err == 0) {
        onenand_read_ids(&mfr, &dev);
    }
    uint16_t st = (init_err == 0 && mfr == 0x00ECU) ? OFLS4_OK : OFLS4_ERR_NAND_INIT;
    send_resp(req, st, OFLS4_RESP_DONE, ((uint32_t)mfr << 16) | (uint32_t)dev, 0U, 0U);
}

void ofls4_handle(ofls4_req_t *req) {
    if (crc32(req, OFLS4_HDR_SIZE - 4U) != req->hdr_crc) {
        /* Lengths are untrusted: flush anything already queued, then answer. */
        usb_flush_rx();
        send_resp(req, OFLS4_ERR_CRC, 0U, 0U, 0U, 0U);
        return;
    }
    if (req->cmd == OFLS4_CMD_HELLO) {
        s_stat_cmds++;
        handle_hello(req);
        return;
    }
    if (s_session == 0U || req->session != s_session) {
        usb_flush_rx();
        send_resp(req, OFLS4_ERR_SESSION, 0U, 0U, 0U, 0U);
        return;
    }
    s_stat_cmds++;

    switch (req->cmd) {
        case OFLS4_CMD_FLASH_ID:       handle_flash_id(req); break;
        case OFLS4_CMD_BLOCK_ERASE:    handle_block_erase(req); break;
        case OFLS4_CMD_PAGE_WRITE:     handle_page_write(req, 0); break;
        case OFLS4_CMD_PAGE_WRITE_RAW: handle_page_write(req, 1); break;
        case OFLS4_CMD_PAGE_READ:      handle_page_read(req, 0); break;
        case OFLS4_CMD_PAGE_READ_RAW:  handle_page_read(req, 1); break;
        case OFLS4_CMD_PAGES_WRITE:    handle_pages_write(req, 0); break;
        case OFLS4_CMD_PAGES_WRITE_RAW: handle_pages_write(req, 1); break;
        case OFLS4_CMD_PAGES_WRITE_SPARSE: handle_pages_write_sparse(req); break;
        case OFLS4_CMD_PAGES_READ:     handle_pages_read(req, 0); break;
        case OFLS4_CMD_PAGES_READ_RAW: handle_pages_read(req, 1); break;
        case OFLS4_CMD_RAM_WRITE:      handle_ram_write(req); break;
        case OFLS4_CMD_NAND_READ_AT:   handle_read_at(req); break;
        case OFLS4_CMD_NAND_WRITE_AT:  handle_write_at(req); break;
        case OFLS4_CMD_MEM_READ:       handle_mem_read(req); break;
        case OFLS4_CMD_MEM_WRITE:      handle_mem_write(req); break;
        case OFLS4_CMD_MMIO_WRITE:     handle_mmio_write(req); break;
        case OFLS4_CMD_ICU_PROBE:      handle_icu_probe(req); break;
        case OFLS4_CMD_VERIFY_PAGES:   handle_verify_pages(req); break;
        case OFLS4_CMD_GET_STATS:      handle_get_stats(req); break;
        case OFLS4_CMD_OTP_READ:       handle_otp_read(req); break;
        case OFLS4_CMD_JOB_START:      handle_job_start(req); break;
        case OFLS4_CMD_JOB_STATUS:     handle_job_status(req); break;
        case OFLS4_CMD_JOB_CONTINUE:   handle_job_continue(req); break;
        case OFLS4_CMD_JOB_CANCEL:     handle_job_cancel(req); break;
        case OFLS4_CMD_TEST_ECC:       handle_test_ecc(req); break;
        case OFLS4_CMD_RAM_EXEC:       handle_ram_exec(req); break;
        case OFLS4_CMD_RESET:
            send_resp(req, OFLS4_OK, OFLS4_RESP_DONE, 0U, 0U, 0U);
            DWC2_DCTL |= 2U;
            for (;;) {
            }
            break;
        default:
            send_resp(req, OFLS4_ERR_UNSUPPORTED, 0U, 0U, 0U, 0U);
            break;
    }
}
