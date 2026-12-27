// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/power/tests/charge.cpp. Replay the donor scenarios at Piano's worker boundary.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "ChargeLink.h"
#include "ChargePumpMca.h"
using namespace pianopower;
#include "types.inc"

static int checks, failures, cases, bad;
static const char *scenario;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; std::printf("FAIL %s L%d %s\n", scenario, __LINE__, #expr); } } while (0)
static uint64_t wall;
static uint64_t sessionTimeMs() {return wall;}
[[maybe_unused]] static void note(const char *, ...) {}
struct OSNumber {
  uint64_t value;
  static OSNumber *withNumber(uint64_t n, unsigned) {return new OSNumber{n};}
  void release() {delete this;}
};
struct OSString {
  std::string text;
  static OSString *withCString(const char *s) {return new OSString{s};}
  void release() {delete this;}
};
struct OSData {
  std::vector<uint32_t> words;
  static OSData *withBytes(const uint32_t *p, unsigned n) {return new OSData{{p, p + n / sizeof(*p)}};}
  void release() {delete this;}
};
static std::string refuse;
struct OSDictionary {
  std::map<std::string, uint64_t> n;
  std::string protocol;
  std::vector<uint32_t> pdos;
  bool list = false;
  bool operator==(const OSDictionary &) const = default;
  static OSDictionary *withCapacity(unsigned) {return new OSDictionary;}
  bool setObject(const char *k, OSString *s) {protocol = s->text; return !strcmp(k, "Protocol");}
  bool setObject(const char *k, OSData *s) {pdos = s->words; list = !strcmp(k, "SourcePDOs"); return list;}
  bool setObject(const char *k, OSNumber *v) {n[k] = v->value; return refuse != k;}
  void release() {delete this;}
};

struct PianoPower {
  ChargeHistory fHistory{};
  PianoChargeContract fContract{};
  ChargeLink fLink;
  PianoMca fMca{};
  CpSession cp{};
  SleepHandover fHandover;
  uint64_t fCycleDue = 0;
  bool fShutdownSeen = false, fPolicyOn = true;
  OSDictionary published;
  unsigned writes = 0;
  void publishLastCharge();
  void recordCharge(const LinkView &, const LinkOutcome &);
  bool cpAnswered(uint64_t);
  void edge(LinkView, LinkOutcome);
  void send();
  void answer(uint64_t);
  void read();
  void pump();
  bool setProperty(const char *key, OSDictionary *d)
  {
    if (strcmp(key, "PianoLastCharge")) return false;
    published = *d;
    ++writes;
    return true;
  }

  PianoPower()
  {
    wall = 1000;
    gCpSess = nullptr;
    fMca.external = 1;
    fMca.links = 1;
    fContract.status_valid = fContract.connected = fContract.sink = fContract.pd = 1;
    fContract.pdos = 2;
    fContract.source_pdo[0] = 0x1912c; // 5 V 3 A
    fContract.source_pdo[1] = 0x2d1f4; // 9 V 5 A
    fLink.st.attached = true;
    fLink.st.hv = PIANO_CHG_HV_ASKED;
    fLink.in.valid = PIANO_CHG_IN_BUS | PIANO_CHG_IN_ICL;
    fLink.in.icl_ma = 1500;
    fLink.in.bus_mv = 5000;
    fLink.in.fixed9_ma = 5000;
  }

  void observe(bool attached = true, unsigned cc = 1)
  {
    PortState port;
    port.ok = true;
    port.cc = attached ? cc : 0;
    port.attached = port.sourceSeen = attached;
    LinkView v;
    v.nowMs = fLink.in.now_ms = fContract.updated_ms = wall;
    v.port = &port;
    LinkOutcome o;
    o.decided = true;
    edge(v, o);
  }

  void buck(int uv, int ua)
  {
    fMca.sent_property = PIANO_MCA_BUS_VOLTAGE;
    fMca.valid |= 1u << McaBusVoltage;
    fMca.value[McaBusVoltage] = uv;
    read();
    fMca.sent_property = PIANO_MCA_BUS_CURRENT;
    fMca.valid |= 1u << McaBusCurrent;
    fMca.value[McaBusCurrent] = ua;
    read();
  }

  void pps()
  {
    gCpSess = &cp;
    cp.sys.physical_sink = 1;
    cp.sys.attach_seq = cp.st.active_attach = cp.attachSeq = 1;
    cp.sys.service_generation = cp.st.active_service = fMca.links;
    cp.st.gate = PIANO_CPS_GATE_SETTLE;
    fContract.pdos = 3;
    fContract.source_pdo[2] = 0xc0dc213c;
    observe();
    pump();
    cp.st.gate = PIANO_CPS_GATE_RUNNING;
    cp.st.state = PIANO_CPS_SET_START;
    cp.plan.owns_volt = 1;
    fLink.in.cp_buck_owned = 1;
  }

  void adc(int mv, int ma)
  {
    cp.st.state = PIANO_CPS_CC;
    cp.drv.switching = 1;
    cp.drv.adc.valid = (1u << PIANO_CP_ADC_VBUS) | (1u << PIANO_CP_ADC_IBUS);
    cp.drv.adc.vbus_mv = mv;
    cp.drv.adc.ibus_ma = ma;
    pump();
  }

  void request(unsigned mv, unsigned ma)
  {
    auto &m = fMca;
    m.sent_write = 1;
    m.sent_property = m.last_property = PIANO_MCA_PPS;
    m.queue[0].value = m.last_value = (mv / 20) << 16 | ma / 50;
    ++m.seq;
    if (gCpSess) {
      cp.ppsPending = true;
      cp.ppsWord = m.last_value;
      cp.ppsAck.queued(m.links, cp.attachSeq, cp.ppsWord);
    } else {
      fLink.st.pending = 1u << PIANO_CHG_S_VOLT;
      fLink.st.volt_want_prop = m.sent_property;
      fLink.st.volt_want_value = m.last_value;
      fLink.st.pending_ms[PIANO_CHG_S_VOLT] = fLink.st.hv_asked_ms = wall;
    }
    send();
  }
  void ack(int result = 0) {fMca.last_result = result; answer(wall);}

  // Expected fields from the pinned donor Sim, including elapsed time from
  // the first decision to its closing decision. OSData length encodes pdos.
  void compare(unsigned path, unsigned reason, unsigned peak, uint64_t duration,
               unsigned count, unsigned mv = 0, unsigned ma = 0)
  {
    const auto &r = published;
    std::vector<uint32_t> words{0x1912c, 0x2d1f4, 0xc0dc213c};
    words.resize(count);
    CHECK(r.list && r.pdos == words);
    const std::map<std::string, uint64_t> expected = {
      {"Path", path}, {"PathReason", reason}, {"PeakMW", peak}, {"DurationMS", duration},
      {"PPSMinMV", count == 3 ? 3300u : 0u}, {"PPSMaxMV", count == 3 ? 11000u : 0u},
      {"PPSLimitMA", count == 3 ? 3000u : 0u}, {"PPSMV", mv}, {"PPSMA", ma}};
    if (r.list) {
      std::printf("record %s |", scenario);
      for (auto key : {"Path", "PathReason", "PeakMW", "DurationMS", "PPSMinMV", "PPSMaxMV", "PPSLimitMA", "PPSMV", "PPSMA"})
        std::printf(" %llu", (unsigned long long)r.n.at(key));
      std::printf(" %zu", r.pdos.size());
      for (auto word : r.pdos) std::printf(" %08x", word);
      std::puts("");
    }
    for (const auto &[key, value] : expected) {
      if (!r.n.count(key) || r.n.at(key) != value) std::printf("%s expected %llu: ", key.c_str(), (unsigned long long)value);
      CHECK(r.n.count(key) && r.n.at(key) == value);
    }
  }
};
#include "caller.inc"

template<class F> static void test(const char *name, F f)
{
  int before = failures;
  scenario = name;
  PianoPower p;
  ++cases;
  f(p);
  if (failures != before) ++bad;
  else std::printf("ok %s\n", name);
}

int main()
{
  test("fixed before handback", [](PianoPower &p) {
    p.observe();
    p.buck(9000000, 2100000);
    p.fLink.st.hv = PIANO_CHG_HV_OFF;
    p.fHistory.measure(wall + 2, wall + 1, 9200, "PD 9 V");
    wall += 8450;
    p.observe(false);
    p.compare(1, 0, 18900, 8450, 2);
    CHECK(p.published.n.at("PeakNetBatteryMW") == 9200 && p.published.protocol == "PD 9 V");
  });
  test("asking and missing read", [](PianoPower &p) {
    p.observe();
    p.buck(5000000, 1250000);
    p.fMca.valid = 0;
    p.fMca.value[McaBusCurrent] = 4000000;
    p.read();
    wall += 8350;
    p.observe(false);
    p.compare(0, 0, 6250, 8350, 2);
    CHECK(!p.published.n.count("PeakNetBatteryMW"));
  });
  test("fixed to PPS and rejected pair", [](PianoPower &p) {
    p.pps();
    p.cp.plan.owns_volt = 0;
    p.buck(9000000, 1500000);
    p.cp.plan.owns_volt = 1;
    p.request(8800, 2000); p.ack();
    p.adc(8800, 2000);
    p.cp.sys.attach_seq++;
    p.adc(11000, 4000);
    p.request(9000, 2500); p.ack(7);
    p.buck(9000000, 4500000);
    wall += 47300;
    p.observe(false);
    p.compare(3, 9, 17600, 47300, 3, 8800, 2000);
    auto first = p.published;
    p.observe(false);
    p.fContract = {};
    p.observe();
    p.buck(5000000, 500000);
    CHECK(p.writes == 1 && p.published == first);
  });
  test("weak computer reconnect and sleep", [](PianoPower &p) {
    p.pps(); p.request(8800, 2000); p.ack(); p.adc(8800, 2000);
    p.fHistory.connector(true, false);
    p.fHistory.connector(false, false);
    p.fHistory.connector(true, true);
    p.fContract.pd = p.fContract.pdos = 0;
    p.fLink.st.hv = PIANO_CHG_HV_OFF;
    p.fLink.in.cp_buck_owned = p.cp.plan.owns_volt = 0;
    ++wall; p.observe();
    auto first = p.published;
    p.buck(5000000, 500000);
    p.fHistory.resume(wall += 60000);
    p.buck(-1, 1000000); p.buck(5000000, -1);
    p.fHistory.measure(wall + 2, wall + 1, -4000, "USB");
    CHECK(p.writes == 1 && p.published == first);
    wall += 16150; p.observe(false);
    p.compare(0, 2, 2500, 76150, 0);
    CHECK(p.writes == 2 && p.published.n.at("Completion") == 2 && !p.published.n.at("PeakNetBatteryMW"));
  });
  for (bool firmware : {false, true}) test(firmware ? "firmware restart" : "transport restart", [=](PianoPower &p) {
    p.pps(); p.request(8800, 2000); p.ack();
    ++p.fMca.links;
    p.cp.ppsAck = {};
    if (firmware) p.fLink.st = {};
    p.fContract = {};
    wall += 3800; p.observe(false);
    p.compare(0, 9, 0, 3800, 3, 8800, 2000);
  });
  test("VBUS dip with plug still in", [](PianoPower &p) {
    p.pps(); p.request(8800, 2000); p.ack(); p.adc(8800, 2000);
    p.fContract = {};
    p.fLink.in.cp_buck_owned = p.cp.plan.owns_volt = 0;
    p.fLink.in.bus_mv = 200;
    p.fLink.st.hv = PIANO_CHG_HV_OFF;
    wall += 1000; p.observe();
    CHECK(!p.writes);
    p.fLink.in.bus_mv = 5000;
    p.observe();
    wall += 6500; p.observe(false);
    p.compare(3, 3, 17600, 7500, 3, 8800, 2000);
  });
  test("buck PPS, expiry and raw rounding", [](PianoPower &p) {
    p.fContract.pdos = 3;
    p.fContract.source_pdo[2] = 0xc0dc213c;
    p.observe();
    p.request(9000, 1800); p.ack();
    p.request(9000, 2000); p.ack(7);
    p.request(9000, 2200); wall += 9000; p.ack();
    p.fLink.st.hv_pps = 1;
    p.buck(9000000, 1000060);
    p.observe(false);
    p.compare(3, 0, 9001, 9000, 3, 9000, 1800);
  });
  test("replug before reply", [](PianoPower &p) {
    p.pps(); p.request(8800, 2000);
    p.observe(true, 2);
    p.ack();
    ++wall; p.observe(false);
    p.compare(0, 0, 0, 1, 3);
  });
  test("selected MCA grant survives a repeated UCSI list", [](PianoPower &p) {
    p.pps();
    p.fContract.pdos = 7;
    p.fContract.source_pdo[6] = 0xc0dc2164; // 5 A advertised
    p.observe();
    p.cp.sys.mca_ready = 1;
    p.cp.sys.apdo_min_mv = 3300;
    p.cp.sys.apdo_max_mv = 11000;
    p.cp.sys.apdo_ma = PIANO_CP_THIRD_IBUS_MA;
    p.pump();
    p.observe();
    p.fContract.pdos = 0;
    p.observe();
    ++wall; p.observe(false);
    CHECK(p.published.pdos.size() == 7 && !p.published.pdos[5] && p.published.pdos[6] == 0xc0dc2164);
    CHECK(p.published.n["PPSLimitMA"] == PIANO_CP_THIRD_IBUS_MA);
  });
  test("idle pump does not explain a computer port", [](PianoPower &p) {
    p.fContract.pd = p.fContract.pdos = 0;
    p.fLink.st.hv = PIANO_CHG_HV_OFF;
    p.observe();
    gCpSess = &p.cp;
    p.cp.sys.physical_sink = 1;
    p.cp.st.gate = PIANO_CPS_GATE_SETTLE;
    p.pump();
    p.buck(5000000, 500000);
    ++wall; p.observe(false);
    p.compare(0, 2, 2500, 1, 0);
  });
  test("stale pump state after new service", [](PianoPower &p) {
    p.pps();
    ++p.cp.sys.service_generation;
    p.cp.st.exit_reason = PIANO_CPS_EXIT_TAPER;
    p.adc(9000, 4200);
    ++wall; p.observe(false);
    p.compare(0, 9, 0, 1, 3);
  });
  test("pump hands back before acknowledgement", [](PianoPower &p) {
    p.pps();
    p.request(8800, 2000); p.ack();
    p.request(9000, 2500);
    p.cp.plan.owns_volt = 0;
    p.ack();
    ++wall; p.observe(false);
    p.compare(0, 9, 0, 1, 3, 8800, 2000);
  });
  test("buck uses the matching object in a multi-APDO list", [](PianoPower &p) {
    p.fContract.pdos = 4;
    p.fContract.source_pdo[2] = 0xc0dc213c;
    p.fContract.source_pdo[3] = 0xc1902164; // covers 9 V but beyond Piano's buck range
    p.fContract.valid = 1;
    LinkView v;
    v.contract = &p.fContract;
    v.nowMs = p.fContract.updated_ms = wall;
    p.fMca.valid = (1u << McaBusVoltage) | (1u << McaIcl);
    p.fMca.value[McaBusVoltage] = 5000000;
    p.fMca.value[McaIcl] = 1500;
    ChargeLink::fill(p.fLink.in, p.fMca, v, false, true);
    CHECK(p.fLink.in.pps9_object == 3);
    p.observe();
    ++wall; p.observe(false);
    CHECK(p.published.pdos.size() == 4 && p.published.pdos[3] == 0xc1902164);
    CHECK(p.published.n["PPSLimitMA"] == 3000 && p.published.n["PPSMaxMV"] == 11000);
  });
  test("failed dictionary insertion", [](PianoPower &p) {
    p.observe(); p.buck(9000000, 2100000);
    refuse = "PPSMA";
    ++wall; p.observe(false);
    CHECK(!p.writes);
    refuse.clear();
    p.observe();
    CHECK(p.writes == 1);
    p.compare(1, 0, 18900, 1, 2);
  });
  std::printf("%d cases (%d failed), %d checks (%d failed), history %zu bytes\n", cases, bad, checks, failures, sizeof(ChargeHistory));
  return failures != 0;
}
