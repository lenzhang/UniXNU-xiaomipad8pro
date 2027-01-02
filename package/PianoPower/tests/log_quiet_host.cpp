// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by run-charge-host.sh alongside the real C policy and MCA codec.
#include "../ChargeLog.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <vector>

using namespace pianopower;
using Lines = std::vector<std::string>;

struct Output {
  Lines state, console;
  void operator()(bool show, const char *fmt, ...) __attribute__((format(printf, 3, 4))) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    assert(n >= 0 && size_t(n) < sizeof line);
    state.emplace_back(line);
    if (show) console.emplace_back(line);
  }
};

static std::vector<Output> replay(bool verbose) {
  ChargeLog log;
  PianoChargeState s{};
  PianoChargePlan p{};
  PianoChargeInput x{};
  PianoChargeContract c{};
  PianoChargeConfig cfg{};
  PianoMca mca{};
  GaugeAlerts alerts;
  GaugeReading packs[2];
  piano_board_temps board{};
  BatteryValues battery;
  battery.timeRemaining=7;
  c.pdos=1;
  c.source_pdo[0]=10;
  std::vector<Output> steps;
  for (unsigned i=0; i<8; ++i) {
    Output out;
    const int path=i>=2?PIANO_CHG_PATH_PD_5V:PIANO_CHG_PATH_NONE;
    if (i==3) { ++c.stage; ++s.hold; packs[1].ok=true; board.valid=1; }
    if (i==4) { battery.percent=1; battery.external=true; c.source_pdo[0]=11; }
    if (i==5 || i==6) {
      c.last_error=PIANO_CONTRACT_TIMEOUT;
      packs[0].error=I2cResult::refused;
      p.why_off=PIANO_CHG_OFF_FAULT;
      mca.last_result=-1;
    } else {
      c.last_error=0; packs[0].error=I2cResult::ok; p.why_off=0; mca.last_result=0;
    }
    c.seq=i;
    x.bus_mv=int(i);
    packs[0].currentMa=-int(i);
    battery.voltageMv=i;
    auto line=[&](bool show, const char *fmt, auto... args){out(show,fmt,args...);};
    log.buck(s,p,x,c,cfg,mca,alerts,packs,&board,i,0,i,0,0,0,false,path,int(i),-int(i),false,0,false,verbose,line);
    log.battery(battery,i,verbose,line);
    steps.push_back(out);
  }
  return steps;
}

// The owner's tablet 2 on 2027-01-02, two lines of each kind a second: the pump carries the charge, UCSI's word for the vendor object does
// not decode (error 6), the last voltage was given up for a read-back (fallback 6), and the readings move.
static void steadyMinute() {
  ChargeLog log;
  PianoChargeState s{};
  PianoChargePlan p{};
  PianoChargeInput x{};
  PianoChargeContract c{};
  PianoChargeConfig cfg{};
  PianoMca mca{};
  GaugeAlerts alerts;
  GaugeReading packs[2];
  piano_board_temps board{};
  BatteryValues battery;
  s.hv_pps = 1;
  p.icl_ma = 1500; p.fcc_ma = 2000; p.fv_mv = 4650; p.fallback = PIANO_CHG_FALLBACK_READBACK; p.charge = 1;
  c.generation = 98; c.last_error = PIANO_CONTRACT_RDO; c.status_valid = c.connected = c.sink = c.pd = 1;
  x.valid = PIANO_CHG_IN_PD_UNMAPPED;
  mca.last_property = PIANO_MCA_PPS;
  battery.external = battery.charging = battery.known = true;
  packs[0].ok = packs[1].ok = true;
  Lines console;
  const auto pass = [&](unsigned i) {
    const uint64_t now = 2657000 + i * 500;
    c.seq = 539 + i / 10; c.updated_ms = now; c.in_flight = i % 7 == 3; c.stage = i % 7 == 3 ? 4 : 0;
    c.rdo = 0x5303a64fu + ((i / 9) % 5 << 9);            // the pump's 20 mV steps
    mca.last_value = 30605391u + ((i / 9) % 5 << 16);
    mca.timeouts = i / 40;
    x.bus_mv = 8366 + int(i % 11); x.ibus_ma = 1494 + int(i % 5);
    packs[0].currentMa = packs[1].currentMa = 2010 + int(i % 13);
    battery.percent = 50 + i / 60; battery.voltageMv = 4075 + i % 3;
    auto line = [&](bool show, const char *fmt, auto... args) {
      char text[512];
      snprintf(text, sizeof text, fmt, args...);
      if (show) console.emplace_back(text);
    };
    log.buck(s, p, x, c, cfg, mca, alerts, packs, &board, now, now, i, 0, 0x1f, 0x12, false, PIANO_CHG_PATH_PD_5V, 12436 + int(i % 7) * 31,
             16384 + int(i % 9) * 400, true, 0, false, false, line);
    log.battery(battery, now / 1000, false, line);
  };
  pass(0);
  assert(console.size() >= 10);                          // what there is, once
  console.clear();
  for (unsigned i = 1; i <= 120; ++i) pass(i);
  printf("steady minute: %zu lines%s%s\n", console.size(), console.empty() ? "" : ", the first: ", console.empty() ? "" : console[0].c_str());
  assert(console.empty());
  p.icl_ma = 500;                                        // a limit
  pass(121);
  assert(console.size() == 1 && console[0].find("buck-fast:") == 0 && console[0].find("icl=500") != std::string::npos);
  console.clear();
  c.last_error = 0;                                      // the kind of contract
  pass(122);
  assert(console.size() == 1 && console[0].find("buck-contract:") == 0);
  console.clear();
  alerts.isc[0] = 3;                                     // a fault
  pass(123);
  assert(!console.empty());
  console.clear();
  pass(124);
  assert(console.empty());
}

