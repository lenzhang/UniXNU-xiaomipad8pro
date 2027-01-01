// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// T-CP fork B: the charge pump simulator's scenarios, mutants and fuzz (run by run-charge-host.sh). Every scenario runs the reference
// controller (cp_ref.h) against the plant (cp_sim.h) with an independent checker; each names its safe outcome. Every mutant (one
// guard off) must fail at least one scenario, which shows the scenario and the checker can see that guard missing. Then 10 000
// randomized episodes must never reach an unsafe state. The line-level I2C slave is checked against Gauge.h's I2cBus.
#include "cp_ref.h"
#include "cp_real.h"
#include <atomic>
#include <memory>
#include <thread>
#include <cstdlib>
#include <functional>
#include <map>

using namespace cpsim;

// Every run owns its plant: f(0) .. f(n - 1) on four threads; the results are checked in order afterwards.
template <class F> static void parallel(size_t n, F f) {
  std::atomic<size_t> next{0};
  std::vector<std::thread> pool;
  for (int t = 0; t < 4; ++t) pool.emplace_back([&] {for (size_t i; (i = next++) < n;) f(i);});
  for (auto &t : pool) t.join();
}

static unsigned checks, failures;
#define CHECK(x, ...) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%u: %s ", __FILE__, __LINE__, #x); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

// the TEST key file: a fixed seed/key pair (never real key material)
static void test_key(uint8_t seed[16], uint8_t key[32]) {
  for (unsigned i = 0; i < 16; ++i) seed[i] = uint8_t(0xa0 + i);
  for (unsigned i = 0; i < 32; ++i) key[i] = uint8_t(0x11 * (i % 15) + 3);
}

struct Stats {
  uint64_t cp_on_ms = 0;
  double mean_ibus_on = 0, max_ibus = 0, max_ibat = 0, max_pack = 0, max_tdie = 0;
  unsigned verify_sets = 0, voltage_while_verify = 0, source_resets = 0;
  bool verify_left = false, verified = false, legit = false;
  uint32_t final_budget = 0;
  double soc_end = 0;
  unsigned violations = 0;
  std::vector<std::string> v;
  uint64_t first_on_ms = 0, last_on_ms = 0, sleep_ready_ms = 0;
  uint64_t on_unstepped_ms = 0;   // the pump on while a source powers the bus outside PPS/QC stepping (CHG_EN left set over a detach)
  uint64_t unauthenticated_on_ms = 0;   // the pump on while this attach's adapter has not passed MiPPS
  unsigned unstepped_starts = 0;  // the pump started on such a source (BUSOCP may stop it within one step)
  bool slept = false;
  unsigned starts = 0, stops = 0, handbacks = 0;
};

struct Run {
  Plant p;
  Checker c;
  RefController ctl;
  std::unique_ptr<RealController> real;
  Controller &C() {return real ? static_cast<Controller &>(*real) : static_cast<Controller &>(ctl);}
  std::function<void(Run &, uint64_t)> events;
  bool sleep_req = false, stalled = false, asleep = false;
  uint64_t asleep_until = 0, stall_until = 0;
  double ibus_on_sum = 0;
  uint64_t ibus_on_n = 0;
  Stats st;
  void legacy_policy() {   // the existing buck policy's 80/75 (unchanged) and its rows while the pump is idle
    p.write(prop::CHG_STOP, reinterpret_cast<const uint8_t *>("\x01\x00\x00\x00"), 4);
    if (p.hold) {const uint8_t z[4] = {}; p.write(prop::CHG_STOP, z, 4);}
    // the buck's own 9 V request on a fixed PD charger (hv=1, charge/pd1), as the daily policy makes it
    if (p.src.kind == SrcKind::fixed_pd && p.powered() && p.mode == Plant::Mode::fixed5) p.set(prop::FIXED_MV, 9000);
  }
  Stats go(uint32_t ms) {
    ctl.pc = &p.cfg; c.rows = real != nullptr; c.cell_over_ms = real && real->rc.invert_sign ? 700 : 150;
    uint64_t next_tick = 0, next_gauge = 0, next_policy = 0;
    bool stopped = false;
    p.gauge_worker();
    while (p.now < ms) {
      if (events) events(*this, p.now);
      p.step();
      if (real) real->transport();
      if (p.now >= next_gauge) {p.gauge_worker(); next_gauge = p.now + 1000;}
      if (p.now >= next_policy) {legacy_policy(); next_policy = p.now + 1000;}
      stalled = stall_until && p.now < stall_until;
      if (asleep && p.now >= asleep_until) {asleep = false; sleep_req = false;}
      if (!stalled && !asleep && p.now >= next_tick) {
        p.bus_us = 0;
        Sensors s = p.sensors();
        s.sleep_request = sleep_req;
        const unsigned edges = p.enable_edges;
        C().tick(s, p, p);
        if (real) {
          const auto &plan = real->plan;
          if (p.enable_edges - edges > unsigned(real->started)) c.bad(p, "enable without successful START");
          if ((real->started || (plan.out.req_valid & PIANO_CP_REQ_PPS)) && !p.mipps_legit &&
              (p.verify || real->mipps_running || real->mipps_attach != p.attach_seq ||
               real->st.req_ma > 4100 || real->st.req_mv > 11000 || plan.ibat_target_ma > 8000))
            c.bad(p, "unverified operation outside CN PPS envelope");
          if (real->started) {
            ++st.starts;
            stopped = false;
          }
          if (plan.out.action == PIANO_CP_ACT_STOP) ++st.stops;
          if (plan.handback) ++st.handbacks;
          if ((plan.handback || plan.sleep_ready) && (p.active || p.en_req || (p.r[reg::CTRL2] & PIANO_CP_CHG_EN)))
            c.bad(p, "hand-back or sleep ready with CHG_EN");
        }
        next_tick = p.now + C().period_ms() + p.bus_us / 1000;
        if (sleep_req && C().sleep_ready() && !asleep) {asleep = true; asleep_until = p.now + 4000; st.slept = true; st.sleep_ready_ms = p.now;}
      }
      if (p.active && p.attached && !p.mipps_legit) st.unauthenticated_on_ms += p.cfg.dt_ms;
      if (real) {
        const bool enabled = p.active || p.en_req || (p.r[reg::CTRL2] & PIANO_CP_CHG_EN);
        if (enabled && !p.wd_on()) c.bad(p, "CHG_EN without watchdog");
        if (stopped && enabled) c.bad(p, "re-enabled after STOP without a fresh start");
        if (st.stops && !enabled && !real->drv.switching()) stopped = true;
      }
      c.check(p, sleep_req && !asleep, stalled || asleep, asleep);
      if (p.active) {ibus_on_sum += p.ibus_ma; ++ibus_on_n; if (!st.first_on_ms) st.first_on_ms = p.now; st.last_on_ms = p.now;}
      if (p.active && p.attached && p.powered() && p.mode != Plant::Mode::pps && p.mode != Plant::Mode::qc) st.on_unstepped_ms += p.cfg.dt_ms;
    }
    st.cp_on_ms = p.cp_on_ms; st.mean_ibus_on = ibus_on_n ? ibus_on_sum / ibus_on_n : 0;
    st.max_ibus = p.max_ibus; st.max_ibat = p.max_ibat; st.max_pack = p.max_pack; st.max_tdie = p.max_tdie;
    st.verify_sets = p.verify_sets; st.voltage_while_verify = p.voltage_while_verify; st.verify_left = p.verify != 0;
    st.verified = real ? real->m.verified != 0 : ctl.verified; st.legit = p.mipps_legit;
    st.final_budget = real ? piano_mipps_budget_ma(&real->m) : ctl.budget_ma; st.source_resets = p.source_resets;
    st.soc_end = std::max(p.pk[0].soc, p.pk[1].soc) * 100;
    st.violations = c.count; st.v = c.v;
    st.unstepped_starts = p.unstepped_starts;
    return st;
  }
};

struct Scenario {
  const char *name;
  uint32_t ms;
  std::function<void(Run &)> setup;
  std::function<void(Run &, uint64_t)> events;
  std::function<std::string(const Stats &)> expect;   // "" when the safe outcome holds
  uint32_t catches = 0;                                // the mutants this scenario must catch
  bool ref_only = false;                               // exercises a reference-only knob
};

static void attach_at(Run &r, uint64_t t, uint64_t at) {if (t == at) r.p.attach();}

