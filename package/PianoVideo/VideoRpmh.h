// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// PianoVideo V1: the rails (MXC, MMCX) and the video bus (BCM MM1) by RPMh, from apps DRV-2.
// Portable (host tests in tests/bringup_host.cpp against a cmd-db image).
//
// - cmd-db: the resources by name in a snapshot of the AOP command database (the layout of Linux drivers/soc/qcom/cmd-db.c as
//   PianoA830's Sm8750Rpmh.c and PianoWifi's WifiSurvey.h read it: a 144-byte header with eight 16-byte slave records, 24-byte
//   entries, aux data from the data area): an ARC's level table (u16 vlvl per hlvl, zero padded) and a BCM's address.
// - corners: the first hlvl whose vlvl reaches the request (Linux rpmhpd_set_performance_state, PianoA830's Sm8750RpmhArcLevel).
// - one request: every command goes through the kernel's RPMh transport (PianoRpmhVote.h, k27 0205; the Hw's rpmhVote), which has
//   the DRV-2 owner word, the TCS and the completion, and remembers the words for the sleep and wake sets.
// - the votes this driver holds (docs/drivers/video.md section 12.1): MXC at svs and MMCX at max(low_svs, the display's floor)
//   while the core is powered; MXC back to 0 at power-off, MMCX never below the floor (the boot framebuffer's display needs NOM_L1
//   and a DRV-2 vote replaces the DRV's earlier one); MM1 on while powered, off after. Only what changes is sent. Since 2026-11-12
//   these needs go through the shared multimedia-vote helper (package/include/PianoMmVotes.h): the vote is the maximum of every
//   client's need (PianoCamera's level 3 is the other client) with the highest floor any client declares; alone, the same commands.
// The Hw adds to VideoOps.h's: int rpmhVote(const piano_rpmh_cmd *, unsigned) (0 once all completed), and the shared votes' words:
// volatile uint32_t *mmWords(), volatile uint32_t *mmLock().
#pragma once
#include <stdint.h>
#include <PianoMmVotes.h>
#include <PianoRpmhVote.h>
#include "VideoOps.h"