static void writes() {
  ChargeLog log;
  PianoMca m{};
  const auto pps = [](uint32_t mv, uint32_t ma) {return (mv / 20) << 16 | ma / 50;};
  const auto write = [&](uint32_t property, uint32_t value, int result = 0, uint64_t attach = 1) {
    m.last_property = property; m.last_value = value; m.last_result = result;
    return log.write(m, attach);
  };
  assert(write(PIANO_MCA_PPS, pps(9340, 3950)) && !write(PIANO_MCA_PPS, pps(9340, 3950)));       // 30605391, every four seconds
  assert(pps(9340, 3950) == 30605391);
  for (unsigned mv = 9360; mv <= 9820; mv += 20) assert(!write(PIANO_MCA_PPS, pps(mv, 3950)));   // the loop's steps
  assert(write(PIANO_MCA_PPS, pps(9840, 3950)) && !write(PIANO_MCA_PPS, pps(9820, 3950)));
  assert(write(PIANO_MCA_PPS, pps(9820, 3000)) && write(PIANO_MCA_PPS, pps(9820, 3000), -5) && write(PIANO_MCA_PPS, pps(9820, 3000)));
  assert(write(PIANO_MCA_ICL, 500) && write(PIANO_MCA_ICL, 500) && !write(PIANO_MCA_PPS, pps(9820, 3000)));
  assert(write(PIANO_MCA_PD_FIXED, 5000) && write(PIANO_MCA_PPS, pps(9820, 3000)) && write(PIANO_MCA_PPS, pps(9820, 3000), 0, 2));
  puts("PASS writes: the pump's repeated request is shown by its current, its answer and half volts");
}

int main() {
  const auto loud=replay(true), quiet=replay(false);
  const Lines baseline{
    "buck-fast: seq=0 path=none hv=0 pps=0 qc=0 budget=0 icl=0 fcc=0 in=0 mW battery=0 mW fv=4400 fv_why=NONE hot=0 hold=0 fallback=0 [PianoFastChargeV1]",
    "buck: seq=0 gen=0 link=0 raw=-1 effective=0 valid=0 connector=0 sink=0 pd=0",
    "buck-contract: gen=0 seq=0 rdo=0 protocol=0 mv=0 ma=0 error=0 status unknown/stale stage=0 inflight=0 quarantine=0 cci=0 cmd=0 control=0 obj=0 unmapped=0 mca_pdos=255",
    "buck-source: pd=-1 list=-1 used=0 offers=0/0/0 ask=0/0/0 origin=0 features=0 status=0 class=0 why=0 rp=0 volt=0:0/0:0 hv_ms=0 left=0/0/0/0",
    "buck-pdo: gen=0 index=1 raw=0xa",
    "buck-current: seq=0 icl=0/0 rb=0 fcc=0/0 fcc_rb=unknown bus=0/0 fv=0/0 valid=0",
    "buck-health: seq=0 rev=0 enabled=0 stop=0 resume=0 hold=0 desired=0 pending=1 applied=0 reason=0 inhibit=0",
    "buck-safety: seq=0 valid=0 cp=0 lpd=-1 dtpt=0 ack=0/0/0 timeout=0 fallback=0",
    "buck-reobserve: PianoBuckReobserveV6 seq=0 uptime=0 tried=0 ok=0 total=0 first=0/0/0/0 final=0/0/0/0",
    "buck-board: seq=0 valid=0 age=0/0/0/0",
    "buck-pack: seq=0 pack=0 valid=0 soc=0 ma=0 temp=0 isc=0 soa=0 age=0 mv=0 error=0 failed=0",
    "buck-pack: seq=0 pack=1 valid=0 soc=0 ma=0 temp=0 isc=0 soa=0 age=0 mv=0 error=0 failed=0",
    "[0s] ps: 0 %, on battery, 0 mV, 0 mA (instant 0), 0/0 mAh (design 0), 0 cycles, time remaining 7 min"
  };
  assert(loud[0].console==baseline);
  const std::vector<std::vector<unsigned>> wanted{
    {0,1,2,3,4,5,6,7,8,9,10,11,12}, {}, {0,5}, {6,9,11}, {4,12}, {2,6,7,10}, {}, {2,6,7,10}   // a fault that stays is no news
  };
  unsigned printed=0;
  for (unsigned i=0; i<wanted.size(); ++i) {
    assert(loud[i].state==loud[i].console && quiet[i].state==loud[i].state);
    Lines expected;
    for (auto j:wanted[i]) expected.push_back(loud[i].console[j]);
    assert(expected==quiet[i].console);
    printed+=expected.size();
  }
  printf("PASS power: 104 original records, %u quiet; contract, MCA, charge and pack faults, each once, plus recovery\n",printed);
  steadyMinute();
  writes();
}
