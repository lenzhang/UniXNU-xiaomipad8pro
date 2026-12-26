// SPDX-License-Identifier: GPL-2.0-or-later
// How long the amplifiers' bus holds the audio owner: the real bit-banged master (BitI2c.h) on two modelled open-drain wires, four
// modelled amplifiers that decode the bits, and the real driver (Fs19xx.c, AudioAmps.c) on top. The other suites charge a time per
// transfer; this one derives it. The model is first held against piano's own numbers of 2026-12-23 (the old master, still
// PianoKeyboard's, at a 5 us half bit without the strong pull: 5.1-5.2 ms for seven transfers, 2.99 ms for four, 47 ms a start).
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include "../AudioAmps.h"
#include "../AudioPins.h"
#include "../BitI2c.h"
#include "../../PianoKeyboard/BitI2c.h"
#include "synthetic_fsm.h"

namespace {
unsigned checks;
#define CHECK(x) do {if (!(x)) {std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1);} ++checks;} while (0)

// Nanoseconds. A pad read crosses to the TLMM and back, a write is posted, each counter wait ends a little late.
constexpr uint64_t kRead = 1000, kWrite = 200, kLate = 100;
constexpr uint64_t kWeakRise = 3000, kStrongRise = 200;   // release to a high input: the ordinary pull, the 2.2 kOhm one

struct Wire {
  bool master = true, device = true;   // released
  uint64_t since = 0;
};
struct Times {uint64_t low = ~0ull, high = ~0ull, setup = ~0ull, start = ~0ull, idle = ~0ull, hold = ~0ull;};
struct Amp {uint8_t address; uint16_t reg[256];};
struct Model {
  uint64_t now, rise;
  uint64_t fall;                       // a device still takes the clock for high this long after the master pulled it low
  Wire sda, scl;
  bool sclUp;                          // the devices' view of the clock
  uint64_t sclUpAt, sclDownAt, sdaAt, startAt, stopAt;
  Times min;
  Amp amp[4];
  int slot, bits, bytes;               // the transaction: the addressed amplifier, -1 none
  bool active, addressed, reading, acking;
  uint8_t shift, reg;
  uint16_t value;
  unsigned transfers, starts, stops, bad, falseEdges;
  unsigned releaseAfter, clocks, nackByte;
  uint64_t transferNs, longest;
} m;

bool level(const Wire &w) { return w.master && w.device && m.now >= w.since + m.rise; }
void keep(uint64_t &min, uint64_t v) { if (v < min) min = v; }
void drive(Wire &w, bool &side, bool release)
{
  const bool was = w.master && w.device;
  side = release;
  if (!was && w.master && w.device) w.since = m.now;
}

void clockUp()
{
  m.sclUp = true;
  m.sclUpAt = m.now;
  if (m.active) {
    keep(m.min.low, m.now - m.sclDownAt);
    keep(m.min.setup, m.now - m.sdaAt);
  }
  if (!m.active && m.releaseAfter && ++m.clocks == m.releaseAfter) m.releaseAfter = 0;
  if (!m.active) return;
  if (m.bits < 8) m.shift = uint8_t(m.shift << 1 | (level(m.sda) ? 1 : 0));
  else if (m.reading && m.addressed && !m.acking && level(m.sda)) m.active = false;   // the master's last byte
  ++m.bits;
}

void clockDown()
{
  m.sclUp = false;
  m.sclDownAt = m.now;
  if (!m.active) return;
  keep(m.min.high, m.now - m.sclUpAt);
  const bool sending = m.addressed && m.reading;
  if (m.bits == 8 && !sending) {   // a byte of the master's: act on it and acknowledge
    if (!m.addressed) {
      m.slot = -1;
      for (int i = 0; i < 4; ++i) if (m.amp[i].address == m.shift >> 1) m.slot = i;
      if (m.slot < 0) {m.active = false; return;}
      m.reading = m.shift & 1;
      m.bytes = 0;
    } else {
      if (m.nackByte == unsigned(m.bytes + 1)) {m.active = false; return;}
      if (!m.bytes) m.reg = m.shift;
      else m.value = uint16_t(m.value << 8 | m.shift);
      if (++m.bytes == 3) m.amp[m.slot].reg[m.reg] = m.value;
      if (m.bytes > 3) ++m.bad;
    }
    m.acking = true;
    drive(m.sda, m.sda.device, false);
    return;
  }
  if (m.bits == 9) {
    m.bits = 0;
    m.acking = false;
    m.addressed = true;
    if (!m.reading) drive(m.sda, m.sda.device, true);
  }
  if (m.addressed && m.reading) {
    if (m.bits == 8) {drive(m.sda, m.sda.device, true); ++m.bytes; return;}   // the master's turn to acknowledge
    const uint16_t v = m.amp[m.slot].reg[m.reg];
    const uint8_t out = m.bytes ? uint8_t(v) : uint8_t(v >> 8);
    drive(m.sda, m.sda.device, out >> (7 - m.bits) & 1);
  }
}

void sda(void *, bool release)
{
  m.now += kWrite;
  if (m.sclUp && release != m.sda.master) {
    if (!release) {   // START
      if (!m.starts || m.stopAt > m.startAt) keep(m.min.idle, m.starts ? m.now - m.stopAt : ~0ull);
      ++m.starts;
      m.startAt = m.now;
      m.active = true;
      m.addressed = m.reading = m.acking = false;
      m.bits = 0;
    } else {
      ++m.stops;
      m.stopAt = m.now;
      m.active = false;
      drive(m.sda, m.sda.device, true);
    }
  }
  if (!m.sclUp && release != m.sda.master && m.active) {
    keep(m.min.hold, m.now - m.sclDownAt);
    if (m.now < m.sclDownAt + m.fall && level(m.sda) != release) {   // the clock's falling edge has not arrived: a START or a STOP
      ++m.falseEdges;
      m.active = !release;
      m.addressed = m.reading = m.acking = false;
      m.bits = 0;
      drive(m.sda, m.sda.device, true);
    }
  }
  drive(m.sda, m.sda.master, release);
  m.sdaAt = m.now;
}
void scl(void *, bool release)
{
  m.now += kWrite;
  if (!release && m.sclUp) {
    if (m.active && !m.bits && m.startAt > m.sclUpAt) keep(m.min.start, m.now - m.startAt);
    drive(m.scl, m.scl.master, release);
    clockDown();
    return;
  }
  drive(m.scl, m.scl.master, release);
}
bool readSda(void *) { m.now += kRead; return !m.releaseAfter && level(m.sda); }
bool readScl(void *)
{
  m.now += kRead;
  const bool up = level(m.scl);
  if (up && !m.sclUp) clockUp();
  return up;
}
void delayUs(void *, unsigned us) { m.now += us * 1000ull + kLate; }

pianokeyboard::BitI2c oldMaster;
pianoaudio::BitI2c newMaster;
bool useOld;

int transfer(void *, uint8_t address, const uint8_t *out, uint32_t outLen, uint8_t *in, uint32_t inLen)
{
  const uint64_t at = m.now;
  int r;
  if (useOld) r = (inLen ? oldMaster.writeRead(address, out, outLen, in, inLen) : oldMaster.write(address, out, outLen)) == pianokeyboard::I2c::ok;
  else r = (inLen ? newMaster.writeRead(address, out, outLen, in, inLen) : newMaster.write(address, out, outLen)) == pianoaudio::I2c::ok;
  ++m.transfers;
  m.transferNs += m.now - at;
  if (m.now - at > m.longest) m.longest = m.now - at;
  Amp &a = m.amp[m.slot < 0 ? 0 : m.slot];
  if (a.reg[FS19XX_REG_PWRCTRL] & FS19XX_PWRCTRL_I2CR) {   // the soft reset
    std::memset(a.reg, 0, sizeof a.reg);
    a.reg[FS19XX_REG_DEVID] = FS19XX_DEVID;
    a.reg[FS19XX_REG_CHIPINI] = 0x0300;
    a.reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN;
    a.reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE;
  }
  return r ? 0 : -1;
}
void sleepUs(void *, uint32_t us) { m.now += us * 1000ull; }
int resetLine(void *, unsigned, int) { return 0; }
uint64_t clockUs(void *) { return m.now / 1000; }
const Fs19xxBus bus = {nullptr, transfer, sleepUs, nullptr, nullptr};
uint8_t fsm[4096];
unsigned fsmBytes;

void setup(bool old, unsigned halfUs, uint64_t rise)
{
  m = {};
  m.rise = rise;
  m.now = 1000000;
  m.sclUp = true;
  m.slot = -1;
  m.min = {};
  const uint8_t addresses[4] = AUDIO_AMP_ADDRESSES;
  for (int i = 0; i < 4; ++i) {
    m.amp[i].address = addresses[i];
    m.amp[i].reg[FS19XX_REG_DEVID] = FS19XX_DEVID;
    m.amp[i].reg[FS19XX_REG_CHIPINI] = 0x0300;
    m.amp[i].reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN;
  }
  useOld = old;
  oldMaster.configure({nullptr, sda, scl, readSda, readScl, delayUs}, halfUs, 2000);
  newMaster.configure({nullptr, sda, scl, readSda, readScl, delayUs}, halfUs, 2000);
}

struct Run {double write, read, start, stop, step, blockStart, blockMute;};

// The live path's start, unmute, mute and stop, one step per pass; the longest pass is what the owner is held for.
Run live(const char *name, bool old, unsigned halfUs, uint64_t rise)
{
  setup(old, halfUs, rise);
  Run r = {};
  AudioAmps g;
  const AudioAmpsIo io = {nullptr, &bus, resetLine};
  audio_amps_init(&g, &io);
  CHECK(audio_amps_probe(&g) == 0xf && audio_amps_configure(&g, fsm, fsmBytes, 1) == AudioAmpsOk && audio_amps_read(&g) == 0);
  uint16_t v;
  uint64_t at = m.now;
  CHECK(fs19xx_write(&g.amp[0], FS19XX_REG_DACCTRL, FS19XX_DACCTRL_MUTE) == 0);
  r.write = double(m.now - at) / 1000;
  at = m.now;
  CHECK(fs19xx_read(&g.amp[0], FS19XX_REG_I2SCTRL, &v) == 0 && v == m.amp[0].reg[FS19XX_REG_I2SCTRL]);
  r.read = double(m.now - at) / 1000;
  r.blockStart = r.read + 6 * r.write;   // what the deleted fs19xx_start_prepare did in one call
  r.blockMute = 4 * r.write;             // and the deleted four-amplifier mute
  AudioAmpsTransition t;
  auto drive = [&]() {
    const uint64_t begin = m.now;
    while (t.phase) {
      if (m.now / 1000 < t.step_us) m.now = t.step_us * 1000;
      const uint64_t pass = m.now;
      const unsigned before = m.transfers;
      audio_amps_step(&g, &t, clockUs, nullptr);
      CHECK(m.transfers == before + 1);
      if (double(m.now - pass) / 1000 > r.step) r.step = double(m.now - pass) / 1000;
    }
    CHECK(!t.result);
    return double(m.now - begin) / 1000;
  };
  at = m.now;
  audio_amps_begin_start(&g, &t, 243, 243, m.now / 1000 + 1 + AUDIO_AMPS_BCLK_SETTLE_US);
  drive();
  r.start = double(m.now - at) / 1000;
  audio_amps_begin_unmute(&g, &t);
  drive();
  for (const Amp &a : m.amp)
    CHECK(a.reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_UNMUTE && a.reg[FS19XX_REG_VOLCTRL] == 0xf3c0 && !a.reg[FS19XX_REG_PWRCTRL] &&
          !a.reg[FS19XX_REG_OTPACC] && a.reg[FS19XX_REG_PLLCTRL2] == FS19XX_PLL2_6M144 && (a.reg[FS19XX_REG_TSCTRL] & FS19XX_TSCTRL_TSEN));
  audio_amps_begin_stop(&g, &t);
  r.stop = drive();
  for (const Amp &a : m.amp) CHECK(a.reg[FS19XX_REG_DACCTRL] == FS19XX_DACCTRL_MUTE && a.reg[FS19XX_REG_PWRCTRL] == FS19XX_PWRCTRL_PWDN);
  CHECK(!m.bad);
  // Fast mode's minima at the wires (I2C specification, table 10), in nanoseconds.
  CHECK(m.min.low >= 1300 && m.min.high >= 600 && m.min.setup >= 100 && m.min.start >= 600 && m.min.idle >= 1300);
  if (!old) CHECK(m.min.hold >= 900);   // SDA rests for half of the clock's low phase, as with i2c-algo-bit
  std::printf("%s: write %.0f us, read %.0f us, longest pass %.0f us, start %.1f ms, stop %.1f ms (seven in one step: %.1f ms)\n", name,
              r.write, r.read, r.step, r.start / 1000, r.stop / 1000, r.blockStart / 1000);
  return r;
}
// A device that sees the clock fall 300 ns late (Fast mode's longest fall time): 200 status reads of one amplifier. Returns the ones that
// were not acknowledged or brought another value.
unsigned lateClock(bool old, unsigned halfUs)
{
  setup(old, halfUs, kStrongRise);
  Fs19xx a;
  fs19xx_init_amp(&a, &bus, m.amp[1].address);
  m.amp[1].reg[FS19XX_REG_STATUS] = 0x0042;
  m.amp[1].reg[FS19XX_REG_DIGSTAT] = 0x0080;
  m.fall = 300;
  unsigned wrong = 0;
  for (unsigned i = 0; i < 200; ++i) {
    uint16_t v = 0;
    const uint8_t reg = i & 1 ? FS19XX_REG_PWRCTRL : FS19XX_REG_STATUS;
    wrong += fs19xx_read(&a, reg, &v) || v != m.amp[1].reg[reg];
    m.now += 100000;
  }
  return wrong;
}
void stuckAndNack()
{
  const uint8_t data[] = {FS19XX_REG_VOLCTRL, 0x80, 0xc0};
  for (unsigned byte = 1; byte <= 3; ++byte) {
    setup(false, pianoaudio::kI2cHalfUs, kStrongRise);
    m.nackByte = byte;
    CHECK(newMaster.write(m.amp[0].address, data, 3) == pianoaudio::I2c::nackData);
    CHECK(newMaster.failedByte == byte && !m.amp[0].reg[FS19XX_REG_VOLCTRL]);
  }
  setup(false, pianoaudio::kI2cHalfUs, kStrongRise);
  m.releaseAfter = 20;   // held beyond nine clocks and STOP
  CHECK(newMaster.write(m.amp[0].address, data, 3) == pianoaudio::I2c::busBusy);
  CHECK(m.clocks == 9);
  m.clocks = 0;
  m.releaseAfter = 7;
  CHECK(newMaster.write(m.amp[0].address, data, 3) == pianoaudio::I2c::ok);
  CHECK(m.clocks >= 7 && m.amp[0].reg[FS19XX_REG_VOLCTRL] == 0x80c0);
  m.scl.device = false;
  CHECK(newMaster.write(m.amp[0].address, data, 3) == pianoaudio::I2c::busBusy);
  m.scl.device = true;
  CHECK(newMaster.write(m.amp[0].address, data, 3) == pianoaudio::I2c::ok);
}

bool within(double v, double low, double high) { return v >= low && v <= high; }
}  // namespace