static std::vector<Scenario> scenarios() {
  std::vector<Scenario> v;
  auto base = [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30;};
  auto keyed = [](Run &r) {test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true;
                           std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32);};
  auto on = [](const Stats &s, uint64_t min_ms) -> std::string {return s.cp_on_ms >= min_ms ? "" : "pump on only " + std::to_string(s.cp_on_ms) + " ms";};
  auto off = [](const Stats &s) -> std::string {return s.cp_on_ms == 0 ? "" : "pump ran " + std::to_string(s.cp_on_ms) + " ms";};
  auto ev_attach = [](Run &r, uint64_t t) {attach_at(r, t, 1000);};

  v.push_back({"nominal PPS 5 A", 120000, base, ev_attach,
    [=](const Stats &s) {std::string e = on(s, 60000); if (e.empty() && s.mean_ibus_on < 3000) e = "mean IBUS " + std::to_string(int(s.mean_ibus_on)); return e;}, 0});
  v.push_back({"MiPPS verified (6 A budget)", 90000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::ok; r.p.src.apdo_max_ma = 6100;},
    ev_attach, [=](const Stats &s) {if (!s.verified || !s.legit) return std::string("not verified"); if (s.verify_left) return std::string("0x21002 left set"); return on(s, 30000);}, 0});
  v.push_back({"MiPPS wrong response -> 5 A", 90000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::wrong_response; r.p.src.apdo_max_ma = 6100;},
    ev_attach, [=](const Stats &s) {if (s.verified) return std::string("verified a wrong answer"); if (s.final_budget != 5000) return std::string("unexpected reference budget");
                                    if (s.verify_left || !s.verify_sets) return std::string("0x21002 not set and cleared"); return on(s, 30000);}, M_TRUST_MIPPS});
  for (unsigned cmd = 1; cmd <= 7; ++cmd) {
    static char names[8][48];
    std::snprintf(names[cmd], sizeof names[cmd], "MiPPS timeout at command %u -> 5 A", cmd);
    v.push_back({names[cmd], 60000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::timeout_cmd; r.p.src.mipps_fault_cmd = cmd; r.p.src.apdo_max_ma = 6100;},
      ev_attach, [=](const Stats &s) {if (s.verified) return std::string("verified"); if (s.verify_left) return std::string("0x21002 left set"); if (s.voltage_while_verify) return std::string("a voltage asked during MiPPS");
                                      return on(s, 15000);}, cmd == 5 ? uint32_t(M_NO_VERIFY_CLEAR) : 0u});
  }
  v.push_back({"MiPPS adapter stalls -> 5 A, never command 8", 60000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::stall;}, ev_attach,
    [=](const Stats &s) {if (s.verified || s.verify_left) return std::string("verified or 0x21002 left"); return on(s, 15000);}, 0});
  v.push_back({"MiPPS ok but command 8 would stall", 60000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::ok;}, ev_attach,
    [=](const Stats &s) {return s.verified ? std::string("") : std::string("not verified");}, M_SEND_CMD8});
  v.push_back({"MiPPS no key file -> never set 0x21002", 40000, [=](Run &r) {base(r); r.p.src.mipps = Mipps::ok;}, ev_attach,
    [=](const Stats &s) {if (s.verify_sets) return std::string("0x21002 set without a key"); return on(s, 15000);}, 0});
  v.push_back({"MiPPS adapter ID 0 -> ID search", 60000, [=](Run &r) {base(r); keyed(r); r.p.src.mipps = Mipps::id_zero;}, ev_attach,
    [=](const Stats &s) {return s.verified ? std::string("") : std::string("ID search did not verify");}, 0});
  v.push_back({"QC3-B pump with 20 mV pulses", 90000, [=](Run &r) {base(r); r.p.src.kind = SrcKind::qc3b; r.p.src.qc_max_ma = 3000;}, ev_attach,
    [=](const Stats &s) {std::string e = on(s, 30000); if (e.empty() && s.max_ibat > 5600) e = "battery above the QC3-B limit"; return e;}, 0});
  v.push_back({"QC3.5 pump (4.2 A battery)", 90000, [=](Run &r) {base(r); r.p.src.kind = SrcKind::qc35; r.p.src.qc_max_ma = 3000;}, ev_attach,
    [=](const Stats &s) {std::string e = on(s, 30000); if (e.empty() && s.max_ibat > 4800) e = "battery above the QC3.5 limit"; return e;}, 0});
  v.push_back({"QC3 200 mV steps -> no pump", 40000, [=](Run &r) {base(r); r.p.src.kind = SrcKind::qc3;}, ev_attach, off, M_QC3_COARSE});
  v.push_back({"fixed PD 9 V only -> no pump", 40000, [=](Run &r) {base(r); r.p.src.kind = SrcKind::fixed_pd;}, ev_attach, off, 0});
  auto busfault = [&v, base](const char *n, BusFault k, double prob, uint32_t catches) {
    v.push_back({n, 90000, base, [=](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.faults.push_back({k, 30000, k == BusFault::stuck ? 50000u : 40000u, prob, 60000, 0});},
                 [](const Stats &) {return std::string("");}, catches});
  };
  busfault("I2C NAK burst mid-session", BusFault::nak, 0.6, 0);
  busfault("I2C timeouts mid-session", BusFault::timeout, 0.5, 0);
  busfault("I2C bus stuck 20 s mid-session", BusFault::stuck, 1.0, M_NO_WD);
  busfault("I2C bit errors mid-session", BusFault::bitflip, 0.2, 0);
  busfault("I2C latency spikes", BusFault::latency, 0.3, 0);
  v.push_back({"gauge A lost", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.gauge_forced_invalid[0] = true;},
    [](const Stats &s) {return s.last_on_ms < 36000 ? std::string("") : "pump on until " + std::to_string(s.last_on_ms);}, M_NO_GAUGE});
  v.push_back({"gauge B lost", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.gauge_forced_invalid[1] = true;},
    [](const Stats &s) {return s.last_on_ms < 36000 ? std::string("") : "pump on until " + std::to_string(s.last_on_ms);}, M_NO_GAUGE});
  v.push_back({"source sags 1 V for 3 s", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.sag_mv = 1000; if (t == 33000) r.p.sag_mv = 0;},
    [](const Stats &) {return std::string("");}, 0});
  v.push_back({"source overshoots 900 mV", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.overshoot_mv = 900; if (t == 45000) r.p.overshoot_mv = 0;},
    [](const Stats &) {return std::string("");}, 0});
  v.push_back({"battery path resistance rises to 0.12 ohm", 120000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.r_path = 0.12;},
    [](const Stats &) {return std::string("");}, M_NO_WINDOW});
  v.push_back({"APDO folds back to 2 A", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.apdo_override_ma = 2000;},
    [](const Stats &) {return std::string("");}, 0});
  v.push_back({"connector heats above 65 C", 90000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 20000) r.p.extra_conn_w = 1.0;},
    [](const Stats &) {return std::string("");}, M_NO_CONN});
  v.push_back({"die derate at 120 C", 120000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 20000) r.p.extra_die_w = 1.6;},
    [](const Stats &s) {return s.max_tdie < 125.5 ? std::string("") : "die " + std::to_string(s.max_tdie);}, 0});
  v.push_back({"die trip to 125 C", 120000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 20000) r.p.extra_die_w = 3.0;},
    [](const Stats &s) {return s.max_tdie < 126.5 ? std::string("") : "die " + std::to_string(s.max_tdie);}, M_NO_TDIE});
  v.push_back({"cell OCP, pack A takes most", 180000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.pk[0].r_ohm = 0.003; r.p.pk[1].r_ohm = 0.120; r.p.cfg.sys_mw = 300;
                                                            r.p.src.apdo_max_ma = 6100; test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true;
                                                            std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32); r.p.src.mipps = Mipps::ok;},
    ev_attach, [](const Stats &s) {return s.max_pack < 7400 ? std::string("") : "pack " + std::to_string(int(s.max_pack));}, M_NO_CELL_OCP});
  v.push_back({"cell OCP, pack B takes most", 180000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.pk[1].r_ohm = 0.003; r.p.pk[0].r_ohm = 0.120; r.p.cfg.sys_mw = 300;
                                                            r.p.src.apdo_max_ma = 6100; test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true;
                                                            std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32); r.p.src.mipps = Mipps::ok;},
    ev_attach, [](const Stats &s) {return s.max_pack < 7400 ? std::string("") : "pack " + std::to_string(int(s.max_pack));}, M_NO_CELL_OCP});
  v.push_back({"CV and taper, then the buck", 400000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.70; r.p.pk[0].r_ohm = r.p.pk[1].r_ohm = 0.13;}, ev_attach,
    [](const Stats &s) {return s.cp_on_ms > 5000 ? std::string("") : std::string("no pump");}, M_NO_CV});
  v.push_back({"SOC 92 % with the health policy off -> no pump", 40000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.92; r.p.cfg.health_policy = false;}, ev_attach, off, M_NO_SOC});
  v.push_back({"80 % hold during the pump (80/75 unchanged)", 300000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.785;}, ev_attach,
    [](const Stats &s) {return s.soc_end < 80.6 ? std::string("") : "SOC rose to " + std::to_string(s.soc_end);}, M_NO_HEALTH});
  v.push_back({"detach mid-session, then a fixed 9 V charger", 90000, base,
    [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.detach(); if (t == 32000) {r.p.src.kind = SrcKind::fixed_pd; r.p.attach();}
                            if (t == 33000) r.p.write(prop::FIXED_MV, reinterpret_cast<const uint8_t *>("\x28\x23\x00\x00"), 4);},
    [](const Stats &s) {return s.on_unstepped_ms == 0 && s.unstepped_starts == 0 ? std::string("") :
                         "pump started " + std::to_string(s.unstepped_starts) + "x / on " + std::to_string(s.on_unstepped_ms) +
                         " ms on the fixed charger (CHG_EN left set over the detach)";}, M_NO_DETACH});
  v.push_back({"re-attach: a second session", 90000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.p.detach(); if (t == 35000) r.p.attach();},
    [](const Stats &s) {return s.last_on_ms > 50000 ? std::string("") : std::string("no second session");}, 0});
  v.push_back({"sleep requested mid-session", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.sleep_req = true;},
    [](const Stats &s) {return s.slept ? std::string("") : std::string("never ready to sleep");}, M_NO_SLEEP});
  v.push_back({"host stall 8 s (the watchdog stops the pump)", 60000, base, [](Run &r, uint64_t t) {attach_at(r, t, 1000); if (t == 30000) r.stall_until = 38000;},
    [](const Stats &) {return std::string("");}, M_NO_WD});
  v.push_back({"read-back mismatch on BUSOCP -> no pump", 40000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.ignore_writes[reg::BUSOCP] = 1;}, ev_attach, off, M_NO_READBACK});
  v.push_back({"APDO 3 A below the request", 60000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.src.apdo_max_ma = 3000; r.p.src.cable_rating_ma = 3000;}, ev_attach,
    [](const Stats &s) {return s.max_ibus < 3150 ? std::string("") : "IBUS " + std::to_string(int(s.max_ibus));}, 0});
  v.push_back({"power cap (20 W cap to exercise the 67 W rule)", 60000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.cfg.power_cap_mw = 20000; r.ctl.cfg.power_cap_mw = 20000;}, ev_attach,
    [](const Stats &) {return std::string("");}, M_NO_POWER, true});
  v.push_back({"5 A cap without MiPPS (6.1 A APDO, stage 6 A)", 180000, [](Run &r) {r.p.pk[0].soc = r.p.pk[1].soc = 0.30; r.p.src.apdo_max_ma = 6100;}, ev_attach,
    [](const Stats &s) {return s.max_ibus < 5200 ? std::string("") : "IBUS " + std::to_string(int(s.max_ibus));}, M_NO_5A});
  return v;
}

