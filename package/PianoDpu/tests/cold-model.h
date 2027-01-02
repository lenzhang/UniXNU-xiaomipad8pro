// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for DpuCold.h against a register model of the display's power: DISPCC and the display blocks answer only while MMCX
// is up, MDSS / DPU / VBIF / DSI / PHY only with the MDSS GDSC and AHB clock on, a DSI host only with its link clocks on, a DSI PLL
// only with its PHY's bias on (every other access is a violation, the hardware's bus hang). The model's PLLs lock, GDSC, RCGs and
// branches switch, VBIF acknowledges its halt, the command FIFO decodes each DCS packet; an MMCX collapse resets every word. The
// MDP and AHB sources switch, and their branches run, only with the DISPCC PLL they select running; stopping a PLL a source still
// selects is a violation.
// Synthetic register contents, P81 geometry and command data. Exercise both possible AHB parents.
#include "DpuCold.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace pianodpu;
using namespace pianodpu::cold;

static unsigned gChecks, gFailures;
#define CHECK(cond)                                                                                              \
  do {                                                                                                           \
    ++gChecks;                                                                                                   \
    if (!(cond)) {                                                                                               \
      ++gFailures;                                                                                               \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                       \
    }                                                                                                            \
  } while (0)

using Bytes = std::vector<uint8_t>;
constexpr uint32_t kTpgPowerOn = 0x00000004;   // a host's TEST_PATTERN_GEN_CTRL after a power-on (the tablet's: TPG_DMA_FIFO_MODE)
// The command engine words the tablet's boot chain sets (CMD_CFG0, CMD_CFG1, CMD_MODE_MDP_CTRL2) and the values a power-on leaves
// in them, as the tablet read them; DMA_CMD_OFFSET, the boot chain's last command buffer (not rebuilt, not compared).
struct BootWord {
  uint32_t off, boot, powerOn;
};
constexpr BootWord kBootWords[] = {{0x040, 0x06100008, 0x06100006}, {0x044, 0x00013c2c, 0x00003c2c}, {0x1b8, 0x00110006, 0x00000006}};
constexpr uint32_t kDmaCmdOffset = 0x048, kDmaCmdOffsetBoot = 0xd3611000;

struct Model {
  std::map<uint64_t, uint32_t> reg;
  uint64_t now = 0;
  bool mmcx = true, vddioOn = true;
  bool ucscWriteOnly = false;   // the UCSC's coefficients read as 0: nothing says that they read back
  bool failDsiPll = false, failVbif = false, failDcs = false;
  uint32_t slaveAtStart[4] = {};   // the slave's OUTDIV_RATE, CLK_CFG0, CLK_CFG1 DSICLK_SEL, PERF_OPTIMIZE as the master PLL starts
  std::vector<std::string> violations;
  std::vector<Bytes> dcs[2];
  std::vector<uint32_t> fifo[2];
  struct Event {
    uint64_t us;
    int what;   // a gpio, or -1 vddio
    bool on;
  };
  std::vector<Event> events;
  std::vector<uint64_t> stored;
  unsigned storesIn(uint64_t lo, uint64_t hi) const
  {
    unsigned n = 0;
    for (uint64_t pa : stored) n += pa >= lo && pa < hi;
    return n;
  }

  uint32_t get(uint64_t pa) const
  {
    const auto it = reg.find(pa);
    return it == reg.end() ? 0 : it->second;
  }
  static bool dispcc(uint64_t pa) { return pa >= kDispCc && pa < kDispCc + 0x20000; }
  static int dsiHost(uint64_t pa)
  {
    for (unsigned l = 0; l < 2; ++l)
      if (pa >= kDsi[l] && pa < kDsi[l] + kDsiBytes) return int(l);
    return -1;
  }
  static int pll(uint64_t pa)
  {
    for (unsigned l = 0; l < 2; ++l)
      if (pa >= kDsiPll[l] && pa < kDsiPll[l] + kDsiPllBytes) return int(l);
    return -1;
  }
  static bool mdss(uint64_t pa)
  {
    return (pa >= kMdss && pa < kMdp + kMdpBytes) || (pa >= kVbif && pa < kVbif + 0x1000) || (pa >= kDsi[0] && pa < kDsi[1] + 0x2000);
  }
  bool branchOn(uint32_t cbcr) const { return !(get(kDispCc + cbcr) & kCbcrOff); }
  bool gdscOn() const { return get(kDispCc + kCcMdssGdsc) >> 31; }
  void check(uint64_t pa, const char *op)
  {
    char what[160] = "";
    if ((dispcc(pa) || mdss(pa)) && !mmcx) std::snprintf(what, sizeof what, "%s %#llx with MMCX down", op, (unsigned long long)pa);
    else if (mdss(pa) && (!gdscOn() || !branchOn(kCcAhb)))
      std::snprintf(what, sizeof what, "%s %#llx with the GDSC or MDSS AHB off", op, (unsigned long long)pa);
    else if (const int l = dsiHost(pa); l >= 0 && (!branchOn(kCcEsc[l]) || !branchOn(kCcByte[l]) || !branchOn(kCcPclk[l])))
      std::snprintf(what, sizeof what, "%s %#llx with DSI%d's link clocks off", op, (unsigned long long)pa, l);
    else if (const int p = pll(pa); p >= 0 && (get(kDsiPhy[p] + kPhyCtrl0) & 0x60u) != 0x60u)
      std::snprintf(what, sizeof what, "%s %#llx with PLL%d's bias off", op, (unsigned long long)pa, p);
    if (*what) violations.push_back(what);
  }

