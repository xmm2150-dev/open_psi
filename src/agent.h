#ifndef AGENT_H
#define AGENT_H

#include <stdint.h>

/* Unified Stage-2 agent: OFLS (flashing) + dump (memory/ROM/OTP/NAND) commands.
 *
 * Wire compatibility:
 *  - OFLS frames: magic 'OFLS' in word 0 (see ofls.c).
 *  - Dump frames: magic 'READ'/'NAND'/'BROM'/'OTPR'/'PING'/'REBT' in word 0.
 * Both share the same 16-byte layout, so dispatch is on word 0 only.
 */

#define AGENT_PROTOCOL_VERSION  2U

/* OFLS identity (beacon + every response) */
#define MAGIC_OFLS_CMD          0x534C464FU /* 'OFLS' */
#define MAGIC_RESP              0x50534552U /* 'RESP' */
#define MAGIC_PONG              0x474E4F50U /* 'PONG' */

/* Dump/RDMP protocol magics */
#define MAGIC_RDMP_HELLO        0x504D4452U /* 'RDMP' */
#define MAGIC_CMD_READ          0x44414552U /* 'READ' */
#define MAGIC_CMD_NAND_READ     0x444E414EU /* 'NAND' */
#define MAGIC_CMD_DUMP_BOOTROM  0x42524F4DU /* wire bytes "MORB" (reversed "BROM") */
#define MAGIC_CMD_OTP_READ      0x5250544FU /* 'OTPR' */
#define MAGIC_CMD_PING          0x474E4950U /* 'PING' */
#define MAGIC_CMD_REBOOT        0x54424552U /* 'REBT' */

/* DWC2 soft-disconnect (real DWC2 base is 0xE2200000, DCTL is +0x804) */
#define DWC2_DCTL               (*(volatile uint32_t *)0xE2200804U)

/* Lazily initialize the OneNAND controller (shared by both command groups). */
int agent_ensure_onenand(void);
/* Force re-initialization (OTP access ends with a core reset that drops the
 * global block unlock, so the next write must re-issue UNLOCK_ALL). */
void agent_invalidate_onenand(void);

/* Per-group command handlers; raw is a 4-word (16-byte) command frame. */
void ofls_handle(const uint32_t *raw);
void dump_handle(const uint32_t *raw);

/* Abort-tolerant memory read (saferead.S). */
void install_abort_handler(uint32_t vector_base);
int  safe_read32(uint32_t addr, uint32_t *out);

#endif /* AGENT_H */