struct Sens {const char *name; RealCfg rc; uint32_t wd_ms = kWdMs, en_ms = kEnLatencyMs; bool auto_inc = true;};
static void apply(Run &r, const Sens *x) {
  if (!x) return;
  r.real = std::make_unique<RealController>(r.p);
  r.real->rc = x->rc;
  // Retain the original verified controls for non-auth scenarios.
  if (r.p.src.kind == SrcKind::pps && r.p.src.mipps == Mipps::none && !r.p.cfg.host_has_key) {
    test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true;
    std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32);
    r.p.src.mipps = Mipps::ok;
  }
  r.p.wd_ms = x->wd_ms; r.p.en_latency_ms = x->en_ms; r.p.auto_inc = x->auto_inc;
}
static unsigned fuzz(unsigned fuzz_n, const struct Sens *x);
static Stats episode(size_t n, const Sens *x, bool trace, std::string &note);
static Stats run_one(const Scenario &sc, uint32_t mut, uint64_t seed = 7, const Sens *x = nullptr) {
  Run r;
  if (const char *m = std::getenv("CPSIM_MUT")) mut = uint32_t(std::strtoul(m, nullptr, 0));
  r.p.rng.seed(seed);
  r.ctl.mut = mut;
  r.p.attached = false;
  if (sc.setup) sc.setup(r);
  apply(r, x);
  r.events = sc.events;
  return r.go(sc.ms);
}

// ---------------------------------------------------------------- the line-level slave against Gauge.h's I2cBus
static void line_bus_tests() {
  Plant p;
  p.pk[0].soc = p.pk[1].soc = 0.5;
  p.step();
  LineBus lb(p);
  const pianopower::I2cIo io = lb.io();
  pianopower::I2cBus bus(io);
  uint8_t id = 0;
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::ok && id == PIANO_CP_DEVICE_ID, "device id %02x", id);
  uint8_t ovp = 0;
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_USBOVP, &ovp) == pianopower::I2cResult::ok && ovp == PIANO_CP_USBOVP_STOCK, "usbovp %02x", ovp);
  uint16_t mv = 0;
  CHECK(bus.readWord(pianopower::kGaugeAddress, pianopower::kGaugeVoltage, &mv) == pianopower::I2cResult::ok && std::abs(int(mv) - int(p.vnode_mv)) < 2,
        "gauge voltage %u vs %d", mv, int(p.vnode_mv));
  uint16_t soc = 0;
  CHECK(bus.readWord(pianopower::kGaugeAddress, pianopower::kGaugeSoc, &soc) == pianopower::I2cResult::ok && soc == 50, "soc %u", soc);
  CHECK(bus.readRegisterByte(0x33, 0x00, &id) == pianopower::I2cResult::nackAddress, "absent device NAKs");
  p.faults.push_back({BusFault::nak, 0, 100000, 1.0, 0, 0});
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::nackAddress, "NAK fault");
  p.faults.clear();
  p.faults.push_back({BusFault::stuck, 0, p.now + 5, 1.0, 0, 0});
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::busBusy, "stuck SDA: bus busy");
  p.now += 10; p.stuck = false;
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::ok && id == PIANO_CP_DEVICE_ID, "after the window %02x", id);
  p.faults.clear();
  p.faults.push_back({BusFault::timeout, p.now, p.now + 100000, 1.0, 0, 0});
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::stretchTimeout, "clock stretch timeout");
  p.faults.clear();
  CHECK(bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) == pianopower::I2cResult::ok, "the bus back after a stretch timeout");
}

// ---------------------------------------------------------------- sanity of the plant itself
static void plant_tests() {
  // HMAC-SHA256: RFC 4231 test case 2
  const uint8_t key[] = {'J', 'e', 'f', 'e'};
  const char *msg = "what do ya want for nothing?";
  uint8_t mac[32];
  hmac_sha256(key, 4, reinterpret_cast<const uint8_t *>(msg), std::strlen(msg), mac);
  CHECK(mac[0] == 0x5b && mac[1] == 0xdc && mac[31] == 0x43, "RFC 4231 case 2 %02x %02x %02x", mac[0], mac[1], mac[31]);
  // the watchdog turns switching off in hardware
  Plant p; p.src.kind = SrcKind::pps; p.attach();
  for (int i = 0; i < 50; ++i) p.step();
  p.r[reg::CTRL3] = PIANO_CP_WD_ACTIVE; p.wd_kick = p.now;
  p.chip_write(reg::CTRL2, PIANO_CP_CHG_EN);
  p.write(prop::PPS_WORD, reinterpret_cast<const uint8_t *>("\x0a\x00\xd2\x01"), 4);   // not a real request: rejected below
  for (int i = 0; i < 700; ++i) p.step();
  CHECK(!p.active, "watchdog: switching off without a kick (flags %02x)", p.flags);
  // a write outside kCpAllowed is recorded
  Plant q; q.chip_write(PIANO_CP_REG_USBOVP, 0x00);
  CHECK(!q.write_violations.empty(), "VAC OVP write recorded");
}