namespace pianovideo {
namespace rpmh {

// --------------------------------------------------------------------------------------------------------------------- cmd-db
constexpr uint32_t kMagic = 0x0c0330db, kDataOffset = 144, kEntryBytes = 24, kSlaves = 8;
constexpr unsigned kSlaveArc = 3, kSlaveBcm = 5, kMaxLevels = 16;
enum : int { kFound = 0, kNotCmdDb = -1, kNotFound = -2, kCorrupt = -3 };

inline uint32_t le16(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8; }
inline uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }

struct Entry {
  uint32_t addr = 0, slave = 0, auxOffset = 0, auxLen = 0;
};
// A unique entry of that name (1..8 characters, zero padded) in a slave of that type: its address carries the type in 31:16.
inline int find(const uint8_t *db, uint32_t bytes, const char *name, unsigned slave, Entry *out)
{
  if (!db || bytes < kDataOffset || le32(db + 4) != kMagic) return kNotCmdDb;
  uint8_t key[8] = {};
  unsigned length = 0;
  while (length < 8 && name[length]) {
    key[length] = uint8_t(name[length]);
    ++length;
  }
  if (!length || name[length]) return kNotFound;
  unsigned matches = 0;
  Entry e;
  for (unsigned s = 0; s < kSlaves; ++s) {
    const uint8_t *h = db + 8 + 16 * s;
    const uint32_t id = le16(h), table = kDataOffset + le16(h + 2), data = kDataOffset + le16(h + 4), count = le16(h + 6);
    if (!id) break;
    if (table > bytes || count > (bytes - table) / kEntryBytes || data > bytes) return kCorrupt;
    for (uint32_t n = 0; n < count; ++n) {
      const uint8_t *p = db + table + kEntryBytes * n;
      bool same = true;
      for (unsigned i = 0; i < 8 && same; ++i) same = p[i] == key[i];
      if (!same) continue;
      ++matches;
      e.slave = id;
      e.addr = le32(p + 16);
      e.auxLen = le16(p + 20);
      e.auxOffset = data + le16(p + 22);
    }
  }
  if (!matches) return kNotFound;
  if (matches != 1 || e.slave != slave || (e.addr >> 16) != slave || (e.addr & 3) || e.auxOffset > bytes || e.auxLen > bytes - e.auxOffset)
    return kCorrupt;
  *out = e;
  return kFound;
}

struct Arc {
  uint32_t addr = 0;
  uint16_t vlvl[kMaxLevels] = {};
  unsigned count = 0;   // usable levels (up to the zero padding)
};
inline int arc(const uint8_t *db, uint32_t bytes, const char *name, Arc *a)
{
  Entry e;
  const int rc = find(db, bytes, name, kSlaveArc, &e);
  if (rc) return rc;
  const uint32_t entries = e.auxLen / 2;
  if (!entries || entries > kMaxLevels) return kCorrupt;
  Arc out;
  out.addr = e.addr;
  for (uint32_t i = 0; i < entries; ++i) out.vlvl[i] = uint16_t(le16(db + e.auxOffset + 2 * i));
  out.count = 1;
  while (out.count < entries && out.vlvl[out.count]) ++out.count;   // hlvl 0 may be 0 (off); later zeros are padding
  if (out.count < 2) return kCorrupt;                                 // a dummy ARC: nothing to vote
  *a = out;
  return kFound;
}
inline int bcm(const uint8_t *db, uint32_t bytes, const char *name, uint32_t *addr)
{
  Entry e;
  const int rc = find(db, bytes, name, kSlaveBcm, &e);
  if (rc) return rc;
  *addr = e.addr;
  return kFound;
}
// The first hlvl whose vlvl reaches the request; false when every level is lower.
inline bool level(const Arc &a, uint32_t vlvl, uint32_t *hlvl)
{
  for (uint32_t h = 0; h < a.count; ++h)
    if (a.vlvl[h] >= vlvl) {
      *hlvl = h;
      return true;
    }
  return false;
}

// ---------------------------------------------------------------------------------------------------------------- one request
constexpr unsigned kMaxCommands = 4;
struct Cmd {
  uint32_t addr, data;
};
inline bool commandOk(const Cmd &c)
{
  if (!c.addr || (c.addr & 3)) return false;
  switch (c.addr >> 16) {
  case kSlaveArc: return c.data <= 0xff;
  case kSlaveBcm: return !(c.data & 0x90000000u);
  default: return false;
  }
}

// n commands, those of waitMask waited for. 0, kErrArgument or kErrRpmh; *result is the transport's answer.
template <class O>
int send(O &ops, const Cmd *cmds, unsigned n, uint32_t waitMask, int *result)
{
  *result = 0;
  if (!n || n > kMaxCommands || !waitMask || (waitMask & ~((1u << n) - 1))) return kErrArgument;
  piano_rpmh_cmd batch[kMaxCommands];
  for (unsigned i = 0; i < n; ++i) {
    if (!commandOk(cmds[i])) return kErrArgument;
    batch[i] = {cmds[i].addr, cmds[i].data, (waitMask >> i) & 1u};
  }
  *result = ops.hw.rpmhVote(batch, n);
  return *result ? kErrRpmh : kOk;
}

// -------------------------------------------------------------------------------------------------------- the video's votes
struct Resources {
  Arc mxc, mmcx;
  uint32_t mm1 = 0;
  int error = kNotCmdDb;
  const char *missing = nullptr;
};
inline Resources resources(const uint8_t *db, uint32_t bytes)
{
  Resources r;
  int rc = arc(db, bytes, kArcMxc, &r.mxc);
  if (rc) r.missing = kArcMxc;
  if (!rc && (rc = arc(db, bytes, kArcMmcx, &r.mmcx))) r.missing = kArcMmcx;
  if (!rc && (rc = bcm(db, bytes, kBcmMm1, &r.mm1))) r.missing = kBcmMm1;
  if (!rc && (r.mxc.addr == r.mmcx.addr || r.mm1 == r.mxc.addr || r.mm1 == r.mmcx.addr)) {
    rc = kCorrupt;
    r.missing = "distinct addresses";
  }
  r.error = rc;
  return r;
}

// The votes go through the shared multimedia-vote helper (package/include/PianoMmVotes.h, PianoA830's words): the video core is
// one client; PianoCamera's level 3 is another; the display's floor is the highest MMCX floor any client declares. With PianoVideo
// alone the commands are exactly those this file sent before the helper (railsUp: MXC svs and MMCX max(low_svs, floor) in one TCS,
// only what changes; railsDown: MXC 0, MMCX to the floor, only what changes and only for what was sent; bus: MM1 on/off when it
// changes); with another client the maximum of the needs is voted, so the video core's release never drops the camera's need.
// The Hw adds: volatile uint32_t *mmWords() (piano_mm_votes), volatile uint32_t *mmLock() (piano_mm_votes_owner).
struct Votes {
  uint32_t floorVlvl = kMmcxDisplayFloor;   // MMCX is never voted or lowered below this (piano-video-mmcx-floor)
  bool mm1On = false;                       // the video core's own MM1 need
  uint32_t requests = 0, unchanged = 0;
  int last = 0;                             // the transport's last answer
  PianoMmVotes mm{};                        // this client's view of the shared votes (its counters persist)
};
static_assert(kDrv2Tag == PianoMmTagVideo, "the shared votes' video tag is PianoVideo's DRV-2 tag");
static_assert(kBcmMm1On == PIANO_MM_BCM_ON && kBcmMm1Off == PIANO_MM_BCM_OFF, "MM1's command words");

template <class O>
struct MmContext {
  O *ops;
  const Resources *res;
  Votes *v;
  static uint32_t address(void *c, unsigned r)
  {
    const Resources &x = *static_cast<MmContext *>(c)->res;
    return r == PIANO_MM_MXC ? x.mxc.addr : r == PIANO_MM_MMCX ? x.mmcx.addr : r == PIANO_MM_MM1 ? x.mm1 : 0;
  }
  static int arcLevel(void *c, unsigned r, uint32_t vlvl, uint32_t *hlvl)
  {
    const Resources &x = *static_cast<MmContext *>(c)->res;
    if (r != PIANO_MM_MXC && r != PIANO_MM_MMCX) return -3;
    return level(r == PIANO_MM_MXC ? x.mxc : x.mmcx, vlvl, hlvl) ? 0 : -3;
  }
  static int sendCmds(void *c, const PianoMmCmd *cmds, unsigned n)
  {
    MmContext &k = *static_cast<MmContext *>(c);
    Cmd out[PIANO_MM_RESOURCES];
    for (unsigned i = 0; i < n && i < PIANO_MM_RESOURCES; ++i) out[i] = {cmds[i].addr, cmds[i].data};
    ++k.v->requests;
    return send(*k.ops, out, n, (1u << n) - 1, &k.v->last) ? -1 : 0;
  }
  static void sleepMs(void *c, uint32_t ms) { static_cast<MmContext *>(c)->ops->hw.sleepMs(ms); }
  static void report(void *c, uint32_t event, uint32_t a, uint32_t b)
  {
    if (event == PianoMmLockWaiting || event == PianoMmLockBusy || event == PianoMmLockLost)
      static_cast<MmContext *>(c)->ops->hw.note("rpmh: the shared multimedia-vote lock %s %#x%s", event == PianoMmLockWaiting ? "is held by"
                                                : event == PianoMmLockBusy ? "stayed held by" : "was lost to", a,
                                                event == PianoMmLockBusy ? ": nothing voted" : "");
    (void)b;
  }
};
// One update of the video client's needs (mask: the resources it changes). 0 or kErrRpmh.
template <class O>
int mmUpdate(O &ops, const Resources &res, Votes &v, uint32_t mask, const uint32_t need[PIANO_MM_RESOURCES])
{
  MmContext<O> ctx{&ops, &res, &v};
  const PianoMmVotesOps mmOps = {&ctx, MmContext<O>::address, MmContext<O>::arcLevel, MmContext<O>::sendCmds, MmContext<O>::sleepMs,
                                 MmContext<O>::report};
  v.mm.words = ops.hw.mmWords();
  v.mm.lock = ops.hw.mmLock();
  v.mm.tag = PianoMmTagVideo;
  v.mm.client = PIANO_MM_VIDEO;
  v.mm.floor[PIANO_MM_MMCX] = v.floorVlvl;
  v.mm.ops = &mmOps;
  const int rc = piano_mm_votes_update(&v.mm, mask, need);
  v.mm.ops = nullptr;
  if (!rc && !v.mm.count) ++v.unchanged;
  return rc ? kErrRpmh : kOk;
}

// The rails for a powered core: MXC to svs, MMCX to max(low_svs, floor), one TCS, only what changes. 0 or kErrRpmh.
template <class O>
int railsUp(O &ops, const Resources &res, Votes &v)
{
  if (res.error) return kErrRpmh;
  const uint32_t need[PIANO_MM_RESOURCES] = {kMxcNeed, kMmcxNeed, 0};
  const int rc = mmUpdate(ops, res, v, 1u << PIANO_MM_MXC | 1u << PIANO_MM_MMCX, need);
  const PianoMmVotes &m = v.mm;
  if (m.count && (rc || frameLogging()))
    ops.hw.note("rpmh: rails up: mxc.lvl hlvl %u (vlvl %#x), mmcx.lvl hlvl %u (vlvl %#x, floor %#x; others mxc %#x mmcx %#x): %u "
                "command(s), %s (%d)",
                m.level[PIANO_MM_MXC], m.vote[PIANO_MM_MXC], m.level[PIANO_MM_MMCX], m.vote[PIANO_MM_MMCX], v.floorVlvl,
                m.others[PIANO_MM_MXC], m.others[PIANO_MM_MMCX], m.count, rc ? "FAILED" : "completed", v.last);
  else if (rc)
    ops.hw.note("rpmh: rails up: nothing sent (%s)", m.error == PianoMmBusy ? "the shared vote lock stayed held" : "no level or address");
  return rc;
}
// The rails an operating point needs (VideoHw.h kOppMxcNeed / kOppMmcxNeed): MXC to its corner, MMCX to its corner (never below the
// display floor: the helper's rule), one TCS, only what changes. 0 or kErrRpmh. OPP 0's needs are the ones railsUp votes.
template <class O>
int railsOpp(O &ops, const Resources &res, Votes &v, int opp)
{
  if (res.error || opp < 0 || opp >= int(kOppCount)) return kErrRpmh;
  const uint32_t need[PIANO_MM_RESOURCES] = {kOppMxcNeed[opp], kOppMmcxNeed[opp], 0};
  const int rc = mmUpdate(ops, res, v, 1u << PIANO_MM_MXC | 1u << PIANO_MM_MMCX, need);
  const PianoMmVotes &m = v.mm;
  if (m.count && (rc || frameLogging()))
    ops.hw.note("rpmh: rails for OPP %d: mxc.lvl hlvl %u (vlvl %#x), mmcx.lvl hlvl %u (vlvl %#x, floor %#x; others mxc %#x mmcx "
                "%#x): %u command(s), %s (%d)",
                opp, m.level[PIANO_MM_MXC], m.vote[PIANO_MM_MXC], m.level[PIANO_MM_MMCX], m.vote[PIANO_MM_MMCX], v.floorVlvl,
                m.others[PIANO_MM_MXC], m.others[PIANO_MM_MMCX], m.count, rc ? "FAILED" : "completed", v.last);
  else if (rc)
    ops.hw.note("rpmh: rails for OPP %d: nothing sent (%s)", opp, m.error == PianoMmBusy ? "the shared vote lock stayed held" : "no level or address");
  return rc;
}
// After the power-off: MXC to hlvl 0, MMCX to the floor (nothing when it already is there: the usual case). Only what changes; with
// another client's need (the camera's), its level instead.
template <class O>
int railsDown(O &ops, const Resources &res, Votes &v)
{
  if (res.error) return kErrRpmh;
  const uint32_t need[PIANO_MM_RESOURCES] = {0, 0, 0};
  const int rc = mmUpdate(ops, res, v, 1u << PIANO_MM_MXC | 1u << PIANO_MM_MMCX, need);
  const PianoMmVotes &m = v.mm;
  if (m.count && (rc || frameLogging()))
    ops.hw.note("rpmh: rails down: mxc.lvl hlvl %u (others %#x), mmcx.lvl hlvl %u (vlvl %#x): %u command(s), %s (%d)",
                m.level[PIANO_MM_MXC], m.others[PIANO_MM_MXC], m.level[PIANO_MM_MMCX], m.vote[PIANO_MM_MMCX], m.count,
                rc ? "FAILED" : "completed", v.last);
  return rc;
}
// BCM MM1 on (x 0, y 1, commit) or off (commit, valid 0); waited on. Off is sent only when no other client needs it.
template <class O>
int bus(O &ops, const Resources &res, Votes &v, bool on)
{
  if (res.error) return kErrRpmh;
  const uint32_t need[PIANO_MM_RESOURCES] = {0, 0, on ? kBcmMm1On : 0u};
  const int rc = mmUpdate(ops, res, v, 1u << PIANO_MM_MM1, need);
  const PianoMmVotes &m = v.mm;
  if (m.count && (rc || frameLogging()))
    ops.hw.note("rpmh: MM1 %s (%08x): %s (%d)", on ? "on" : "off", m.level[PIANO_MM_MM1], rc ? "FAILED" : "completed", v.last);
  else if (frameLogging() && !rc && !on && m.others[PIANO_MM_MM1])
    ops.hw.note("rpmh: MM1 stays on (another client needs it)");
  if (!rc) v.mm1On = on;
  return rc;
}

}  // namespace rpmh
}  // namespace pianovideo