  // ------------------------------------------------------------------------------------------------- the Io
  uint32_t rd(uint64_t pa)
  {
    check(pa, "load");
    if (ucscWriteOnly)
      for (unsigned p : slices::kUcscPipes)
        if (pa > slices::ucscReg(p, 0) && pa < slices::ucscReg(p, kUcscWords)) return 0;
    return get(pa);
  }
  bool wr(uint64_t pa, uint32_t v, int = -1)
  {
    if (!storeAllowed(pa)) {
      char what[96];
      std::snprintf(what, sizeof what, "store %#llx outside the cold path's list", (unsigned long long)pa);
      violations.push_back(what);
      return false;
    }
    check(pa, "store");
    stored.push_back(pa);
    store(pa, v);
    return true;
  }
  void delayUs(uint32_t us)
  {
    now += us;
    const auto flush = slices::ctlReg(0, kCtlFlush);
    // A colour's flush: the DSPPs, and the pipes with them (VIG0, VIG1).
    if ((get(flush) & ~0x3u) == slices::kFlushDspp) reg[flush] = 0;
  }
  uint64_t pollDeadline(uint32_t us) const { return now + us; }
  void pollWait(uint64_t end, bool) { if (now < end) delayUs(uint32_t(end - now)); }
  bool waitEdge(unsigned) { return false; }
  void sleepMs(uint32_t ms) { delayUs(ms * 1000); }
  unsigned modeUnderruns() { return 0; }
  uint64_t nowUs() { return now; }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
  bool vddio(bool on)
  {
    events.push_back({now, -1, on});
    vddioOn = on;
    return true;
  }

