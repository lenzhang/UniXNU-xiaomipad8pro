// SPDX-License-Identifier: GPL-2.0-or-later
// Hub SE0 model. Decode the actual command and FIFO words without using driver
// offsets or masks. One 400 kHz byte with ACK costs 9 clocks = 22.5 us.
#include "../AudioBoard.h"
#include "../GeniI2c.h"
#include "synthetic_fsm.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

namespace {
namespace hub = pianoaudio::hub;
unsigned checks;
#define CHECK(x) do {if (!(x)) {std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1);} ++checks;} while (0)

struct Amp {
  uint8_t address;
  uint16_t reg[256];
  void reset()
  {
    std::memset(reg, 0, sizeof reg);
    reg[FS19XX_REG_DEVID] = FS19XX_DEVID;
    reg[FS19XX_REG_CHIPINI] = 0x0300;
    reg[FS19XX_REG_PWRCTRL] = FS19XX_PWRCTRL_PWDN;
    reg[FS19XX_REG_DACCTRL] = FS19XX_DACCTRL_MUTE;
  }
};
struct Model {
  uint64_t now = 0;
  Amp amp[4]{};
  std::map<unsigned, uint32_t> clocks{{0x52008, 1u << 24}, {0x17004, 1u << 31}};
  std::map<unsigned, uint32_t> regs{{0x68, 0x301}, {0x908, 3}, {0x258, 1}};
  std::vector<uint32_t> commands, words;
  unsigned accesses = 0, transfers = 0, reg = 0, addr = 0, aborts = 0;
  unsigned failAt = 0, irq = 0, gp = 0;
  bool stall = false, shortRead = false, stuckClock = false, lock = true;
  Model()
  {
    const uint8_t addresses[] = AUDIO_AMP_ADDRESSES;
    for (unsigned i = 0; i < 4; ++i) {
      amp[i].address = addresses[i];
      amp[i].reset();
    }
  }
  uint32_t gcc(unsigned off) { return clocks[off]; }
  void setGcc(unsigned off, uint32_t v)
  {
    CHECK(off == 0x17008 || off == 0x1700c);
    clocks[off] = off == 0x17008 ? 0 : v;
  }
  bool vote(uint32_t bits)
  {
    if (!lock) return false;
    clocks[0x52008] |= bits;
    if (!stuckClock) clocks[0x17004] = 0;
    return true;
  }
  void delayUs(unsigned us) { now += us * 1000ull; }
  uint64_t nowUs() { return now / 1000; }
  uint32_t get(unsigned off)
  {
    ++accesses;
    if (stall) now += 1000000;
    if (off == 0x780) {
      CHECK((regs[0x804] & 0x1ffffff) == 1);
      regs[0x804] = 0;
    }
    return regs[off];
  }
  void put(unsigned off, uint32_t v)
  {
    ++accesses;
    regs[off] = v;
    if (off == 0x618) regs[0x610] &= ~v;
    if (off == 0x604) {
      CHECK(v == 2);
      ++aborts;
      regs[0x40] = 0;
      regs[0x610] = 0x20;
    }
    if (off == 0x600) {
      CHECK(!(regs[0x40] & 1) && !regs[0x610]);
      commands.push_back(v);
      if ((v >> 27) == 7) { regs[0x908] = 3; regs[0x610] = 1; return; }
      regs[0x40] = 1;
      if ((v >> 27) == 1) { regs[0x610] = 1u << 30; return; }
      CHECK((v >> 27) == 2 && !(v & 4) && regs[0x270] == 2 && regs[0x908] != 3);
      CHECK(addr == ((v >> 9) & 127));
    } else if (off == 0x700) {
      words.push_back(v);
      addr = (commands.back() >> 9) & 127;
    } else return;
    if (stall) {
      if (failAt == commands.size()) {
        regs[0x610] = irq;
        regs[0x910] = gp;
        regs[0x908] = 1;
      }
      return;
    }
    regs[0x40] = 0;
    regs[0x610] = 1;
    regs[0x908] = 3;
    if (commands.size() == failAt) {
      regs[0x610] |= irq;
      regs[0x910] = gp;
      if (off == 0x700 && (commands.back() & 4)) regs[0x908] = 1;
      if (off == 0x700 || !gp) return;
    }
    for (Amp &a : amp) if (a.address == addr) {
      if (off == 0x700) {
        reg = v & 255;
        const bool held = commands.back() & 4;
        CHECK(regs[0x26c] == (held ? 1 : 3));
        now += (1 + regs[0x26c]) * 22500;
        if (held) regs[0x908] = 1;
        else {
          a.reg[reg] = uint16_t(((v >> 8) & 255) << 8 | (v >> 16));
          if (reg == FS19XX_REG_PWRCTRL && (a.reg[reg] & FS19XX_PWRCTRL_I2CR)) {
            a.reset();
            regs[0x610] = 0x409;
            regs[0x910] = 3;
          }
        }
      } else {
        now += 3 * 22500;
        regs[0x804] = shortRead ? 0x90000001 : 0xa0000001;
        regs[0x780] = (a.reg[reg] >> 8) | ((a.reg[reg] & 255) << 8);
      }
      return;
    }
    CHECK(false);
  }
} m;

int transfer(void *, uint8_t address, const uint8_t *out, uint32_t outLen, uint8_t *in, uint32_t inLen)
{
  ++m.transfers;
  return hub::transfer(m, address, out, outLen, in, inLen).rc;
}
void sleepUs(void *, uint32_t us) { m.delayUs(us); }
int resetLine(void *, unsigned, int) { return 0; }
uint64_t clockUs(void *) { return m.nowUs(); }
const Fs19xxBus bus = {nullptr, transfer, sleepUs, nullptr, nullptr};
uint8_t fsm[4096];
unsigned fsmBytes;

void setup()
{
  m = Model{};
  CHECK(hub::setup(m) == nullptr);
}
void testSetup()
{
  CHECK(hub::bandwidth(0, 4, 1000, 1) == 0x60004001);
  CHECK(hub::bandwidth(0, 8, 500, 1000) == 0x60010004);
  CHECK(hub::bandwidth(0x60028007, 4, 1000, 1000) == 0x60028007);
  m.clocks[0x1700c] = 0x101;
  m.lock = false;
  CHECK(hub::setup(m) && !m.accesses);
  CHECK(m.clocks[0x1700c] == 1);
  m.lock = true;
  m.stuckClock = true;
  CHECK(hub::setup(m) && !m.accesses);
  m.stuckClock = false;
  m.regs[0x68] = 0x201;
  CHECK(hub::setup(m) && m.commands.empty());
  m.regs[0x68] = 0x3fe;  // another I2C firmware revision
  m.regs[0x40] = 1;
  CHECK(hub::setup(m) && m.commands.empty());
  m.regs[0x40] = 0;
  CHECK(!hub::setup(m));
  CHECK(m.clocks[0x52008] == 0x1000580);
  CHECK(m.regs[0x48] == 0x21 && m.regs[0x278] == 0x502c16);
  CHECK(m.regs[0x260] == 0x7f8fe && m.regs[0x264] == 0xffefe);
  CHECK(m.regs[0x284] == m.regs[0x260] && m.regs[0x288] == m.regs[0x264]);
  CHECK(m.regs[0x258] == 0 && m.regs[0x810] == 15 && m.regs[0x814] == 16);
}

void testCommands()
{
  setup();
  const uint8_t data[] = {0x19, 0x12, 0x34};
  uint8_t in[2] = {};
  const auto write = [&] { return hub::transfer(m, 0x35, data, 3, nullptr, 0); };
  const auto read = [&] { return hub::transfer(m, 0x35, data, 1, in, 2); };
  m.regs[0x610] = 0x409;  // stale NACK and DONE
  CHECK(!write().rc && !read().rc);
  CHECK(m.commands == std::vector<uint32_t>({0x08006a00, 0x08006a04, 0x10006a00}));
  CHECK(m.words == std::vector<uint32_t>({0x341219, 0x19}));
  CHECK(in[0] == 0x12 && in[1] == 0x34);
  m.failAt = m.commands.size() + 2;
  m.irq = 0x408;
  m.gp = 2; // controller terminates a successful read with NACK
  const auto own = read();
  CHECK(!own.rc && !own.nack && in[0] == 0x12 && in[1] == 0x34);
  for (unsigned byte = 0; byte <= 3; ++byte) {
    setup();
    m.failAt = 1;
    m.irq = 0x408;
    m.gp = byte;
    const auto r = write();
    CHECK(r.nack && r.byte == byte && r.rc == (byte == 3 ? -1 : FS19XX_BUS_INCOMPLETE));
    CHECK(m.commands.size() == 1 && !write().rc);
  }
  for (unsigned leg : {1, 2}) {
    setup();
    m.failAt = leg;
    m.irq = 0x408;
    const auto r = read();
    CHECK(r.nack && r.reading == (leg == 2) && r.rc == FS19XX_BUS_INCOMPLETE);
    CHECK(m.regs[0x908] == 3 && m.commands.size() == 2);
    if (leg == 1) CHECK(m.commands.back() == (7u << 27)); // STOP, never READ
    CHECK(!read().rc);
  }
  setup();
  // Register NACK in a combined read never completes the transfer.
  m.failAt = 1;
  m.irq = 0x408;
  m.gp = 1;
  const auto reg = read();
  CHECK(reg.rc == FS19XX_BUS_INCOMPLETE && reg.nack && !reg.reading && reg.byte == 1);
  CHECK(m.commands.size() == 2 && m.commands.back() == (7u << 27));
  setup();
  m.irq = 0x2008; // arbitration lost
  m.failAt = 1;
  const auto lost = write();
  CHECK(!lost.nack && lost.rc == FS19XX_BUS_INCOMPLETE);
  m.shortRead = true;
  in[0] = 0xcc;
  CHECK(read().rc == FS19XX_BUS_INCOMPLETE && in[0] == 0xcc);
  m.shortRead = false;
  CHECK(!read().rc);
  m.stall = true;
  const auto timeout = write();
  CHECK(!timeout.nack && timeout.rc == FS19XX_BUS_INCOMPLETE && m.aborts == 1);
  // IRQ can show a NACK or arbitration loss without command completion
  // (i2c-qcom-geni.c:419). Preserve that evidence through an abort.
  m.failAt = m.commands.size() + 1;
  m.irq = 0x408;
  m.gp = 3;
  const auto hung = write();
  CHECK(hung.nack && hung.byte == 3 && hung.rc == FS19XX_BUS_INCOMPLETE);
  m.failAt = m.commands.size() + 1;
  m.irq = 0x2008;
  CHECK(write().rc == FS19XX_BUS_INCOMPLETE);
  CHECK(m.commands.size() == m.failAt); // another master owns the wires, no STOP
  m.stall = false;
  m.regs[0x908] = 3;
  CHECK(!write().rc);
  m.clocks[0x17004] = 1u << 31;
  const auto before = m.accesses;
  CHECK(read().rc == FS19XX_BUS_INCOMPLETE && m.accesses == before);
}
struct Run {double write, read, start, stop, step;};

// The live path's start, unmute, mute and stop, one step per pass; the longest pass is what the owner is held for.
Run live()
{
  setup();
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
  return r;
}
}  // namespace

int main()
{
  testSetup();
  testCommands();
  fsmBytes = sfsm_build(fsm, sizeof fsm, 0);
  const Run r = live();
  CHECK(r.write == 90 && r.read == 112.5);
  CHECK(r.step < 2000 && r.start <= 35000 && r.stop <= 50000);
  std::printf("GENI wire time only: longest pass %.1f us, start %.1f ms, stop %.1f ms\n", r.step, r.start / 1000, r.stop / 1000);
  std::printf("PASS GENI amp bus: %u checks\n", checks);
}