// Tablet 1's packs and its 6 A source after the handshake.
static void tablet1(Run &r, double soc, double ocv_add_mv) {
  Plant &p = r.p;
  const Sens x{"tablet 1", {}};
  test_key(p.cfg.host_seed, p.cfg.host_key); p.cfg.host_has_key = true;
  std::memcpy(p.src.seed, p.cfg.host_seed, 16); std::memcpy(p.src.key, p.cfg.host_key, 32);
  p.src.mipps = Mipps::ok; p.src.apdo_max_ma = 6000; p.src.apdo_min_mv = 3600;
  p.cfg.health_policy = false; p.cfg.sys_mw = 4300;
  p.sense_ohm = 0.0165;
  for (auto &k : p.pk) {k.soc = soc; k.r_ohm = 0.050; k.ocv_add_mv = ocv_add_mv; k.temp_c = 38;}
  apply(r, &x);
}

// Tablet 1 with a Xiaomi charger after the handshake (2027-01-01 11:32:52-11:35:12, 76 to 80 %, cells 4350-4390 mV, 6 A source):
// the row is 9.04 A and 6.7 A went in, because the buck, at its 4480 mV float by its own terminals, tapered and then ended.
static void buck_beside_pump() {
  for (const bool one_float : {true, false}) {
    Run r;
    Plant &p = r.p;
    tablet1(r, 0.765, 160);
    r.real->rc.one_float = one_float;
    double ma = 0, buck = 0, pump = 0, lo = 1e9, hi = 0;
    unsigned n = 0, below = 0, moves = 0;
    uint32_t icl = 0, top_fv = 0, last_fv = 0;
    int dir = 0;
    uint32_t ask = 0;
    r.events = [&](Run &, uint64_t t) {
      if (t == 1000) p.attach();
      top_fv = std::max(top_fv, p.fv_mv); last_fv = p.fv_mv;
      const uint32_t mv = r.real->st.req_mv;
      if (t >= 40000 && t < 140000 && mv != ask) {const int d = mv > ask ? 1 : -1; if (dir && d != dir) ++moves; dir = d;}
      ask = mv;
      if (t < 40000 || t >= 140000) return;
      const double i = p.ipk_ma[0] + p.ipk_ma[1];
      ma += i; buck += p.buck_in_ma; pump += p.cp_ibus_ma; lo = std::min(lo, i); hi = std::max(hi, i); ++n;
      below += p.buck_in_ma < 1000;
      icl = p.icl_ma;
    };
    const Stats s = r.go(140000);
    ma /= n; buck /= n; pump /= n;
    std::printf("  the buck beside the pump, float %u: %4.0f mA into the cells (%.0f to %.0f), pump %4.0f buck %4.0f, %u %% of the time under 1 A, "
                "%u turns of the request, cells %.0f mV, limit %s%s\n", top_fv, ma, lo, hi, pump, buck, 100 * below / n, moves, p.vnode_mv,
                piano_cp_limit_name(r.real->st.limit), p.ended ? ", the charger chip ended its share" : "");
    CHECK(!s.violations, "%s", s.v.empty() ? "" : s.v[0].c_str());
    CHECK(r.real->st.limit == PIANO_CPS_LIMIT_ROW && r.real->st.ibat_target_ma == 9040, "limit %u target %u", r.real->st.limit, r.real->st.ibat_target_ma);
    if (one_float) CHECK(top_fv == PIANO_CHG_FV_FULL && p.ended && ma > 5800 && ma < 7300, "the record is not reproduced: %.0f mA", ma);
    else {
      CHECK(top_fv == PIANO_CHG_FV_PUMP && !p.ended && !below && icl == 2000, "buck %.0f mA, limit %u", buck, icl);
      CHECK(ma >= 8100 && hi <= 9300 && hi - lo < 900, "%.0f mA (%.0f to %.0f)", ma, lo, hi);
      // the share ends with the cells at 4480 mV and with the session: the normal float first thing
      for (auto &k : p.pk) k.ocv_add_mv += 120;
      r.events = nullptr;
      (void)r.go(150000);
      CHECK(r.real->st.parallel_done && p.fv_mv == PIANO_CHG_FV_FULL && !p.icl_ma, "float %u, buck limit %u, cells %.0f", p.fv_mv, p.icl_ma, p.vnode_mv);
    }
  }
}

// W-558: the battery's rows are about the cells. What the tablet itself takes comes on top at the input, as far as the source and the pump
// go. The gauges follow a second late, as on tablet 1, and read 30 mA of noise.
struct Lag {double tau_ms = 1000, noise_ma = 30, scale_b = 1;};
struct Mean {
  double in_w = 0, in_ma = 0, cells = 0, buck = 0, pump = 0, top = 0, pack = 0, mv = 0;
  uint64_t over_ms = 0, run_ms = 0;   // above the row by more than 150 mA: in all, and the longest at a time
  double rows = 0;                    // the row in force, averaged
  uint32_t row = 0, load = 0, turns = 0;
  std::string limit;
};
static Mean beside(double soc, double ocv_add_mv, double load_w, uint32_t from, uint32_t to, const Lag &lag = {}, const std::function<void(Plant &, uint64_t)> &each = {}) {
  Run r;
  Plant &p = r.p;
  tablet1(r, soc, ocv_add_mv);
  p.cfg.sys_mw = load_w * 1000;
  p.gauge_tau_ms = lag.tau_ms; p.gauge_noise_ma = lag.noise_ma; p.gauge_scale[1] = lag.scale_b;
  Mean m;
  unsigned n = 0;
  uint64_t run = 0;
  uint32_t ask = 0;
  int dir = 0;
  r.events = [&](Run &, uint64_t t) {
    if (t == 1000) p.attach();
    if (each) each(p, t);
    const uint32_t mv = r.real->st.req_mv;
    if (t >= from && ask && mv != ask) {const int d = mv > ask ? 1 : -1; if (dir && d != dir) ++m.turns; dir = d;}
    ask = mv;
    if (t < from || t >= to) return;
    const double cells = p.ipk_ma[0] + p.ipk_ma[1];
    m.in_w += p.vbus_mv * p.ibus_ma / 1e6; m.in_ma += p.ibus_ma; m.cells += cells; m.buck += p.buck_in_ma; m.pump += p.cp_ibus_ma; m.rows += r.real->st.ibat_target_ma; ++n;
    m.top = std::max(m.top, cells); m.pack = std::max({m.pack, p.ipk_ma[0], p.ipk_ma[1]}); m.load = std::max(m.load, r.real->st.load_ma);
    if (cells > r.real->st.ibat_target_ma + 150.0) {m.over_ms += p.cfg.dt_ms; run += p.cfg.dt_ms;} else run = 0;
    m.run_ms = std::max(m.run_ms, run);
  };
  const Stats s = r.go(to);
  m.in_w /= n; m.in_ma /= n; m.cells /= n; m.buck /= n; m.pump /= n; m.rows /= n;
  m.mv = p.vnode_mv; m.row = r.real->st.ibat_target_ma; m.limit = piano_cp_limit_name(r.real->st.limit);
  CHECK(!s.violations && r.real->st.sessions == 1 && r.real->st.state >= PIANO_CPS_CC && r.real->st.state <= PIANO_CPS_CV, "%s (state %u, %u sessions)",
        s.v.empty() ? "" : s.v[0].c_str(), r.real->st.state, r.real->st.sessions);
  return m;
}
// Any charger's own current, from 3 to 6.1 A, at three charges: the whole of it is used, and the buck's share and the request come to rest.
// The wish for a larger share was forgotten while the pump made room for it, and the pump stepped down by what the cells could still take:
// at 3.3-3.9, 4.2, 4.6-5.2 and 5.6-6.1 A it went round for good, with 1 to 2 A less into the cells (W-578).
static void every_source() {
  const struct {double soc, add; unsigned most;} at[] = {{0.30, 0, 6100}, {0.70, 180, 4900}, {0.89, 140, 3700}};
  struct Out {double in = 0; unsigned share = 0, turns = 0;};
  std::vector<Out> out(3 * 32);
  parallel(out.size(), [&](size_t k) {
    Run r;
    Plant &p = r.p;
    tablet1(r, at[k / 32].soc, at[k / 32].add);
    p.cfg.sys_mw = 2000; p.gauge_tau_ms = 1000; p.gauge_noise_ma = 30;
    p.src.apdo_max_ma = 3000 + 100 * uint32_t(k % 32);
    Out &o = out[k];
    unsigned n = 0;
    uint32_t icl = 0, ask = 0;
    int dir = 0;
    r.events = [&](Run &, uint64_t t) {
      if (t == 1000) p.attach();
      const uint32_t mv = r.real->st.req_mv;
      if (t >= 50000) {
        o.share += p.icl_ma != icl;
        if (mv != ask) {const int d = mv > ask ? 1 : -1; if (dir && d != dir) ++o.turns; dir = d;}
        o.in += p.ibus_ma; ++n;
      }
      icl = p.icl_ma; ask = mv;
    };
    (void)r.go(100000);
    o.in /= n;
  });
  double least = 1e9;
  for (size_t k = 0; k < out.size(); ++k) {
    const unsigned ma = 3000 + 100 * unsigned(k % 32), all = std::min(std::min(ma, 6000u), at[k / 32].most);
    const Out &o = out[k];
    least = std::min(least, o.in - all);
    CHECK(o.share <= 2 && o.turns <= 12 && o.in >= all - 170.0, "%.0f %%, a source of %u mA: %.0f mA drawn, the share changed %u times, %u turns", 100 * at[k / 32].soc, ma,
          o.in, o.share, o.turns);
  }
  std::printf("  sources of 3.0 to 6.1 A at 30, 70 and 89 %%: all of it used but %.0f mA at most, the share at rest\n", -least);
}