  // ------------------------------------------------------------------------------------------------- the hardware
  void store(uint64_t pa, uint32_t v)
  {
    if (dispcc(pa)) return storeCc(uint32_t(pa - kDispCc), v);
    for (unsigned g : kPins)
      if (pa == pinIo(g)) events.push_back({now, int(g), (v & kPinOut) != 0});
    if (pa == kVbif + kVbifAxiHalt0) reg[kVbif + kVbifAxiHalt1] = failVbif ? 0 : v & 1u;
    for (unsigned l = 0; l < 2; ++l) {
      const uint64_t p = kDsiPhy[l];
      if (pa == p + kPhyRefgen) reg[p + kPhyStatus] = v & 1u;
      if (pa == p + kPhyPllCntrl && !l) {
        if (v & 1u) {
          const uint32_t at[4] = {get(kDsiPll[1] + 0x154), get(kDsiPhy[1] + kPhyClkCfg0), get(kDsiPhy[1] + kPhyClkCfg1) & 3u,
                                  get(kDsiPll[1] + 0x260)};
          std::copy(at, at + 4, slaveAtStart);
        }
        const bool lock = (v & 1u) && !failDsiPll && get(kDsiPll[0] + kPllSystemMuxes) == kPllBiasOn && (get(p + kPhyCtrl0) & 0x20u);
        reg[kDsiPll[0] + kPllStatusOne] = (get(kDsiPll[0] + kPllStatusOne) & ~1u) | (lock ? 1u : 0u);
      }
      const uint64_t d = kDsi[l];
      if (pa == d + kDsiIntrCtrl) {   // the even bits are write-one-to-clear status, the odd ones the masks
        reg[pa] = (get(pa) & 0x55555555u & ~v) | (v & 0xaaaaaaaau);
        return;
      }
      if (pa == d + slices::kDsiTpgFifo) {
        fifo[l].push_back(v);
        return;
      }
      if (pa == d + slices::kDsiTrigDma && (v & 1u)) return trigger(l);
    }
    reg[pa] = v;
  }
  void trigger(unsigned l)
  {
    const uint64_t d = kDsi[l];
    const uint32_t ctrl = get(d + kDsiCtrl);
    std::vector<uint32_t> words;
    words.swap(fifo[l]);
    if (failDcs || (ctrl & 5u) != 5u || get(d + slices::kDsiTpgCtrl) != panel::kTpgFifo || words.empty()) return;
    const uint32_t w0 = words[0], type = (w0 >> 16) & 0x3f;
    Bytes b;
    if (type == 0x05 || type == 0x15) {
      b.push_back(uint8_t(w0));
      if (type == 0x15) b.push_back(uint8_t(w0 >> 8));
      if (w0 & 0x40000000u) violations.push_back("a short write marked long");
    } else if ((type == 0x39 || type == 0x0a) && (w0 & 0x40000000u)) {
      const unsigned wc = w0 & 0xffffu;
      if ((type == 0x0a) != (wc == 128)) violations.push_back("PPS data type");
      for (unsigned i = 0; i < wc; ++i) b.push_back(1 + i / 4 < words.size() ? uint8_t(words[1 + i / 4] >> (8 * (i % 4))) : 0);
      if (get(d + slices::kDsiDmaLength) != 4 + 4 * ((wc + 3) / 4)) violations.push_back("a long write's DMA length");
    } else {
      char what[64];
      std::snprintf(what, sizeof what, "a packet of data type %#x", type);
      violations.push_back(what);
      return;
    }
    dcs[l].push_back(b);
    reg[d + kDsiIntrCtrl] |= 1u;   // CMD_DMA_DONE
  }
  bool pllRuns(unsigned p) const { return pllRunning(get(kDispCc + kCcPll[p] + kPllMode), get(kDispCc + kCcPll[p] + kPllOpmode)); }
  // The MDP and AHB sources' DISPCC PLL, when they select one (any other source's parent is not modelled: it runs).
  bool sourceRuns(unsigned r) const
  {
    if (r != kRcgMdp && r != kRcgAhb) return true;
    const unsigned p = ccPllOf(r == kRcgMdp, get(kDispCc + kRcgCmd[r] + 4));
    return p == kCcXo || (p < 2 && pllRuns(p));
  }
  void storeCc(uint32_t o, uint32_t v)
  {
    const uint64_t pa = kDispCc + o;
    for (unsigned r = 0; r < kRcgCount; ++r)
      if (o == kRcgCmd[r]) {
        reg[pa] = (v & ~kRcgUpdate & ~kRcgRootOff) | ((v & kRcgRootEn) ? 0 : (get(pa) & kRcgRootOff));
        if ((v & kRcgUpdate) && !sourceRuns(r)) reg[pa] |= kRcgUpdate;   // the switch waits for its new source
        return;
      }
    if (o == kCcMdssGdsc) {
      const bool on = !(v & kGdscCollapse);
      reg[pa] = (v & 0x7fffffffu) | (on ? 1u << 31 : 0);
      reg[kDispCc + kCcGdscCfg] = on ? kGdscCfgUp : kGdscCfgDown;
      if (!on) collapseGdsc();
      return;
    }
    for (uint32_t p : kCcPll)
      if (o == p + kPllMode || o == p + kPllOpmode) {
        reg[pa] = v;
        const uint32_t mode = get(kDispCc + p + kPllMode);
        const bool lock = get(kDispCc + p + kPllOpmode) == kPllRun && (mode & kPllResetN) && (get(kDispCc + p + 0x10) & 0xffffu);
        reg[kDispCc + p + kPllMode] = (mode & ~kPllLockDet & ~(lock ? kPllPcalNotDone : 0u)) | (lock ? kPllLockDet : 0u);
        const unsigned n = p ? 1 : 0;
        if (!pllRuns(n) && (ccPllOf(true, get(kDispCc + kRcgCmd[kRcgMdp] + 4)) == n ||
                            ccPllOf(false, get(kDispCc + kRcgCmd[kRcgAhb] + 4)) == n)) {
          char what[80];
          std::snprintf(what, sizeof what, "DISPCC PLL%u stopped under the MDP or AHB source", n);
          violations.push_back(what);
        }
        return;
      }
    // A branch: CLK_OFF follows its enable.
    const uint32_t branches[] = {kCcAhb, kCcMdp, kCcMdpLut, kCcVsync, kCcEsc[0], kCcEsc[1], kCcByte[0], kCcByte[1],
                                 kCcByteIntf[0], kCcByteIntf[1], kCcPclk[0], kCcPclk[1]};
    for (uint32_t b : branches)
      if (o == b) {
        const bool runs = (v & kCbcrEnable) && (b == kCcMdp ? sourceRuns(kRcgMdp) : b == kCcAhb ? sourceRuns(kRcgAhb) : true);
        reg[pa] = (v & ~kCbcrOff) | (runs ? 0 : kCbcrOff);
        return;
      }
    reg[pa] = v;
  }
  // The GDSC's domain loses its words (the retention flops kept nothing the cold path relies on); the hosts' TEST_PATTERN_GEN_CTRL
  // comes back non-zero, as on the tablet.
  void collapseGdsc()
  {
    for (auto it = reg.begin(); it != reg.end();)
      it = mdss(it->first) ? reg.erase(it) : std::next(it);
    powerOnHosts();
  }
  void powerOnHosts()
  {
    for (uint64_t pll : kDsiPll) reg[pll + 0x260] = 0x23;   // PERF_OPTIMIZE as the tablet reads it back
    for (unsigned l = 0; l < 2; ++l) {
      reg[kDsi[l] + slices::kDsiTpgCtrl] = kTpgPowerOn;
      for (const BootWord &w : kBootWords)
        reg[kDsi[l] + w.off] = w.powerOn;
    }
  }
  // MMCX collapsed and came back: DISPCC at its reset values, the display blocks with it.
  void collapseMmcx()
  {
    for (auto it = reg.begin(); it != reg.end();)
      it = dispcc(it->first) || mdss(it->first) ? reg.erase(it) : std::next(it);
    powerOnHosts();
    for (uint32_t c : kRcgCmd) reg[kDispCc + c] = kRcgRootOff;
    const uint32_t branches[] = {kCcAhb, kCcMdp, kCcMdpLut, kCcVsync, kCcEsc[0], kCcEsc[1], kCcByte[0], kCcByte[1],
                                 kCcByteIntf[0], kCcByteIntf[1], kCcPclk[0], kCcPclk[1]};
    for (uint32_t b : branches) reg[kDispCc + b] = kCbcrOff;
    for (uint32_t p : kCcPll) reg[kDispCc + p + kPllMode] = kPllPcalNotDone;
    reg[kDispCc + kCcMdssGdsc] = kGdscCollapse;
    reg[kDispCc + kCcGdscCfg] = kGdscCfgDown;
  }
};

