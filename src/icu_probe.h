#ifndef ICU_PROBE_H
#define ICU_PROBE_H

#include <stdint.h>

/* DEV ONLY (temporary): ICU per-source hit counter probe.
 *
 * icu_probe_start() installs a stock-style IRQ dispatcher (ITCM high
 * vector + replica of the PSI/EBL dispatcher tail in icu_probe_asm.S),
 * unmasks ICU sources 1..127 at priority 5 and unmasks IRQ on the CPU.
 * icu_probe_hit() counts one entry per source and masks that source off
 * after its first hit (level sources we cannot clear inside the
 * peripheral would otherwise re-fire forever and starve the agent).
 * Counters are plain RAM, readable from the host via MEM_READ.
 *
 * START snapshots the IRQ high-vector instruction and literal, priorities
 * 1..127, all four mask words, threshold, global enable and incoming CPSR.I.
 * STOP masks IRQ while restoring that complete context, then restores the
 * incoming CPSR.I. STOP without an active START is a no-op. A repeated START
 * first stops/restores the old probe, so the original context remains the
 * snapshot baseline instead of saving the probe's own modifications.
 */

extern volatile uint32_t icu_probe_counts[128];

/* sub-ops of OFLS4_CMD_ICU_PROBE (request addr field) */
#define ICU_PROBE_START 0U /* restart-safe: save context, reset counters, enable */
#define ICU_PROBE_STOP  1U /* restore saved ICU/vector context and CPSR.I */
#define ICU_PROBE_RESET 2U /* zero the counters only */

uint32_t icu_probe_start(void); /* returns (uint32_t)icu_probe_counts */
void icu_probe_stop(void);
void icu_probe_reset(void);
void icu_probe_hit(uint32_t src); /* called from the asm dispatcher */

#endif /* ICU_PROBE_H */