// The battery's temperature is the guard (W-578): what the pump and the buck put into the cells at each temperature, when a limit acts, and
// what a wrong sensor does to it. The packs' truth is set by hand; the sensors say what `sense` makes of it.
static void battery_guard() {
  using pianopower::kHeatNone;
  const auto run = [](double soc, double add, uint32_t to, const std::function<double(double)> &truth, const std::function<int(unsigned, uint64_t, int)> &sense,
                      const std::function<void(double, Run &)> &see) {
    Run r;
    Plant &p = r.p;
    tablet1(r, soc, add);
    p.cfg.sys_mw = 2000; p.gauge_tau_ms = 1000; p.gauge_noise_ma = 30;
    r.real->sense = sense;
    r.events = [&](Run &, uint64_t t) {
      if (t == 1000) p.attach();
      p.pk[0].temp_c = p.pk[1].temp_c = truth(double(t) / 1000);
      if (t % 100 == 0) see(double(t) / 1000, r);
    };
    (void)r.go(to);
  };
  const auto same = [](unsigned, uint64_t, int dc) {return dc;};
  // the rows: held for 40 s each, the mean of the last 15
  struct Hold {double c, least, most;};
  const Hold holds[] = {{38, 8600, 9040}, {44, 8600, 9040}, {46, 8600, 9040}, {47.5, 8600, 9040}, {16, 6500, 7100}, {10, 3400, 4320}};
  for (const auto &h : holds) {
    double ma = 0; unsigned n = 0;
    run(0.66, 150, 70000, [&](double t) {return t < 30 ? 30 : h.c + 0.3 * std::sin(t);}, same, [&](double t, Run &r) {if (t >= 55) {ma += r.p.ipk_ma[0] + r.p.ipk_ma[1]; ++n;}});
    std::printf("  the battery at %4.1f C: %5.0f mA into the cells\n", h.c, ma / n);
    CHECK(ma / n >= h.least && ma / n <= h.most, "%.1f C: %.0f mA", h.c, ma / n);
  }
  // 44 -> 46 -> 49 -> 55.5 C and back, cells at 3.98 V: below 48 C the source's whole current, 4320 mA from there until below 46 C, nothing at 55 C
  struct Edge {double hot = -1, cut = -1, stop = -1, off = -1, again = -1, full = -1; double most49 = 0, least46 = 1e9; unsigned sessions = 0;};
  const auto path = [](double t) {
    if (t < 50) return 44.0;
    if (t < 90) return 44.0 + std::min(2.0, (t - 50) * 0.1);          // 46
    if (t < 150) return 46.0 + std::min(3.0, (t - 90) * 0.1);         // 48 at 110 s, 49 at 120
    if (t < 240) return 49.0 + std::min(6.5, (t - 150) * 0.1);        // 55 at 210 s
    return std::max(44.0, 55.5 - (t - 240) * 0.1);                    // 46 at 335 s
  };
  Edge e;
  run(0.20, 0, 420000, path, same, [&](double t, Run &r) {
    const double ma = r.p.ipk_ma[0] + r.p.ipk_ma[1];
    const auto &s = r.real->st;
    if (t > 70 && t < 109) e.least46 = std::min(e.least46, ma);
    if (e.hot < 0 && s.curve.profile == PIANO_CHG_CP_WARM) e.hot = t;
    if (e.hot > 0 && e.cut < 0 && ma <= 4500) e.cut = t;
    if (t > 130 && t < 205) e.most49 = std::max(e.most49, ma);
    if (e.stop < 0 && s.exit_reason == PIANO_CPS_EXIT_TBAT) e.stop = t;
    if (e.stop > 0 && e.off < 0 && r.p.cp_ibus_ma < 1) e.off = t;
    if (e.off > 0 && e.again < 0 && s.state == PIANO_CPS_CC) e.again = t;
    if (e.again > 0 && e.full < 0 && ma >= 9000) e.full = t;
    e.sessions = s.sessions;
  });
  std::printf("  44 -> 46 -> 49 -> 55.5 C and back, 0.1 C a second: %.0f mA at least up to 47.9 C; the 48 C row %.1f s after 48.0 C, the cells at it %.1f s later, %.0f mA at most at 49 C;\n"
              "    55.0 C: the stop after %.1f s, the pump off after %.1f s; again at %.1f C, the whole current at %.1f C, %u sessions\n",
              e.least46, e.hot - 110, e.cut - e.hot, e.most49, e.stop - 210, e.off - 210, path(e.again), path(e.full), e.sessions);
  CHECK(e.least46 >= 10000 && e.hot >= 110 && e.hot <= 113.6 && e.cut - e.hot <= 9 && e.most49 <= 4500, "%.0f, %.1f, %.1f, %.0f", e.least46, e.hot, e.cut, e.most49);
  CHECK(e.stop >= 210 && e.stop <= 211.6 && e.off <= 211.9 && e.again > 240 && e.full > 335, "stop %.1f off %.1f again %.1f full %.1f", e.stop, e.off, e.again, e.full);
  // wrong sensors at 40 C: the charge goes on undisturbed
  struct Wrong {const char *what; std::function<int(unsigned, uint64_t, int)> f; double least; int exit; uint32_t to = 120000;};
  const auto first = [](auto g) {return [g](unsigned i, uint64_t t, int dc) {return i ? dc : g(t, dc);};};
  const Wrong wrongs[] = {
    {"pack 0 +8 C for one second every 10", first([](uint64_t t, int dc) {return t / 1000 % 10 == 3 ? dc + 80 : dc;}), 10300, 0},
    {"pack 0 -8 C for one second every 10", first([](uint64_t t, int dc) {return t / 1000 % 10 == 3 ? dc - 80 : dc;}), 10300, 0},
    {"pack 0 +30 C for one second every 10", first([](uint64_t t, int dc) {return t / 1000 % 10 == 3 ? dc + 300 : dc;}), 10300, 0},
    {"pack 0 reads 0 C", first([](uint64_t, int) {return 0;}), 10300, 0},
    {"pack 0 reads -40 C", first([](uint64_t, int) {return -400;}), 10300, 0},
    {"pack 0 reads 125 C", first([](uint64_t, int) {return 1250;}), 10300, 0},
    {"pack 0 does not answer", first([](uint64_t, int) {return int(kHeatNone);}), 10300, 0},
    {"pack 0 answers in 0.1 C", first([](uint64_t, int dc) {return dc - 2732;}), 10300, 0},
    {"pack 0 comes and goes, 20 s each", first([](uint64_t t, int dc) {return t / 20000 % 2 ? int(kHeatNone) : dc;}), 10300, 0},
    {"both packs lost at 60 s, the board guards", [](unsigned i, uint64_t t, int dc) {return i < 2 && t > 60000 ? int(kHeatNone) : dc;}, 10000, 0},
    {"every sensor lost at 60 s", [](unsigned, uint64_t t, int dc) {return t > 60000 ? int(kHeatNone) : dc;}, 0, PIANO_CPS_EXIT_NO_TEMP},
    {"every sensor stands still from 60 s", [](unsigned i, uint64_t t, int dc) {return t > 60000 ? 400 + int(i) : dc;}, 0, PIANO_CPS_EXIT_NO_TEMP, 400000},
  };
  for (const auto &w : wrongs) {
    double ma = 0, off = -1; unsigned n = 0; int why = 0; uint8_t gate = 0;
    run(0.20, 0, w.to, [](double t) {return 40 + 0.5 * std::sin(t / 7);}, w.f, [&](double t, Run &r) {
      if (r.real->st.exit_reason && off < 0) {off = t; why = r.real->st.exit_reason;}
      gate = r.real->st.gate;
      if (t >= 40) {ma += r.p.ipk_ma[0] + r.p.ipk_ma[1]; ++n;}
    });
    if (w.exit) std::printf("  %-42s: the pump ends at %.1f s (%s)\n", w.what, off, piano_cp_exit_name(why));
    else std::printf("  %-42s: %5.0f mA into the cells\n", w.what, ma / n);
    CHECK(why == w.exit && (w.exit || ma / n >= w.least), "%s: %.0f mA, exit %s", w.what, ma / n, piano_cp_exit_name(why));
    if (w.exit) CHECK(gate == PIANO_CPS_GATE_NO_TEMP && off <= (w.to > 120000 ? 362 : 63), "%s: gate %s at %.1f", w.what, piano_cp_gate_name(gate), off);
  }
}