// ------------------------------------------------------------------------------------------------------- the boot
static uint32_t pattern(uint64_t pa) { return uint32_t(pa * 2654435761u) | 1u; }

struct Boot {
  std::map<uint64_t, uint32_t> words;   // what a rebuild must give back
  void set(Model &m, uint64_t pa, uint32_t v)
  {
    m.reg[pa] = v;
    words[pa] = v;
  }
};

// Synthetic, deliberately different slave and master, no panel calibration data.
static uint32_t phyValue(uint32_t o)
{
  if (o == kPhyClkCfg0) return 0x41;
  if (o == kPhyClkCfg1) return 0x31;
  if (o == kPhyCtrl0) return 0x7f;
  if (o == kPhyPllCntrl || o == kPhyRbuf || o == kPhyRefgen || o == kPhyStatus) return 1;
  if (o == kPhyDigReset) return 0;
  return pattern(o) & 0xff;
}
static uint32_t pllValue(uint32_t o)
{
  return o == kPllSystemMuxes ? kPllBiasOn : pattern(o) & 0xff;
}
constexpr uint32_t kCtrlVideo = 0x1f7;

constexpr uint32_t kMdpCfg = 0x00100105;                    // the boot readout's: PLL0, divider 3
constexpr uint32_t kAhbOnXo = 0x00000000, kAhbOnPll1 = 0x41f;   // XO; PLL1 main / 16 (dispcc-sm8750's 37.5 MHz)

