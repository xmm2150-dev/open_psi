#ifndef AGENT_H
#define AGENT_H

#include <stdint.h>

/* Unified RAM agent: OFLS v4 (flashing + dumps + jobs).
 *
 * OFLS v4 is a clean-break successor of v2/v3 (v2 remains reachable in git
 * history; the unpublished v3 draft was replaced before release):
 *  - 32-byte request/response frames with a CRC32 header;
 *  - explicit argument/length fields (arg0/arg1) and a short TLV-free
 *    command set; long operations are sliced (BLOCK_ERASE chunks and
 *    JOB_START/CONTINUE/STATUS/CANCEL) so the host can poll and cancel;
 *  - 32-bit sequence numbers echoed in every response plus a boot session
 *    id negotiated in HELLO; destructive commands are idempotent through an
 *    8-entry cache keyed by session+seq+cmd+addr+args+payload CRC;
 *  - streaming NAND_READ_AT / NAND_WRITE_AT (byte offsets, double-buffered
 *    DMA), VERIFY_PAGES by CRC list, sparse batch writes, GET_STATS and
 *    MEM_READ/MEM_WRITE/OTP_READ merged from the old RDMP dump server.
 *
 * Wire compatibility: none with v2/v3 by design. The 16-byte RESP/PONG
 * readiness beacon still precedes the session (bootstrap only); its
 * version field now carries 4.
 *
 * DEV-only commands: MMIO_WRITE (0x1C) and ICU_PROBE (0x1D) exist purely
 * for hardware bring-up, are advertised via OFLS4_CAP_MMIO_WRITE /
 * OFLS4_CAP_ICU_PROBE and both require OFLS4_FLAG_CONFIRM. MMIO_WRITE
 * refuses the SCU/EBU/DWC2/PHY windows; ICU_PROBE (which reprograms ICU
 * masks/priorities and CPU IRQ state) restores them on STOP. See ofls4.c.
 */

#define AGENT_PROTOCOL_VERSION  4U

#define MAGIC_OFLS4_CMD         0x344C464FU /* 'OFL4' */
#define MAGIC_OFLS4_RESP        0x34505352U /* 'RSP4' */
#define OFLS4_HDR_SIZE          32U
#define OFLS4_MAX_BATCH_PAGES   64U

/* Capability bits reported in HELLO (and in the HELLO response payload). */
#define OFLS4_CAP_HDR_CRC32     (1U << 0)  /* CRC32-covered 32B frames */
#define OFLS4_CAP_SEQ           (1U << 1)  /* seq echo + session ids */
#define OFLS4_CAP_IDEMPOTENT    (1U << 2)  /* destructive-op reply cache */
#define OFLS4_CAP_BATCH         (1U << 3)  /* 64-page batch read/write */
#define OFLS4_CAP_STREAM_AT     (1U << 4)  /* NAND_READ_AT / WRITE_AT */
#define OFLS4_CAP_VERIFY        (1U << 5)  /* VERIFY_PAGES by CRC list */
#define OFLS4_CAP_SPARSE        (1U << 6)  /* PAGES_WRITE_SPARSE bitmaps */
#define OFLS4_CAP_JOBS          (1U << 7)  /* JOB_START/CONTINUE/STATUS/CANCEL */
#define OFLS4_CAP_STATS         (1U << 8)  /* GET_STATS counters */
#define OFLS4_CAP_MEM           (1U << 9)  /* MEM_READ/MEM_WRITE (ex-RDMP) */
#define OFLS4_CAP_OTP           (1U << 10) /* OTP_READ */
#define OFLS4_CAP_ASYNC_STREAM  (1U << 11) /* reserved (async ping-pong removed) */
#define OFLS4_CAP_MMIO_WRITE    (1U << 12) /* MMIO_WRITE dev poke; needs FLAG_CONFIRM */
#define OFLS4_CAP_ICU_PROBE     (1U << 13) /* DEV TEMP ICU_PROBE; needs FLAG_CONFIRM */

/* Request flags. */
#define OFLS4_FLAG_CONFIRM      (1U << 0)  /* explicit consent: TEST_ECC, FUS block
                                            * 995 writes/erase, MMIO_WRITE,
                                            * ICU_PROBE (DEV) */
