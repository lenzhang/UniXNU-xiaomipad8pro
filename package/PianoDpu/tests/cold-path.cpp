// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "cold-model.h"

// ------------------------------------------------------------------------------------------------------- the tests
static void packets()
{
  const uint8_t one[] = {0x28}, two[] = {0xff, 0x20};
  CHECK(panel::dcsWrite(one, 1).words[0] == panel::dcsShort(0x28).words[0]);
  const auto p = panel::dcsWrite(two, 2);
  CHECK(p.count == 2 && p.dmaBytes == 8 && p.words[0] == 0xc0390002 && p.words[1] == 0x20ff);
  // The light sleep's guard is unchanged: only its four commands.
  Model m;
  CHECK(!panel::sendDcs(m, 0x51, panel::Options()).ok && m.reg.empty());
}

static void guard()
{
  CHECK(storeAllowed(pinIo(kPanelResetGpio)) && !storeAllowed(pinCfg(kPanelResetGpio)) && !storeAllowed(pinIo(15)));
  CHECK(storeAllowed(kGcc + kGccDispHfAxi) && !storeAllowed(kGcc + kGccDispAhb));
  CHECK(!storeAllowed(kSmmu) && !storeAllowed(kRegDma) && !storeAllowed(0x0aea0000) && !storeAllowed(kDispCc + 0x2000));
  CHECK(!storeAllowed(kDispCc + kCcNonGdscAhb) && storeAllowed(kDispCc + kCcMdssGdsc) && !storeAllowed(kMdss));
  CHECK(storeAllowed(kDsiPll[1] + kPllSystemMuxes) && storeAllowed(kDsiPhy[1] + kDsiPhyLanes + 4 * kDsiPhyLaneStride + 0x18));
}