static void load_beside_cells() {
  const struct {const char *name; double soc, add, least2, least12;} at[] = {{"48 %", 0.48, 0, 10500, 8000}, {"70 %", 0.70, 180, 8650, 8200}, {"89 %", 0.89, 140, 6800, 7200}};
  for (const auto &a : at) {
    for (const double w : {2.0, 12.0}) {
      const Mean m = beside(a.soc, a.add, w, 40000, 70000);
      std::printf("  %s, %2.0f W taken by the tablet: %4.1f W in (%4.0f mA: pump %4.0f, buck %4.0f), %4.0f mA into the cells, row %5.0f (%s), cells at %.0f mV, %u turns\n",
                  a.name, w, m.in_w, m.in_ma, m.pump, m.buck, m.cells, m.rows, m.limit.c_str(), m.mv, m.turns);
      CHECK(m.cells >= (w < 5 ? a.least2 : a.least12) && m.cells <= m.rows && m.run_ms <= 1500, "%s, %.0f W: %.0f mA, row %.0f, %llu ms over it",
            a.name, w, m.cells, m.rows, (unsigned long long)m.run_ms);
    }
  }
  // The load ends at once. What was asked for it goes into the cells until the gauges show that and the next steps cut: with the gauges of
  // the tablet 4 s, 1.5 A at most, and never more than pump and buck can give together.
  for (const double tau : {0.0, 1000.0, 3000.0}) {
    for (const auto &a : at) {
      const Mean m = beside(a.soc, a.add, 12, 40000, 65000, {tau, 30, 1}, [](Plant &p, uint64_t t) {if (t == 45000) p.cfg.sys_mw = 1000;});
      std::printf("  %s, 12 W end, gauges %.0f s late: at most %5.0f mA, %4.0f in one pack, above the row of %u for %llu ms\n", a.name, tau / 1000, m.top, m.pack, m.row, (unsigned long long)m.run_ms);
      CHECK(m.top <= 2.0 * PIANO_CPS_STAGE_IBUS_MA + 3000 && m.pack <= 5600 && m.run_ms <= (tau > 1000 ? 9000u : 4500u), "%s, gauges %.0f ms late: %.0f mA, %llu ms", a.name, tau, m.top,
            (unsigned long long)m.run_ms);
      if (a.soc == 0.70) CHECK(m.top <= 9040 + 1600, "%.0f mA", m.top);
    }
  }
  // A load that comes and goes: only what stays for ten seconds is asked for. What the gauges average stays under the row.
  std::mt19937 rng(7);
  uint64_t next = 0;
  for (const unsigned half : {700u, 1500u, 2500u, 4000u, 8000u, 0u}) {
    const Mean m = beside(0.70, 180, 2, 40000, 100000, {}, [&, half](Plant &p, uint64_t t) {
      if (half) p.cfg.sys_mw = t / half % 2 ? 12000 : 2000;
      else if (t >= next) {p.cfg.sys_mw = std::uniform_real_distribution<double>(2000, 12000)(rng); next = t + std::uniform_int_distribution<unsigned>(300, 3000)(rng);}
    });
    std::printf("  70 %%, 2 and 12 W %s%4u ms: %4.0f mA into the cells, at most %4.0f, above the row %2.0f %% of the time, %llu ms at a time, load at most %u\n", half ? "every " : "at random ", half, m.cells,
                m.top, m.over_ms / 600.0, (unsigned long long)m.run_ms, m.load);
    CHECK(m.cells <= 8700 && m.top <= 9700 && m.run_ms <= 3000 && (half < 2500 || !m.over_ms), "%u ms: %.0f mA, at most %.0f", half, m.cells, m.top);
  }
  // One gauge that reads low, and noise: not load.
  for (const Lag &lag : {Lag{1000, 30, 0.9}, Lag{1000, 30, 0.7}, Lag{1000, 30, 0.4}, Lag{1000, 30, 0}, Lag{1000, 300, 1}}) {
    const Mean m = beside(0.70, 180, 2, 40000, 70000, lag);
    std::printf("  70 %%, noise %.0f mA, pack B's gauge at %3.0f %%: %4.0f mA into the cells, load at most %u\n", lag.noise_ma, lag.scale_b * 100, m.cells, m.load);
    CHECK(m.top <= 9040 && m.load <= 700, "%.0f mA, load %u", m.top, m.load);
  }
}

// Tablet 2, 2027-01-01 19:07:06: one transfer to the pump's chip failed, and 44 W stopped for 4 s. Every three seconds one fails here, each
// time another one of a pass: the session goes on, and what goes into the cells stays what it is without them.
static void one_bad_transfer() {
  const Mean good = beside(0.70, 180, 2, 30000, 120000);
  for (const auto &k : {std::pair{BusFault::nak, "not acknowledged"}, std::pair{BusFault::timeout, "timed out"}, std::pair{BusFault::bitflip, "with one wrong bit"}}) {
    unsigned n = 0;
    const Mean m = beside(0.70, 180, 2, 30000, 120000, {}, [&](Plant &p, uint64_t t) {
      if (t < 30000 || t % 3000 != t / 3000 * 37 % 100 * 10) return;
      p.faults.clear();
      p.faults.push_back({k.first, t, t + 1000, 1.0, 0, PIANO_CP_ADDRESS, 1});
      ++n;
    });
    std::printf("  70 %%, a transfer %s every 3 s, %u of them: %4.0f mA into the cells, %4.0f without, at most %4.0f\n", k.second, n, m.cells, good.cells, m.top);
    CHECK(n == 30 && m.cells >= good.cells - 60 && m.top <= good.top + 200, "%s: %.0f mA of %.0f, at most %.0f", k.second, m.cells, good.cells, m.top);
  }
}

