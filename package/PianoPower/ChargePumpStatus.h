// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pump session in one line of key=value pairs, for a reader without a meter on the cable: the adapter, the rung, what is asked
// and measured, the battery, and how sessions ended. The IORegistry (PianoCharge "Pump"), sysctl machdep.piano_power_charge and the
// log's state changes all carry this text.
#ifndef PIANO_CHARGE_PUMP_STATUS_H
#define PIANO_CHARGE_PUMP_STATUS_H

#include "ChargePumpSession.h"
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif

namespace pianopower {

// A power over the last ten seconds beside its present value (W-578): single readings jump with the system's load.
struct PowerMean {
  static constexpr unsigned kKept = 18;
  static constexpr uint64_t kSpanMs = 10000, kGapMs = 600;
  int32_t mw[kKept] = {};
  uint64_t ms[kKept] = {};
  unsigned next = 0, held = 0;

  void add(uint64_t now, int32_t value)
  {
    if (held && now < ms[(next + kKept - 1) % kKept] + kGapMs) return;
    mw[next] = value;
    ms[next] = now;
    next = (next + 1) % kKept;
    if (held < kKept) ++held;
  }
  // The mean of what is at most ten seconds old; n: how many readings that is (0: none, and the mean 0).
  int32_t mean(uint64_t now, unsigned &n) const
  {
    int64_t sum = 0;
    n = 0;
    for (unsigned i = 0; i < held; ++i)
      if (now >= ms[i] && now - ms[i] <= kSpanMs) {sum += mw[i]; ++n;}
    return n ? int32_t(sum / int(n)) : 0;
  }
};

struct PumpStatus {
  const char *adapter;             // the firmware's class of the source (piano_mca_type_name)
  bool authenticated;              // MiPPS succeeded on this attach and the firmware still reads verified
  const char *rung;                // the buck's path name while the pump does not hold the source
  int battMa, cellMaxMv, cellMinMv, battWarmDc, connDc, skinDc;
  int buckMa;                      // the buck's own share of the bus while the pump runs
  int chgrState;                   // the charger chip's state (0x2001: 3 full-on, 4 taper, 5 ended; -1 not read)
  const char *turnGate = nullptr;  // the gate that gave the source to the buck on this attach (W-633); null: none did
  unsigned turnMs = 0;             // ... this long after the pump's turn had begun
};

// buf is always terminated; the text never exceeds cap - 1 characters.
inline void pumpStatusText(char *buf, size_t cap, const PumpStatus &v, const PianoCpState &s, const PianoCpPlan &p,
                           const PianoCpSys &y, const piano_cp_in &d)
{
  const bool owns = p.owns_volt != 0, adc = owns && d.adc.valid;
  size_t n = 0;
  const auto put = [&](const char *fmt, auto... a) {
    if (n + 1 >= cap) return;
    const int w = snprintf(buf + n, cap - n, fmt, a...);
    if (w > 0) n += size_t(w) < cap - n ? size_t(w) : cap - n - 1;
  };
  if (cap) buf[0] = 0;
  put("pump state=%s gate=%s adapter=%s auth=%s rung=%s", piano_cp_state_name(s.state), piano_cp_gate_name(s.gate), v.adapter,
      v.authenticated ? "yes" : "no", owns ? "pump" : v.rung);
  put(" ask=%umV/%umA bus=%dmV/%dmA buck=%dmA", s.req_mv, s.req_ma, adc ? d.adc.vbus_mv : y.vbus_mv, adc ? d.adc.ibus_ma : 0,
      v.buckMa);
  // the cells' current and the pump's input for it, and the system's load that input carries on top (W-558)
  if (owns) put(" want=%umA/%umA load=%umA by=%s chgr=%d", s.ibat_target_ma, s.ibus_target_ma, s.load_ma, piano_cp_limit_name(s.limit),
                v.chgrState);
  put(" batt=%dmA cell=%d-%dmV tbat=%d tconn=%d tskin=%d tdie=%d", v.battMa, v.cellMinMv, v.cellMaxMv, v.battWarmDc, v.connDc,
      v.skinDc, adc ? d.adc.tdie_dc : 0);
  put(" sessions=%u carried=%u errors=%u last=%s exits=", s.sessions, s.carried, s.total_errors, piano_cp_exit_name(s.exit_reason));
  bool any = false;
  for (int i = 1; i < PIANO_CPS_EXIT_REASONS; ++i)
    if (s.exits[i]) {
      put("%s%s:%u", any ? "," : "", piano_cp_exit_name(i), unsigned(s.exits[i]));
      any = true;
    }
  if (!any) put("%s", "none");
  // the last failure as the pump measured it, and the next try
  if (s.route.fell_back || pump_route_spent(&s.route))
    put(" fail=%dmV/%dmA@%umV tries=%u%s", s.fail_vbus_mv, s.fail_ibus_ma, s.fail_set_mv, s.route.attempts,
        s.route.delivered ? "(delivered)" : "");
  const uint64_t due = s.route.delivered || s.route.attempts ? s.route.next_ms : s.route.stable_seen ? s.route.stable_ms + PUMP_ROUTE_FIRST_MS : 0;
  if (s.route.fell_back && !pump_route_spent(&s.route) && due > y.now_ms) put(" next=%us", unsigned((due - y.now_ms + 999) / 1000));
  // At the buck's 9 V `gate=source` may stand for a request nobody can read: this is what was closed at 5 V.
  if (v.turnGate) put(" turn=%s@%ums", v.turnGate, v.turnMs);
}

}  // namespace pianopower
#endif