static void cycle(unsigned depth, uint32_t ahbCfg = kAhbOnXo)
{
  Model m;
  Boot b = boot(m, ahbCfg);
  if (depth >= kLink) slaveAsLinux(b);
  const bool pll1 = ahbCfg != kAhbOnXo;
  Snapshot s;
  const char *why = "";
  CHECK(capture(m, depth, s, &why) && s.valid);
  if (depth >= kMdssDepth) CHECK(s.ccUse == (pll1 ? 3u : 1u) && s.ccRefused < 0);
  const Report off = powerOff(m, s);
  CHECK(off.ok && off.reached == depth && !off.refused);
  CHECK(!m.vddioOn);
  for (unsigned g : kPins) CHECK(!(m.get(pinIo(g)) & kPinOut));
  if (depth >= kLink) CHECK(!(m.get(kDsiPll[0] + kPllStatusOne) & 1u) && m.get(kDsiPhy[0] + kPhyCtrl0) == 0 && !m.branchOn(kCcByte[0]));
  if (depth >= kMdssDepth) {
    CHECK(!m.gdscOn() && m.get(kDispCc + kCcPll[0] + kPllOpmode) == 0 && !(m.get(kDispCc + kCcPll[1] + kPllMode) & kPllOutctrl));
    CHECK(!(m.get(kGcc + kGccDispHfAxi) & kCbcrEnable));
    m.mmcx = false;
    m.collapseMmcx();
    m.mmcx = true;   // the caller's completed ACTIVE vote
  }
  for (unsigned l = 0; l < 2; ++l) CHECK(m.dcs[l] == std::vector<Bytes>({{panel::kDcsDisplayOff}, {panel::kDcsSleepIn}}));
  for (auto &d : m.dcs) d.clear();
  const size_t first = m.events.size();
  const Report on = powerOn(m, s, depth);
  CHECK(on.ok && !on.refused && on.dcsSent == paneltables::kOnCommandReplayWrites + 3 && !on.dcsFailed);
  interruptsOn(m, s);
  for (unsigned l = 0; l < 2; ++l) CHECK(m.dcs[l] == expectedOn());
  CHECK(m.vddioOn && m.get(kDsi[0] + kDsiCtrl) == kCtrlVideo && m.get(kDsi[1] + kDsiCtrl) == kCtrlVideo);
  CHECK(differences(m, b, true) == 0);
  CHECK(!(m.get(kDsi[0] + kDsiIntrCtrl) & kDsiIntrMasks) && !(m.get(kDsi[1] + kDsiIntrCtrl) & kDsiIntrMasks));
  // P81 AVDD, AVEE, physical 0/10, 1/3, 0/3, 1/15.
  const std::vector<Model::Event> up(m.events.begin() + long(first), m.events.end());
  CHECK(up.size() == 7 && up[0].what == -1 && up[1].what == int(kPanelVspGpio) && up[2].what == int(kPanelVsnGpio));
  if (up.size() == 7) {
    for (unsigned i = 1; i <= 3; ++i) CHECK(up[i].us - up[i-1].us >= 2000);
    CHECK(up[3].what == int(kPanelResetGpio) && !up[3].on && up[4].on && !up[5].on && up[6].on);
    CHECK(up[4].us - up[3].us >= 10000 && up[5].us - up[4].us >= 3000 && up[6].us - up[5].us >= 3000);
  }
  // The rebuilt hosts: the power-on's TEST_PATTERN_GEN_CTRL and the boot chain's words it changed reported, every configuration
  // word back as the boot chain left it (the command engine's as the tablet's boot chain sets them), DMA_CMD_OFFSET left alone.
  if (depth >= kLink) {
    CHECK(on.dsiChecked && on.tpgFound[0] == (depth >= kMdssDepth ? kTpgPowerOn : 0u) && on.tpgFound[1] == on.tpgFound[0]);
    const unsigned reset = depth >= kMdssDepth ? 3u : 0u;
    CHECK(on.resetDiffer[0] == reset && on.resetDiffer[1] == reset && on.resets == 2 * reset);
    if (reset) CHECK(on.reset[0].off == 0x040 && on.reset[0].was == 0x06100006u && on.reset[0].now == 0x06100008u);
    CHECK(on.dsiDiffer[0] == 0 && on.dsiDiffer[1] == 0 && on.diffs == 0);
    for (unsigned l = 0; l < 2; ++l) {
      CHECK(m.get(kDsi[l] + 0x040) == 0x06100008u && (m.get(kDsi[l] + 0x040) & 0xfu) == 8u);   // CMD_CFG0 DST_FORMAT RGB888
      CHECK(m.get(kDsi[l] + 0x044) == 0x00013c2cu);   // CMD_CFG1: 0x2c, 0x3c, INSERT_DCS_COMMAND
      CHECK(m.get(kDsi[l] + 0x1b8) == 0x00110006u);   // CMD_MODE_MDP_CTRL2: BURST_MODE, DATABUS_WIDEN
      CHECK(!std::count(m.stored.begin(), m.stored.end(), kDsi[l] + kDmaCmdOffset));
    }
  } else {
    CHECK(!on.dsiChecked);
  }
  if (depth >= kMdssDepth) {
    CHECK(m.pllRuns(0) && m.pllRuns(1) == pll1);
    // An unused PLL is neither stopped nor rebuilt.
    if (!pll1) CHECK(m.storesIn(kDispCc + kCcPll[1], kDispCc + kCcPll[1] + 0x40) == 0);
    CHECK(m.get(kMdp + kCtlBase + kCtlFlush) == 0xa04603c7u);
    CHECK(m.get(kMdp + kCtlBase + kCtlIntfFlush) == slices::kIntfFlushDsi && m.get(kMdp + kCtlBase + kCtlDscFlush) == 3);
  }
  noViolations(m);
}

// dsi_pll_vco_prepare with a bonded slave: both biases, then dsi_pll_v7_2_program_slave (the slave's OUTDIV_RATE from the master's,
// CLK_CFG0 the master's pixel divider with bit divider 1, CLK_CFG1's DSICLK_SEL from the master's, PERF_OPTIMIZE as the master's),
// then the master PLL started. The slave's own words, kept or lost with the GDSC, are not what it gets back.
static void slavePll()
{
  for (unsigned depth : {kLink, kMdssDepth}) {
    Model m;
    boot(m);
    m.reg[kDsiPll[0] + 0x154] = 0x01;
    m.reg[kDsiPhy[1] + kPhyClkCfg0] = 0x52;
    m.reg[kDsiPll[1] + 0x260] = 0x24;
    Snapshot s;
    const char *why = "";
    CHECK(capture(m, depth, s, &why));
    CHECK(powerOff(m, s).ok);
    if (depth >= kMdssDepth) m.collapseMmcx();
    CHECK(powerOn(m, s, depth).ok);
    const uint32_t want[4] = {0x01, 0x41, 0x01, pllValue(0x260)};
    for (unsigned k = 0; k < 4; ++k) CHECK(m.slaveAtStart[k] == want[k]);
    CHECK(m.get(kDsiPll[1] + 0x154) == 0x01 && m.get(kDsiPhy[1] + kPhyClkCfg0) == 0x41 && m.get(kDsiPhy[1] + kPhyClkCfg1) == 0x35 &&
          m.get(kDsiPll[1] + 0x260) == pllValue(0x260));
    noViolations(m);
  }
}