static Boot boot(Model &m, uint32_t ahbCfg = kAhbOnXo)
{
  Boot b;
  m.reg[pinIo(kPanelIdGpio)] = 1;  // BOE reference fixture
  const bool pll1 = ccPllOf(false, ahbCfg) == 1;
  for (unsigned g : kPins) {
    m.reg[pinCfg(g)] = kPinOe | 0x1c0u;   // GPIO, output, 16 mA
    b.set(m, pinIo(g), kPinOut);
  }
  // DISPCC: the PLLs the sources select locked and on (an unused PLL1 off, its words not the rebuild's), the sources configured,
  // every branch running, the GDSC on, the always-on words.
  for (unsigned p = 0; p < 2; ++p) {
    const bool used = !p || pll1;
    for (unsigned k = 0; k < kPllWordCount; ++k) {
      const uint64_t pa = kDispCc + kCcPll[p] + kPllWords[k];
      m.reg[pa] = k == kPllUserCtlWord ? (used ? kPllOutputs : 0u) : k == 0 ? 0x00440059u + p : pattern(pa);   // L with CAL_L
      if (used) b.words[pa] = m.reg[pa];
    }
    m.reg[kDispCc + kCcPll[p] + kPllOpmode] = used ? kPllRun : 0;
    m.reg[kDispCc + kCcPll[p] + kPllMode] = used ? kPllLockDet | kPllResetN | 2u | kPllOutctrl : kPllPcalNotDone;
  }
  for (unsigned r = 0; r < kRcgCount; ++r) {   // the parked (shared) sources have no M/N/D the rebuild writes
    m.reg[kDispCc + kRcgCmd[r]] = 0;
    for (unsigned k = 1; k <= (r < kRcgVsync ? 1u : 4u); ++k)
      b.set(m, kDispCc + kRcgCmd[r] + 4 * k, pattern(kDispCc + kRcgCmd[r] + 4 * k) & 0xffffu);
  }
  b.set(m, kDispCc + kRcgCmd[kRcgMdp] + 4, kMdpCfg);
  b.set(m, kDispCc + kRcgCmd[kRcgAhb] + 4, ahbCfg);
  for (uint32_t d : kCcByteDiv) b.set(m, kDispCc + d, 1);
  for (uint32_t br : {kCcAhb, kCcMdp, kCcMdpLut, kCcVsync, kCcEsc[0], kCcEsc[1], kCcByte[0], kCcByte[1], kCcByteIntf[0],
                      kCcByteIntf[1], kCcPclk[0], kCcPclk[1]})
    b.set(m, kDispCc + br, kCbcrEnable);
  b.set(m, kDispCc + kCcMdssGdsc, 0x80000000u | 0x00222800u);
  m.reg[kDispCc + kCcGdscCfg] = kGdscCfgUp;
  for (uint32_t a : kCcAon) b.set(m, kDispCc + a, a == 0xf000 ? 0x10 : 1);
  b.set(m, kGcc + kGccDispHfAxi, 1);
  // VBIF, MDSS UBWC, the DPU: a pattern; CTL0 drives the bonded pair from four pipes, four mixers, two DSC cores.
  m.reg[kVbif + kVbifClkOn] = 0;
  b.words[kVbif + kVbifClkOn] = 0;
  for (unsigned k = 0; k < kVbifWords; ++k) b.set(m, kVbif + vbifWord(k), pattern(kVbif + vbifWord(k)));
  for (unsigned k = 0; k < kDpu.n; ++k) b.set(m, kMdss + kDpu.off[k], pattern(kMdss + kDpu.off[k]));
  const uint64_t ctl0 = kMdp + kCtlBase;
  for (unsigned c = 0; c < kCtlCount; ++c) b.set(m, kMdp + kCtlBase + kCtlStride * c + kCtlIntfActive, 0);
  b.set(m, ctl0 + kCtlIntfActive, slices::kIntfFlushDsi);
  b.set(m, ctl0 + kCtlIntfMaster, slices::kDsiIntfMaster);
  b.set(m, ctl0 + kCtlPipeActive, 0xf0000);
  b.set(m, ctl0 + kCtlFetchActive, 0xf0000);
  b.set(m, ctl0 + kCtlLayerActive, 0xf);
  b.set(m, ctl0 + kCtlDscActive, 0x3);
  b.set(m, ctl0 + kCtlMerge3dActive, 0);
  b.set(m, kMdp + kTopIntrEn, 0);
  b.set(m, kMdp + kTopIntr2En, 0);
  // The DSI hosts (the boot readout's words where it has them) and PHYs.
  for (unsigned l = 0; l < 2; ++l) {
    for (unsigned k = 0; k < kDsiWordCount; ++k) b.set(m, kDsi[l] + kDsiWords[k], pattern(kDsi[l] + kDsiWords[k]) & 0xffffu);
    b.set(m, kDsi[l] + kDsiCtrl, kCtrlVideo);
    b.set(m, kDsi[l] + kDsiVidCfg0, 0x22009130);
    b.set(m, kDsi[l] + kDsiActiveH, 0x01cb0020);
    b.set(m, kDsi[l] + kDsiTotal, 0x0905023f);
    b.set(m, kDsi[l] + kDsiClkCtrl, 0x23f);
    b.words.erase(kDsi[l] + kDsiIntrCtrl);   // its masks are checked apart: the even bits are status
    b.set(m, kDsi[l] + kDsiVidCompress, 0x06400b11);
    b.set(m, kDsi[l] + slices::kDsiTrigCtrl, 0x4);
    for (const BootWord &w : kBootWords) b.set(m, kDsi[l] + w.off, w.boot);
    m.reg[kDsi[l] + kDmaCmdOffset] = kDmaCmdOffsetBoot;
    m.reg[kDsi[l] + kDsiIntrCtrl] = 0x00010000;   // VIDEO_DONE latched: status, not configuration
    for (uint32_t o : kPhyCmnWords) {
      uint32_t w = phyValue(o);
      if (l && o == 0x014) w = 0x34;
      if (l && o == 0x03c) w = 0;
      if (l && o == 0x140) w = 0x19;
      m.reg[kDsiPhy[l] + o] = w;
      if (o != kPhyStatus && o != 0x148 && o != 0x14c && o != kPhyRefgen && o != kPhyPllCntrl && o != kPhyDigReset) b.words[kDsiPhy[l] + o] = w;
    }
    for (unsigned n = 0; n < 5; ++n)
      for (unsigned k = 0; k < 7; ++k) b.set(m, kDsiPhy[l] + kDsiPhyLanes + kDsiPhyLaneStride * n + 4 * k, pattern(7*n + k) & 0xff);
    for (uint32_t o : kPhyPllWords)
      m.reg[kDsiPll[l] + o] = !l || o == kPllSystemMuxes ? pllValue(o) : pllValue(o) ^ 5;
  }
  for (uint32_t o : kPllOrder) b.words[kDsiPll[0] + o] = pllValue(o);
  b.words[kDsiPll[0] + kPllSystemMuxes] = kPllBiasOn;
  b.words[kDsiPll[1] + kPllSystemMuxes] = kPllBiasOn;
  b.words[kDsiPhy[0] + kPhyPllCntrl] = 1;
  return b;
}