#define OFLS4_FLAG_RAW          (1U << 1)  /* main+spare (2112 B) payloads */

/* Response flags. */
#define OFLS4_RESP_DONE         (1U << 0)  /* request/slice/job complete */
#define OFLS4_RESP_MORE         (1U << 1)  /* more slices remain (host loops) */
#define OFLS4_RESP_CACHED       (1U << 2)  /* answered from idempotency cache */

/* Status codes. Numeric values 0..9 intentionally match v2/v3. */
#define OFLS4_OK                0U
#define OFLS4_ERR_ARG           1U
#define OFLS4_ERR_ERASE         2U
#define OFLS4_ERR_USB           3U
#define OFLS4_ERR_WRITE         4U
#define OFLS4_ERR_ECC           5U  /* data valid, ECC warning raised */
#define OFLS4_ERR_IO            6U
#define OFLS4_ERR_NAND_INIT     7U
#define OFLS4_ERR_CRC           8U
#define OFLS4_ERR_UNSUPPORTED   9U
#define OFLS4_ERR_SESSION       10U /* stale/missing session id: re-HELLO */
#define OFLS4_ERR_SEQ_CONFLICT  11U /* seq reused with different parameters */
#define OFLS4_ERR_NOT_FOUND     12U /* unknown job id */
#define OFLS4_ERR_BUSY          13U /* a job is already running */
#define OFLS4_ERR_MISMATCH      14U /* VERIFY: data mismatch, no IO error */
#define OFLS4_ERR_NVRAM         0xEE01U

/* Command ids (0x01..0x0F keep their v2 meanings). */
#define OFLS4_CMD_HELLO            0x01U
#define OFLS4_CMD_FLASH_ID         0x02U
#define OFLS4_CMD_BLOCK_ERASE      0x03U /* one slice: <=16 blocks/request */
#define OFLS4_CMD_PAGE_WRITE       0x04U
#define OFLS4_CMD_PAGE_READ        0x05U
#define OFLS4_CMD_RESET            0x06U
#define OFLS4_CMD_TEST_ECC         0x07U /* requires FLAG_CONFIRM */
#define OFLS4_CMD_PAGE_READ_RAW    0x08U
#define OFLS4_CMD_PAGE_WRITE_RAW   0x09U
#define OFLS4_CMD_PAGES_WRITE      0x0AU
#define OFLS4_CMD_PAGES_WRITE_RAW  0x0BU
#define OFLS4_CMD_PAGES_READ       0x0CU
#define OFLS4_CMD_PAGES_READ_RAW   0x0DU
#define OFLS4_CMD_RAM_WRITE        0x0EU /* chunked SDRAM write + CRC trailer */
#define OFLS4_CMD_RAM_EXEC         0x0FU
#define OFLS4_CMD_NAND_READ_AT     0x10U /* byte offset, resp then payload */
#define OFLS4_CMD_NAND_WRITE_AT    0x11U /* byte offset, per-page CRC trailers */
#define OFLS4_CMD_MEM_READ         0x12U /* abort-tolerant, ex-RDMP READ */
#define OFLS4_CMD_MEM_WRITE        0x13U /* SDRAM/SYSRAM only, CRC-checked */
#define OFLS4_CMD_VERIFY_PAGES     0x14U /* CRC list in, mismatch bitmaps out */
#define OFLS4_CMD_PAGES_WRITE_SPARSE 0x15U
#define OFLS4_CMD_GET_STATS        0x16U
#define OFLS4_CMD_OTP_READ         0x17U
#define OFLS4_CMD_JOB_START        0x18U
#define OFLS4_CMD_JOB_STATUS       0x19U
#define OFLS4_CMD_JOB_CONTINUE     0x1AU
#define OFLS4_CMD_JOB_CANCEL       0x1BU
#define OFLS4_CMD_MMIO_WRITE       0x1CU /* DEV: 4..64 B MMIO poke, needs FLAG_CONFIRM;
                                          * SCU/EBU/DWC2/PHY windows are refused */