// A scaled desktop left on the pipes over a sleep: the scaler's words come back from the capture, the filter's memory, which goes with
// the power, from the formula and before the flush. Without the separable filter nothing is written there.
static void scalerFilter()
{
  for (const uint32_t filter : {2u, 3u}) {
    Model m;
    boot(m);
    for (unsigned v = 0; v < kVigCount; ++v) m.reg[kMdp + kPipes[v].base + 0xa04] = v < 2 ? 0x80004001u | filter << 16 : 0;
    Snapshot s;
    const char *why = "";
    CHECK(capture(m, kMdssDepth, s, &why) && powerOff(m, s).ok);
    m.collapseMmcx();
    m.stored.clear();
    CHECK(powerOn(m, s, kMdssDepth).ok);
    const auto flush = std::find(m.stored.begin(), m.stored.end(), kMdp + kCtlBase + kCtlFlush);
    for (unsigned v = 0; v < kVigCount; ++v) {
      const uint64_t b = kMdp + kPipes[v].base;
      const bool on = v < 2 && filter == 2;
      CHECK(m.storesIn(b + 0xb00, b + 0xb00 + 4 * scaler::kFilterWords) == (on ? scaler::kFilterWords : 0u));
      CHECK(m.storesIn(b + 0xa4c, b + 0xa50) == (on ? 1u : 0u));
      if (!on) continue;
      for (unsigned i = 0; i < scaler::kFilterWords; ++i) CHECK(m.get(b + 0xb00 + 4 * i) == scaler::kFilter.word[i]);
      CHECK(std::find(m.stored.begin(), flush, b + 0xa4c) != flush);
    }
    noViolations(m);
  }
}

// True Tone's matrix on through a sleep: every pipe's UCSC comes back as the driver wrote it, also if only its control word reads back.
static void ucscKept()
{
  Model m;
  Boot b = boot(m);
  slaveAsLinux(b);
  m.ucscWriteOnly = true;
  pcc::Matrix warm = pcc::identity();
  warm.m[0][1] = pcc::kOne / 8;
  warm.m[2][2] = pcc::kOne / 2;
  const ucsc::Words words = ucsc::words(warm);
  for (unsigned p : slices::kUcscPipes)
    for (unsigned k = 0; k < kUcscWords; ++k) b.set(m, slices::ucscReg(p, k), words.w[k]);
  Snapshot s;
  const char *why = "";
  CHECK(capture(m, kMdssDepth, s, &why));
  s.setUcsc(words);
  CHECK(powerOff(m, s).ok);
  m.collapseMmcx();
  m.stored.clear();
  CHECK(powerOn(m, s, kMdssDepth).ok && differences(m, b, true) == 0);
  // Ahead of the flush that latches them with the first frame.
  const auto flush = std::find(m.stored.begin(), m.stored.end(), kMdp + kCtlBase + kCtlFlush);
  for (unsigned p : slices::kUcscPipes)
    for (unsigned k = 0; k < kUcscWords; ++k) CHECK(std::find(m.stored.begin(), flush, slices::ucscReg(p, k)) != flush);
  noViolations(m);
}

