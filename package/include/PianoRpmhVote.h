// SPDX-License-Identifier: BSD-2-Clause-Patent
// The kernel's RPMh transport on the application processor's DRV-2 (k27 0205, osfmk/arm64/piano_rpmh.h).
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit ff2fd8cce231cce2f9a68321705289f26a0d97cf (the drivers' votes through
// the kernel) and 3f00ed5f (drivers/common/rpmh/Sm8750RpmhVote.h: one header); the names are Piano's, pianoRpmhVote is the return-code
// mapping each of its callers carries.
// The kernel remembers every ACTIVE word and writes the sleep and wake sets from them at a suspend: a word sent past it would be
// missing at the wake. It takes the DRV-2 owner word itself: a caller must not hold it.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
struct piano_rpmh_cmd {
  uint32_t addr, data, wait;
};
// State 0 (active) waits for the resource; 2 (sleep) only updates the cache the suspend flushes.
int piano_rpmh_write_batch(uint32_t state, const struct piano_rpmh_cmd *cmds, uint32_t count);
// Direct ACTIVE writers hold sm8750_rpmh_drv2_owner, apply proxies on the wire and record their original words.
uint32_t piano_rpmh_active_word_locked(uint32_t addr, uint32_t own);
// ACTIVE words a TCS transaction of the caller's own completed; the caller holds sm8750_rpmh_drv2_owner (PianoA830's Sm8750Rpmh.c).
void piano_rpmh_record_active_locked(const struct piano_rpmh_cmd *cmds, uint32_t count);
// Under the same lock, hand off a timed-out TCS for late reap. NULL marks non-votes, count zero retires the handoff.
void piano_rpmh_retain_active_locked(uint32_t tcs, const struct piano_rpmh_cmd *cmds, uint32_t count);
/* Outstanding handoff generation (zero after drain) and optional bitmap of unsuperseded commands. */
uint64_t piano_rpmh_pending_active_locked(uint32_t tcs, uint32_t *live);
// A remote processor's proxy vote on an ARC while it starts: `level` at least, over the HLOS's own vote; UINT32_MAX takes it back.
int piano_rpmh_proxy_arc(uint32_t addr, uint32_t level);
// Independent ARC votes. Voter zero is the legacy caller above. Level zero releases this voter's slot.
int piano_rpmh_proxy_arc_vote(uint32_t voter, uint32_t addr, uint32_t level);
void piano_rpmh_adsp_handover(void);
uint32_t piano_soccp_dstate(void);
#ifdef __cplusplus
}
#endif

// ACTIVE words, all waited for: 0, -16 (no idle TCS, or an address still in flight: nothing sent), -60 (not completed, or the
// owner word stayed held: it may still take effect), -5.
static inline int pianoRpmhVote(const struct piano_rpmh_cmd *cmds, uint32_t count)
{
  const int kr = piano_rpmh_write_batch(0u, cmds, count);
  return kr == 0 ? 0 : kr == 6 /* KERN_RESOURCE_SHORTAGE */ ? -16 : kr == 49 /* KERN_OPERATION_TIMED_OUT */ ? -60 : -5;
}
static inline const char *pianoRpmhResult(int rc)
{
  return rc == 0 ? "completed" : rc == -16 ? "NOT sent (no idle TCS, or the address is in flight)" : rc == -60 ? "NOT completed" : "refused";
}