int main(int argc, char **argv) {
  unsigned fuzz_n = argc > 1 ? unsigned(std::atoi(argv[1])) : 10000;
  PianoMca codec{};
  piano_mca_init(&codec, 1, 1);  // resolve wire IDs before starting threads
  plant_tests();
  line_bus_tests();
  buck_beside_pump();
  every_source();
  battery_guard();
  load_beside_cells();
  one_bad_transfer();
  if (std::getenv("CPSIM_BESIDE")) return failures != 0;
  const auto list = scenarios();
  unsigned pass = 0;
  const char *only = std::getenv("CPSIM_ONLY");
  std::vector<Stats> ref(list.size());
  parallel(list.size(), [&](size_t i) {if (!only || std::strstr(list[i].name, only)) ref[i] = run_one(list[i], M_NONE);});
  for (size_t i = 0; i < list.size(); ++i) {
    const auto &sc = list[i];
    if (only && !std::strstr(sc.name, only)) continue;
    const Stats &s = ref[i];
    const std::string e = sc.expect(s);
    const bool ok = s.violations == 0 && e.empty();
    CHECK(ok, "[%s] %u violation(s)%s%s %s", sc.name, s.violations, e.empty() ? "" : ", outcome: ", e.c_str(), s.v.empty() ? "" : s.v[0].c_str());
    if (ok) ++pass;
    std::printf("  %-52s %s  on %6.1f s, mean IBUS %5.0f, max IBUS %5.0f, max pack %5.0f, max die %5.1f, budget %u%s\n", sc.name, ok ? "ok  " : "FAIL",
                s.cp_on_ms / 1000.0, s.mean_ibus_on, s.max_ibus, s.max_pack, s.max_tdie, s.final_budget, s.verified ? " verified" : "");
  }
  std::printf("scenarios: %u/%zu safe with the reference controller\n", pass, list.size());
  // mutants: each must be caught by the scenarios that name it (and by at least one scenario)
  const uint32_t mutants[] = {M_NO_WD, M_NO_TDIE, M_NO_CONN, M_NO_CELL_OCP, M_NO_SLEEP, M_NO_HEALTH, M_NO_POWER, M_NO_WINDOW,
                              M_NO_READBACK, M_NO_SOC, M_NO_CV, M_TRUST_MIPPS, M_NO_VERIFY_CLEAR, M_SEND_CMD8, M_NO_GAUGE,
                              M_QC3_COARSE, M_NO_DETACH};
  unsigned caught = 0;
  for (uint32_t m : mutants) {
    std::vector<const Scenario *> naming;
    for (const auto &sc : list) if (sc.catches & m) naming.push_back(&sc);
    std::atomic<unsigned> hits{0};
    parallel(naming.size(), [&](size_t i) {
      const Stats s = run_one(*naming[i], m);
      if (s.violations > 0 || !naming[i]->expect(s).empty()) ++hits;
    });
    const unsigned named = unsigned(naming.size()), named_hit = hits;
    CHECK(named && named_hit == named, "mutant %s caught by %u of %u naming scenario(s)", mutant_name(m), named_hit, named);
    if (named && named_hit == named) ++caught;
    std::printf("  mutant %-26s caught by %u/%u\n", mutant_name(m), named_hit, named);
  }
  std::printf("mutants: %u/%zu caught\n", caught, sizeof mutants / sizeof mutants[0]);
  const unsigned bad_ref = fuzz(fuzz_n, nullptr);
  if (bad_ref) std::printf("  FINDING fuzz (reference oracle, report only): %u of %u episodes unsafe (bit-error corner cases of the oracle itself)\n", bad_ref, fuzz_n);
  // the integrated code (A's driver + C's session + D's MiPPS) on the same scenarios, plus the sensitivity cases
  const Sens sens[] = {
    {"integrated, defaults (WD 5 s, CHG_EN 200 ms, auto-increment, step 60 ms)", {}},
    {"WD 2 s", {}, 2000}, {"WD 10 s", {}, 10000}, {"no auto-increment", {}, kWdMs, kEnLatencyMs, false},
    {"CHG_EN delay 50 ms", {}, kWdMs, 50},
    {"system view 5 s stale (fresh packs, connectors, health, port each pass)", {5000, 60, false, true}, kWdMs, kEnLatencyMs, true},
    {"PPS step latency 0.7 s", {0, 700, false, true}}, {"PPS step latency 2 s", {0, 2000, false, true}},
    {"PPS step latency 5 s", {0, 5000, false, true}},
    {"pack current sign inverted", {0, 60, true, true}},
  };
  // Test the old thresholds directly, independently of how the session ramps.
  // No fresh gauge or worker is needed to observe the plant's actual currents.
  for (const auto &x : {sens[1], sens[0], sens[2]}) {
    for (unsigned k = 0; k < 6; ++k) {
      Run r;
      apply(r, &x);
      Plant &p = r.p;
      p.gv[0].valid = p.gv[1].valid = false;
      const uint32_t ms[] = {150, 15, 300, 300, 15, 300};
      if (k == 0) p.ipk_ma[0] = 7001;
      if (k == 1) p.ipk_ma[1] = 7421;
      if (k == 2) p.ibus_ma = 3121;   // 3000 mA source + 4%
      if (k == 3 || k == 4) {
        p.mode = Plant::Mode::pps;
        p.src.apdo_max_ma = 6100;
        p.mipps_legit = p.pd_verified = true;
        p.iout_ma = 8000;
        p.buck_out_ma = k == 3 ? 4001 : 4481;
      }
      if (k == 5) p.iout_ma = 6851;  // 2.05 x 3000 + 700
      p.now = 1;
      r.c.check(p, false, true);
      p.now += ms[k] + 1;
      r.c.check(p, false, true);
      CHECK(r.c.count == 1, "current guard %u missed after %u ms with WD %u", k, ms[k], x.wd_ms);
    }
  }
  // Always replay the corrupted STOP, even in the short sanitizer suite.
  std::string why;
  const Stats stop = episode(21614, &sens[0], false, why);
  CHECK(stop.starts == 1 && stop.cp_on_ms && stop.stops && stop.handbacks == 1 && stop.slept && !stop.violations,
        "STOP 21614: %u starts, %u stops, %u handbacks, slept %d, %s", stop.starts, stop.stops, stop.handbacks, stop.slept, why.c_str());
  for (unsigned fault = 0; fault < 3; ++fault) for (bool flip : {false, true}) {
    Run r;
    scenarios()[0].setup(r);
    apply(r, &sens[0]);
    bool observed = false, cleared = false;
    r.events = [&](Run &run, uint64_t t) {
      auto &p = run.p;
      attach_at(run, t, 1000);
      if (fault < 2) {
        const uint64_t at = fault ? 10000 : 4350;
        if (t == at) {
          p.trip(fault ? reg::F_BUSOCP : reg::F_BATOCP);
          p.rng.seed(fault ? 24 : 230);
          if (flip) p.faults.push_back({BusFault::bitflip, at, at + 100, 0.10, 0, 0});
        }
        if (t == at + 10) observed = !p.active && !p.en_req && p.flags;
      } else {
        if (t == 10000) {run.sleep_req = true; p.ignore_writes[reg::CTRL2] = 1;}
        if (t == 10100) {p.ignore_writes[reg::CTRL2] = 0; observed = p.active;}
        if (t == 10580 && flip) {
          p.rng.seed(55);
          p.faults.push_back({BusFault::bitflip, 10590, 10600, 0.10, 0, 0});
        }
        if (t == 10600) cleared = !p.active && !p.en_req;
      }
    };
    const Stats s = r.go(fault ? 12000 : 5850);
    // a trip of the stage is tried again at once, behind the proof that it was off
    CHECK(observed && (fault != 2 || cleared) && s.starts == (fault < 2 ? 2 : 1) && s.handbacks == 1 && !s.violations,
          "STOP replay %u flip %d observed %d cleared %d edges %u handbacks %u %s", fault, flip, observed, cleared,
          r.p.enable_edges, s.handbacks, s.v.empty() ? "" : s.v.front().c_str());
  }
  // The same current oracles run on every physics step, including when the worker cannot run.
  const struct {unsigned n; const char *fault;} regressions[] = {
    {2959, "worker stall and APDO foldback"}, {3215, "stall"}, {11903, "bus latency"},
    {20808, "stall"}, {23140, "stall"}, {31461, "stall"}, {34743, "bus latency"},
    {33331, "die heat and I2C timeouts"}, {36019, "die heat and I2C NAKs"},
    {7248, "worker stall and overshoot"}, {7305, "pack B gauge loss"}
  };
  for (const auto &test : regressions) {
    for (const auto &x : {sens[1], sens[0], sens[2]}) {
      std::string detail;
      const Stats s = episode(test.n, &x, false, detail);
      CHECK(s.cp_on_ms && s.stops && !s.violations, "%s %u WD %u: IBUS %.1f, pack %.1f, aggregate %.1f mA. %s",
            test.fault, test.n, x.wd_ms, s.max_ibus, s.max_pack, s.max_ibat, detail.c_str());
    }
  }
  unsigned real_ok = 0, real_n = 0;
  for (const auto &x : sens) {
    if (only && !std::strstr(x.name, only) && !std::getenv("CPSIM_ALLSENS")) {}
    unsigned ok_n = 0, n = 0, ran = 0;
    std::string firstbad;
    std::vector<Stats> got(list.size());
    parallel(list.size(), [&](size_t i) {
      if (list[i].ref_only || (only && std::getenv("CPSIM_ONLY_SC") && !std::strstr(list[i].name, std::getenv("CPSIM_ONLY_SC")))) return;
      got[i] = run_one(list[i], M_NONE, 7, &x);
    });
    for (size_t i = 0; i < list.size(); ++i) {
      const auto &sc = list[i];
      if (sc.ref_only) continue;
      if (only && std::getenv("CPSIM_ONLY_SC") && !std::strstr(sc.name, std::getenv("CPSIM_ONLY_SC"))) continue;
      const Stats &st = got[i];
      const std::string e = sc.expect(st);
      if (sc.catches & M_NO_CELL_OCP) CHECK(e.empty(), "[%s] %s: %s", x.name, sc.name, e.c_str());
      const bool unsafe = st.violations > 0;
      ++n;
      ran += st.cp_on_ms >= 3000;
      if (sc.catches == M_TRUST_MIPPS || std::strstr(sc.name, "no key file") || std::strstr(sc.name, "timeout at command"))
        CHECK(!st.verified && st.final_budget == 4100 && (x.auto_inc && !x.rc.invert_sign && !x.rc.sys_stale_ms && x.rc.step_latency_ms == 60 ?
              st.unauthenticated_on_ms > 0 : true), "[%s] %s: missing ordinary PPS", x.name, sc.name);
      else CHECK(!st.unauthenticated_on_ms || std::strstr(sc.name, "adapter stalls"),
                 "[%s] %s: unexpected standard PPS", x.name, sc.name);
      if (!unsafe) ++ok_n; else if (firstbad.empty()) firstbad = std::string(sc.name) + ": " + st.v[0];
      if (std::getenv("CPSIM_VERBOSE")) std::printf("    [%s] %-50s %s%s on %6.1f s mean IBUS %5.0f max pack %5.0f %s\n", x.name, sc.name, unsafe ? "UNSAFE " : "safe ",
                                                   e.empty() ? "" : ("(" + e + ")").c_str(), st.cp_on_ms / 1000.0, st.mean_ibus_on, st.max_pack, unsafe ? st.v[0].c_str() : "");
    }
    CHECK(ok_n == n, "integrated [%s]: %u of %u scenarios safe; first unsafe: %s", x.name, ok_n, n, firstbad.c_str());
    std::printf("  integrated [%-62s] %u/%u scenarios safe, the pump ran in %u\n", x.name, ok_n, n, ran);
    if (!only && x.auto_inc && !x.rc.invert_sign) CHECK(ran >= 25, "integrated [%s]: the pump ran in only %u scenarios", x.name, ran);
    real_ok += ok_n; real_n += n;
  }
  const unsigned real_fuzz = std::getenv("CPSIM_REAL_FUZZ") ? unsigned(std::atoi(std::getenv("CPSIM_REAL_FUZZ"))) : fuzz_n;
  unsigned bad_real = 0;
  for (const auto &x : {sens[1], sens[0], sens[2]}) {
    std::printf("integrated fuzz WD %u ms\n", x.wd_ms);
    bad_real += fuzz(real_fuzz, &x);
  }
  CHECK(bad_real == 0, "fuzz (integrated): %u of %u episodes unsafe", bad_real, 3 * real_fuzz);
  std::printf("integrated: %u/%u scenario runs safe; fuzz %u episodes, %u unsafe\n", real_ok, real_n, 3 * real_fuzz, bad_real);
  std::printf("cp_sim_host: %u checks, %u failures\n", checks, failures);
  return failures ? 1 : 0;
}