// A DSI PLL that does not lock: the rebuild stops there, with no access to the hosts behind their never-started clocks.
static void pllFails()
{
  Model m;
  boot(m);
  Snapshot s;
  const char *why = "";
  CHECK(capture(m, kMdssDepth, s, &why));
  CHECK(powerOff(m, s).ok);
  m.collapseMmcx();
  m.failDsiPll = true;
  const Report on = powerOn(m, s, kMdssDepth);
  CHECK(!on.ok && std::string(on.failed) == "the DSI PLL did not lock" && std::string(on.step) == "PLL on");
  CHECK(m.dcs[0].size() == 2 && !(m.get(kDsiPhy[0] + kPhyPllCntrl) & 1u));
  noViolations(m);
}

// A power-off step that fails (VBIF never acknowledges) releases the halt and stays at kLink; the undo rebuilds only the link and
// panel without touching MDP or VBIF on the uncollapsed MDSS GDSC, giving the boot's state back.
static void offFailsUndo()
{
  Model m;
  Boot b = boot(m);
  b.set(m, kMdp + kTopIntrEn, 0x100);
  slaveAsLinux(b);
  Snapshot s;
  const char *why = "";
  CHECK(capture(m, kMdssDepth, s, &why));
  m.failVbif = true;
  const Report off = powerOff(m, s);
  CHECK(!off.ok && off.reached == kLink && std::string(off.failed) == "VBIF's AXI port did not halt" && m.gdscOn());
  CHECK(!(m.get(kVbif + kVbifAxiHalt0) & 1u) && m.get(kVbif + kVbifClkOn) == 0);
  m.failVbif = false;
  m.stored.clear();
  const Report undo = powerOn(m, s, off.reached);
  CHECK(undo.ok && m.storesIn(kMdp, kMdp + kMdpBytes) == 0 && m.storesIn(kVbif, kVbif + 0x1000) == 0 && differences(m, b, true) == 0);
  noViolations(m);
}

// Display-off that does not go out: no supply changed; the undo resumes the hosts and the panel.
static void dcsFailsUndo()
{
  Model m;
  const Boot b = boot(m);
  Snapshot s;
  const char *why = "";
  CHECK(capture(m, kMdssDepth, s, &why));
  m.failDcs = true;
  const Report off = powerOff(m, s);
  CHECK(!off.ok && off.reached == kHosts && off.dcsFailed == 1 && off.lastDcs == panel::kDcsDisplayOff && m.vddioOn);
  for (unsigned g : kPins) CHECK(m.get(pinIo(g)) & kPinOut);
  m.failDcs = false;
  const Report undo = powerOn(m, s, off.reached);
  CHECK(undo.ok && m.dcs[0] == expectedOn());
  CHECK(differences(m, b, true) == 0);
  noViolations(m);
}

static void refusals()
{
  const char *why = "";
  Snapshot s;
  {
    Model m;
    boot(m);
    m.reg[pinCfg(kPanelVsnGpio)] = 1u << 2;   // a function other than GPIO
    CHECK(!capture(m, kPanel, s, &why) && !s.valid);
  }
  {
    Model m;
    boot(m);
    m.reg[kDsiPll[0] + kPllStatusOne] = 0x50;
    CHECK(!capture(m, kLink, s, &why) && std::string(why) == "the DSI PLL is not locked");
    CHECK(capture(m, kPanel, s, &why));   // the panel alone does not need it
  }
  {
    Model m;
    boot(m);
    m.reg[kDispCc + kCcByte[1]] = kCbcrOff;
    CHECK(!capture(m, kPanel, s, &why) && std::string(why) == "a DSI link clock is off");
    noViolations(m);
  }
  // The DISPCC PLL gate: only the PLLs the MDP and AHB sources select, and their words kept for the log.
  {
    Model m;   // the tablet's sleep entries: PLL1 off, the AHB source on XO
    boot(m);
    CHECK(capture(m, kMdssDepth, s, &why) && s.ccUse == 1u && !m.pllRuns(1) && s.ccMode[1] == kPllPcalNotDone);
  }
  {
    Model m;
    boot(m);
    m.reg[kDispCc + kCcPll[0] + kPllOpmode] = 0;
    CHECK(!capture(m, kMdssDepth, s, &why) && std::string(why) == "a DISPCC PLL in use is not running and locked");
    CHECK(s.ccRefused == 0 && s.ccRead && s.ccOpmode[0] == 0 && s.ccMode[0] == (kPllLockDet | kPllResetN | 2u | kPllOutctrl));
    CHECK(capture(m, kLink, s, &why));   // the link alone does not need it
  }
  {
    Model m;
    boot(m, kAhbOnPll1);
    m.reg[kDispCc + kCcPll[1] + kPllUserCtl] |= kPllVote;
    CHECK(!capture(m, kMdssDepth, s, &why) && std::string(why) == "a DISPCC PLL in use is in FSM voting mode" && s.ccRefused == 1);
  }
  {
    Model m;
    boot(m);
    m.reg[kDispCc + kRcgCmd[kRcgMdp] + 4] = 0x00100205;   // source 2: not a parent of the MDP source
    CHECK(!capture(m, kMdssDepth, s, &why) && std::string(why) == "the MDP or AHB source selects no parent dispcc-sm8750 gives it");
    noViolations(m);
  }
  {
    Model m;
    boot(m);
    Snapshot none;
    CHECK(!powerOff(m, none).ok && !powerOn(m, none, kPanel).ok && m.events.empty());
  }
}