#define OFLS4_CMD_ICU_PROBE        0x1DU /* DEV TEMP: addr=subop 0=start 1=stop 2=reset;
                                          * progress=counts addr; needs FLAG_CONFIRM;
                                          * STOP restores ICU mask/prio/threshold,
                                          * IRQ vector and CPSR.I */

/* Job types (JOB_START arg0 low 16 bits; high 16 bits = start_page for VERIFY). */
#define OFLS4_JOB_ERASE            1U
#define OFLS4_JOB_VERIFY           2U
/* Job states in response payload_crc-adjacent flags: reported via progress
 * packing in JOB_STATUS payload (see ofls4.c). */
#define OFLS4_JOBSTATE_RUNNING     1U
#define OFLS4_JOBSTATE_DONE        2U
#define OFLS4_JOBSTATE_CANCELLED   3U
#define OFLS4_JOBSTATE_ERROR       4U

/* 32-byte frames. hdr_crc = CRC32 (IEEE) over the first 28 bytes. */
typedef struct __attribute__((packed)) {
    uint32_t magic;      /* MAGIC_OFLS4_CMD */
    uint16_t cmd;        /* OFLS4_CMD_* */
    uint16_t flags;      /* OFLS4_FLAG_* */
    uint32_t seq;        /* host sequence (echoed verbatim) */
    uint32_t session;    /* HELLO-negotiated session id (0 in HELLO) */
    uint32_t addr;       /* block / byte offset / memory address / SRam addr */
    uint32_t arg0;       /* page / start_page / job id / type (per command) */
    uint32_t arg1;       /* count / byte length (per command) */
    uint32_t hdr_crc;
} ofls4_req_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;      /* MAGIC_OFLS4_RESP */
    uint16_t status;     /* OFLS4_* status code */
    uint16_t flags;      /* OFLS4_RESP_* */
    uint32_t seq;        /* echo of request seq */
    uint32_t session;    /* echo of request session (assigned after HELLO) */
    uint32_t bytes_done; /* payload bytes / units completed this request */
    uint32_t progress;   /* next block / global page / byte offset / job cursor */
    uint32_t payload_crc;/* CRC32 of following payload (or job id for JOB_*) */
    uint32_t hdr_crc;
} ofls4_resp_t;

/* HELLO negotiation payload (sent right after the HELLO response). */
typedef struct __attribute__((packed)) {
    uint32_t version;          /* AGENT_PROTOCOL_VERSION */
    uint32_t features;         /* OFLS4_CAP_* bitmask */
    uint32_t max_batch_pages;  /* PAGES_* limit (64) */
    uint32_t max_payload;      /* largest single payload (bytes) */
    uint32_t header_size;      /* 32 */
    uint32_t response_size;    /* 32 */
    uint32_t batch_buf_bytes;  /* SDRAM staging buffer capacity */
    uint32_t session_id;       /* assigned session (matches response) */
} ofls4_hello_info_t;

/* GET_STATS payload. */
typedef struct __attribute__((packed)) {
    uint32_t cmd_count;
    uint32_t erase_blocks;
    uint32_t pages_read;
    uint32_t pages_written;
    uint32_t ecc_warnings;
    uint32_t io_errors;
    uint32_t jobs_done;
    uint32_t session_id;
} ofls4_stats_t;

/* Identity of the bootstrap beacon (pre-session, 16 bytes on EP 0x83). */
#define MAGIC_RESP              0x50534552U /* 'RESP' */
#define MAGIC_PONG              0x474E4F50U /* 'PONG' */

/* DWC2 soft-disconnect (real DWC2 base is 0xE2200000, DCTL is +0x804) */
#define DWC2_DCTL               (*(volatile uint32_t *)(uintptr_t)0xE2200804U)

/* Lazily initialize the OneNAND controller (shared by all commands). */
int agent_ensure_onenand(void);
/* Force re-initialization (OTP access ends with a core reset that drops the
 * global block unlock, so the next write must re-issue UNLOCK_ALL). */
void agent_invalidate_onenand(void);

/* OFLS v4 entry point: one validated 32-byte request frame. */
void ofls4_handle(ofls4_req_t *req);

/* Abort-tolerant memory read (saferead.S). */
void install_abort_handler(uint32_t vector_base);
int  safe_read32(uint32_t addr, uint32_t *out);

#endif /* AGENT_H */