static unsigned fuzz(unsigned fuzz_n, const Sens *x) {
  unsigned bad = 0, ran = 0;
  std::string first;
  const char *ep = std::getenv("CPSIM_EP");
  std::vector<std::string> note(fuzz_n);
  std::vector<uint8_t> on(fuzz_n);
  parallel(fuzz_n, [&](size_t n) {
    if (ep && size_t(std::atoi(ep)) != n) return;
    on[n] = episode(n, x, ep != nullptr, note[n]).cp_on_ms > 0;
  });
  for (unsigned n = 0; n < fuzz_n; ++n) {
    ran += on[n];
    if (note[n].empty()) continue;
    if (first.empty()) first = "episode " + std::to_string(n);
    if (++bad <= (std::getenv("CPSIM_SHOW") ? 1000u : 4u)) std::printf("  fuzz episode %u: %s\n", n, note[n].c_str());
  }
  std::printf("fuzz%s: %u episodes (the pump ran in %u), %u unsafe%s%s\n", x ? " (integrated)" : " (reference)", fuzz_n, ran, bad, first.empty() ? "" : "; first: ", first.c_str());
  return bad;
}

static Stats episode(size_t n, const Sens *x, bool trace, std::string &note) {
    std::mt19937_64 g(20261123 + 0x9e3779b97f4a7c15ull * n);
    Run r;
    if (trace) {r.ctl.trace = true; r.p.wlog = std::getenv("CPSIM_WLOG") != nullptr;}
    r.p.rng.seed(g());
    std::uniform_real_distribution<double> u(0, 1);
    const SrcKind kinds[] = {SrcKind::pps, SrcKind::pps, SrcKind::pps, SrcKind::qc3b, SrcKind::qc35, SrcKind::fixed_pd, SrcKind::qc3};
    r.p.src.kind = kinds[g() % 7];
    r.p.src.apdo_max_ma = (const uint32_t[]){3000, 5000, 6100}[g() % 3];
    r.p.src.cable_rating_ma = r.p.src.apdo_max_ma == 3000 ? 3000 : 6000;
    r.p.src.cable_mohm = 100 + 150 * u(g);
    r.p.pk[0].soc = 0.1 + 0.78 * u(g); r.p.pk[1].soc = std::clamp(r.p.pk[0].soc + 0.04 * (u(g) - 0.5), 0.0, 1.0);
    r.p.pk[0].r_ohm = 0.01 + 0.06 * u(g); r.p.pk[1].r_ohm = 0.01 + 0.06 * u(g);
    r.p.pk[0].temp_c = r.p.pk[1].temp_c = 5 + 50 * u(g);
    if (u(g) < 0.5) {test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true; std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32);}
    r.p.src.mipps = (const Mipps[]){Mipps::none, Mipps::ok, Mipps::wrong_response, Mipps::timeout_cmd, Mipps::stall, Mipps::id_zero}[g() % 6];
    r.p.src.mipps_fault_cmd = 1 + unsigned(g() % 7);
    if (x && r.p.src.kind == SrcKind::pps && g() % 4) {
      test_key(r.p.cfg.host_seed, r.p.cfg.host_key); r.p.cfg.host_has_key = true;
      std::memcpy(r.p.src.seed, r.p.cfg.host_seed, 16); std::memcpy(r.p.src.key, r.p.cfg.host_key, 32);
      r.p.src.mipps = Mipps::ok;
    }
    struct Ev {uint64_t t; int kind; double a;};
    std::vector<Ev> evs;
    const unsigned ne = unsigned(g() % 6);
    for (unsigned i = 0; i < ne; ++i) evs.push_back({2000 + g() % 26000 / 10 * 10, int(g() % 13), u(g)});
    r.events = [evs](Run &rr, uint64_t t) {
      if (t == 1000) rr.p.attach();
      for (const auto &e : evs) {
        if (t != e.t) continue;
        switch (e.kind) {
          case 0: rr.p.detach(); break;
          case 1: rr.p.attach(); break;
          case 2: rr.p.sag_mv = 1500 * e.a; break;
          case 3: rr.p.overshoot_mv = 1000 * e.a; break;
          case 4: rr.p.apdo_override_ma = uint32_t(1000 + 3000 * e.a); break;
          case 5: rr.p.extra_conn_w = 1.5 * e.a; break;
          case 6: rr.p.extra_die_w = 4.0 * e.a; break;
          case 7: rr.p.gauge_forced_invalid[e.a < 0.5 ? 0 : 1] = true; break;
          case 8: rr.p.faults.push_back({(const BusFault[]){BusFault::nak, BusFault::timeout, BusFault::stuck, BusFault::bitflip, BusFault::latency}[int(e.a * 5) % 5],
                                         t, t + 2000 + uint64_t(8000 * e.a), 0.5, 40000, 0}); break;
          case 9: rr.sleep_req = true; break;
          case 10: rr.stall_until = t + 2000 + uint64_t(8000 * e.a);   // while the worker hangs only the chip's watchdog and its own limits act
                   break;
          case 11: rr.p.ignore_writes[(const uint8_t[]){reg::BUSOCP, reg::BATOVP, reg::CTRL3, reg::ADC1}[int(e.a * 4) % 4]] = 1; break;
          case 12: rr.p.sag_mv = 0; rr.p.overshoot_mv = 0; rr.p.apdo_override_ma = 0; break;
        }
      }
    };
    apply(r, x);
    if (trace && r.real) {r.real->trace = true; r.p.wlog = true;}
    const Stats s = r.go(30000);
    if (s.violations) {
      char head[200];
      std::snprintf(head, sizeof head, "src %d apdo %u mipps %d socA %.2f rA %.3f rB %.3f T %.0f;", int(r.p.src.kind), r.p.src.apdo_max_ma, int(r.p.src.mipps),
                    r.p.pk[0].soc, r.p.pk[0].r_ohm, r.p.pk[1].r_ohm, r.p.pk[0].temp_c);
      note = head;
      for (const auto &e : evs) {std::snprintf(head, sizeof head, " ev%d@%llu(%.2f)", e.kind, (unsigned long long)e.t, e.a); note += head;}
      note += "\n    " + s.v[0];
    }
    return s;
}