// What a link rebuild gives the slave instead of the boot chain's words: dsi_pll_v7_2_program_slave's, from the master's.
static void slaveAsLinux(Boot &b)
{
  b.words[kDsiPll[1] + 0x154] = pllValue(0x154);
  b.words[kDsiPll[1] + 0x260] = pllValue(0x260);
  b.words[kDsiPhy[1] + kPhyClkCfg0] = (phyValue(kPhyClkCfg0) & 0xf0u) | 1u;
  b.words[kDsiPhy[1] + kPhyClkCfg1] = (b.words[kDsiPhy[1] + kPhyClkCfg1] & ~3u) | (phyValue(kPhyClkCfg1) & 3u);
}

static unsigned differences(const Model &m, const Boot &b, bool print)
{
  unsigned n = 0;
  for (const auto &[pa, v] : b.words)
    if (m.get(pa) != v && !(pa == kDispCc + kCcMdssGdsc && (m.get(pa) & 0x7fffffffu) == (v & 0x7fffffffu) && m.gdscOn())) {
      if (print && n < 8) std::fprintf(stderr, "  %#llx: %#x, the boot's %#x\n", (unsigned long long)pa, m.get(pa), v);
      ++n;
    }
  return n;
}

static std::vector<Bytes> expectedOn()
{
  std::vector<Bytes> v;
  for (unsigned at = 0; at < paneltables::kOnCommandReplayBytes;) {
    const unsigned len = paneltables::kOnCommand[at++];
    const auto *b = paneltables::kOnCommand + at;
    if (len) v.emplace_back(b, b + len);
    at += len ? len : 2;
  }
  v.push_back({panel::kDcsSleepOut});
  v.push_back({panel::kDcsDisplayOn});
  v.emplace_back(paneltables::kPps, paneltables::kPps + 128);
  return v;
}

static void noViolations(const Model &m)
{
  CHECK(m.violations.empty());
  for (size_t i = 0; i < m.violations.size() && i < 6; ++i) std::fprintf(stderr, "  %s\n", m.violations[i].c_str());
}