// Compare both links to a BOE golden sequence with the independently
// specified CSOT differences applied. The missing ID path must never cut power.
static void variantCycles()
{
  {
    Model m;
    boot(m);
    m.reg[pinIo(kPanelIdGpio)] = UINT32_MAX;
    Snapshot s;
    const char *why = "";
    CHECK(!capture(m, kMdssDepth, s, &why) && !s.valid && why);
    CHECK(m.stored.empty() && m.vddioOn);
    CHECK(!panel::sendOnCommand(m, panel::Options()).ok());
    CHECK(m.dcs[0].empty() && m.dcs[1].empty() && m.stored.empty());
    noViolations(m);
  }
  for (bool csot : {false, true}) {
    for (unsigned hz : {60u, 90u, 120u, 144u}) {
      Model m;
      boot(m);
      m.reg[pinIo(kPanelIdGpio)] = csot ? 0 : 1;
      Snapshot s;
      const char *why = "";
      CHECK(capture(m, kMdssDepth, s, &why));
      CHECK(s.kind == (csot ? panel::PanelKind::Csot : panel::PanelKind::Boe));
      s.rateHz = hz;
      CHECK(powerOff(m, s).ok);
      m.collapseMmcx();
      m.reg[pinIo(kPanelIdGpio)] = UINT32_MAX; // use the saved ID during wake
      for (auto &commands : m.dcs) commands.clear();
      const auto restored = powerOn(m, s, kMdssDepth);
      CHECK(restored.ok && !restored.refused && !restored.dcsFailed);
      auto want = expectedOn();
      if (csot) {
        CHECK(want.at(3) == Bytes({0xd1, 0x00}) && want.at(81) == Bytes({0xbc, 0x77, 0x07}));
        want[3] = {0xd1, 0x20};
        want.erase(want.begin() + 81);
        want.insert(want.begin() + 81, {{0xc4, 0x82}, {0xff, 0x26}, {0xfb, 0x01}, {0x3b, 0x06},
                                      {0x4b, 0x06}, {0xff, 0x22}, {0xfb, 0x01}, {0xc4, 0x06}});
      }
      const Bytes b2{0xb2, uint8_t(hz == 60 || hz == 120 ? 0x91 : 0)};
      const Bytes b3{0xb3, uint8_t(hz == 90 ? 0x80 : hz == 144 ? 0 : 0x40)};
      want[want.size() - 5] = csot ? b3 : b2;
      want[want.size() - 4] = csot ? b2 : b3;
      CHECK(want.size() == (csot ? 105 : 98));
      for (unsigned link : {0u, 1u}) CHECK(m.dcs[link] == want);
      noViolations(m);
    }
  }
}

int main()
{
  packets();
  guard();
  variantCycles();
  for (unsigned depth : {kPanel, kLink, kMdssDepth}) cycle(depth);
  cycle(kMdssDepth, kAhbOnPll1);
  slavePll();
  scalerFilter();
  ucscKept();
  pllFails();
  offFailsUndo();
  dcsFailsUndo();
  refusals();
  std::printf("cold-path: %u checks, %u failures\n", gChecks, gFailures);
  return gFailures ? 1 : 0;
}