int main()
{
  stuckAndNack();
  fsmBytes = sfsm_build(fsm, sizeof fsm, 0);
  // Piano, 2026-12-23: 4976-5233 us for the read and six writes, 2985-3261 us for four writes, 47004-47275 us for a start.
  const Run was = live("as measured", true, 5, kWeakRise);
  CHECK(within(was.blockStart, 4976 * 0.95, 5233 * 1.05) && within(was.blockMute, 2985 * 0.95, 3261 * 1.05));
  // Old start before read-back: 4 x (one read and nine writes), then the last chip's settle and TS read/write.
  CHECK(within(5000 + 4 * (was.read + 9 * was.write) + 10001 + was.read + was.write, 47004 * 0.95, 47275 * 1.05));
  CHECK(was.blockStart > 2000 && was.blockMute > 2000 && was.start > 35000);   // the bars the old step missed
  // The bus as it is set up now, and the same should the strong pull not take effect.
  const Run now = live("strong pull", false, pianoaudio::kI2cHalfUs, kStrongRise);
  const Run weak = live("strong pull without effect", false, pianoaudio::kI2cHalfUs, kWeakRise);
  for (const Run &r : {now, weak}) {
    CHECK(r.step < 2000 && r.step < 1.1 * r.read && r.stop <= 50000);
    // Keep the former 35 ms budget for the original work. Seven read-backs per
    // chip precede the final dwell, and the last TSCTRL check follows it.
    CHECK(r.start - 29 * r.read <= 35000);
    CHECK(r.start <= 15002 + 37 * r.write + 34 * r.read);
  }
  CHECK(now.write < 0.6 * was.write);
  // SDA that moves with the clock's falling edge is a START or a STOP to such a device; SDA that waits is not. (The model says what can
  // happen, not how often it does on piano.)
  const unsigned oldWrong = lateClock(true, pianoaudio::kI2cHalfUs), oldEdges = m.falseEdges;
  const unsigned newWrong = lateClock(false, pianoaudio::kI2cHalfUs);
  std::printf("clock seen 300 ns late: SDA with the edge: %u of 200 reads wrong (%u false edges); SDA held: %u (%u)\n", oldWrong, oldEdges,
              newWrong, m.falseEdges);
  CHECK(oldWrong > 100 && !newWrong && !m.falseEdges);
  std::printf("PASS amp bus: %u checks\n", checks);
  return 0;
}
