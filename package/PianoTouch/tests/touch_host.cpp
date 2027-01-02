// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoTouch's portable parts against models (not hardware):
//   - Nt36532.h against a model of the NT36532E's SPI protocol as Nt36532.h describes it (page select, auto-incrementing writes and
//     reads with the dummy byte, the engine and bootloader resets, the trim ID on one of the three hw-register tables, ENB_CASC,
//     auto copy, the hardware CRC check at BOOT_RDY over what reached its SRAM, the reset and calibration states, host commands,
//     poll info, firmware info, THP frames with their checksum), over a whole-transfer bus (the GENI engine's shape) and over
//     TouchSpiTiming.h's SPI by hand driving a bit-level model of the same chip;
//   - the image parser on synthetic images (with and without a cascaded second header) and, when given, on the real images: every
//     partition downloaded into the model must pass the model's CRC check (byte-exact SRAM contents); nothing of an image is printed;
//   - TouchMatrix.h on synthetic frames (type lock, median reference, line noise, centroid, Y flip, release) and the tip debounce;
//   - TouchTrack.h's contacts and palms through the native touch screen's router (TouchNative.h), the rotation latch, the power
//     states (a cancel of the live touches), the contact stall; Se2Bus.h's clock decoding.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. -I../../PianoDwc3 touch_host.cpp -o /tmp/touch_host && /tmp/touch_host [IMAGE.bin ...]
#include "Nt36532.h"
#include "TouchMatrix.h"
#include "TouchTrack.h"
#include "TouchNative.h"
#include "Se2Bus.h"
#include "TouchPace.h"
#include "TouchPower.h"
#ifdef PIANO_TOUCH_SYNTHETIC_HEADER
#include PIANO_TOUCH_SYNTHETIC_HEADER   // tests/synthetic-calibration.json through tooling/k27/gen-touch-calibration.py
#endif
#ifdef PIANO_TOUCH_UNIT_HEADER
#include PIANO_TOUCH_UNIT_HEADER        // the unit's private calibration (out/ only): properties checked, nothing printed
#endif
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace pianotouch;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------- the chip model
struct ChipModel {
  std::map<uint32_t, uint8_t> mem;
  uint32_t page = 0, base = 0;
  std::vector<uint8_t> in;
  bool reading = false;
  enum class St { rom, bootloader, running } st = St::rom;
  unsigned answerTable = 0;                     // the hw-register table whose reset makes the trim ID readable
  uint8_t id[6] = {0x0e, 0x01, 0x02, 0x32, 0x65, 0x03};
  uint8_t enbCasc = 0x00;                       // bit 0 clear: cascade
  bool crcOn = false, takeCommands = true;
  int autoCopyLeft = 0, resetReads = 0;
  uint32_t payload = 5192;
  uint16_t counter = 0;
  unsigned bootChecks = 0, bootFails = 0, engResets = 0, bootloaderResets = 0, transfers = 0;
  std::vector<std::pair<uint8_t, uint16_t>> hostCmds;
  uint32_t eventBuf() const { return kEventCascadeE; }

  uint8_t get(uint32_t a) const { auto i = mem.find(a); return i == mem.end() ? 0 : i->second; }
  uint32_t get24(uint32_t a) const { return get(a) | get(a + 1) << 8 | get(a + 2) << 16; }
  uint32_t get32(uint32_t a) const { return get24(a) | uint32_t(get(a + 3)) << 24; }
  bool isTrim(uint32_t a) const { return a >= kHwRegs[answerTable].trim && a < kHwRegs[answerTable].trim + 6; }
  uint8_t readByte(uint32_t a)
  {
    if (isTrim(a)) return st == St::bootloader ? id[a - kHwRegs[answerTable].trim] : 0;
    if (a == kEnbCasc) return enbCasc;
    if (a == kTxAutoCopyEn) {
      if (autoCopyLeft > 0) { --autoCopyLeft; return 0x56; }
      return 0;
    }
    if (a == eventBuf() + kEvResetComplete && st == St::running) return ++resetReads < 3 ? 0xa0 : 0xa3;
    return get(a);
  }
  // A read transfer: MISO byte i (0 and 1: the offset and the dummy) from the offset byte alone.
  uint8_t out(size_t i) { return reading && i >= 2 ? readByte(base + uint32_t(i - 2)) : 0; }
  void begin() { in.clear(); reading = false; ++transfers; }
  void take(uint8_t b)
  {
    if (in.empty()) {
      reading = !(b & 0x80);
      base = page + (b & 0x7f);
    }
    in.push_back(b);
  }
  void end()
  {
    if (in.empty() || reading) return;
    if (in[0] == 0xff) {
      if (in.size() >= 3) page = uint32_t(in[1]) << 15 | uint32_t(in[2]) << 7;
      return;
    }
    const uint32_t a = base;
    const size_t n = in.size() - 1;
    for (size_t k = 0; k < n; ++k)
      if (!isTrim(a + uint32_t(k))) mem[a + uint32_t(k)] = in[1 + k];
    const uint8_t v = in[1];
    if (a == kEngReset && v == 0x5a) { st = St::rom; ++engResets; }
    for (unsigned t = 0; t < 3; ++t)
      if (a == kHwRegs[t].swrst && v == 0x69) {
        ++bootloaderResets;
        st = t == answerTable || st == St::bootloader ? St::bootloader : St::rom;
        crcOn = false;
        resetReads = 0;
        mem[eventBuf() + kEvResetComplete] = 0;
      }
    if (a == kTxAutoCopyEn && v == 0x56) autoCopyLeft = 3;
    if (a == eventBuf() + kEvHostCmd && v == 0xae) crcOn = true;
    if (a == eventBuf() + kEvHostCmd && v == 0xbf && n >= 5) {
      hostCmds.push_back({in[2], uint16_t(in[4] | in[5] << 8)});
      if (takeCommands) mem[eventBuf() + kEvHostCmd] = 0;   // taken
    }
    if (a == eventBuf() + kEvHostCmd && v == kPenModelCommand && takeCommands) mem[a] = 0;
    if (a == kBootRdy && v == 1) boot();
  }
  uint32_t crcAt(uint32_t des, uint32_t len)
  {
    std::vector<uint8_t> b((len + 4) / 4 * 4);
    for (size_t i = 0; i < b.size(); ++i) b[i] = get(des + uint32_t(i));
    return crc32Words(b.data(), len, uint32_t(b.size()));
  }
  void boot()
  {
    ++bootChecks;
    const bool ilm = crcAt(get24(kIlmDes), get24(kIlmLength)) == get32(kIlmGolden);
    const bool dlm = crcAt(get24(kDlmDes), get24(kDlmLength)) == get32(kDlmGolden);
    if (st != St::bootloader || !crcOn || !ilm || !dlm) { ++bootFails; return; }
    st = St::running;
    resetReads = 0;
    mem[kPollInfoCascadeE + 2] = uint8_t(payload);
    mem[kPollInfoCascadeE + 3] = uint8_t(payload >> 8);
    const uint32_t info = eventBuf() + kEvFwInfo;
    mem[info] = 0x21;
    mem[info + 1] = 0xde;
    mem[info + 2] = 40;
    mem[info + 3] = 60;
  }
  // A THP frame into the event buffer: transport block bytes 0..255, the packet from byte 256. extra(r, c) on a 1000 baseline.
  template <class Extra>
  void produce(uint8_t type, Extra extra, bool badSum = false, uint8_t transport = 0x01)
  {
    const uint32_t e = eventBuf();
    for (uint32_t i = 0; i < 256; ++i) mem[e + i] = uint8_t(transport + (i & 0x0f) * (transport == 0x01));
    std::vector<uint8_t> p(payload, 0);
    p[0] = 0xa5;
    put16(&p[2], counter);
    p[24] = 2;
    put16(&p[28], counter);
    p[48] = 60;
    p[49] = 40;
    p[56] = type;
    for (uint32_t r = 0; r < 40; ++r)
      for (uint32_t c = 0; c < 60; ++c) put16(&p[64 + (r * 60 + c) * 2], uint16_t(1000 + int((r * 7 + c * 13 + counter * 5) % 9) - 4 + extra(r, c)));
    const uint32_t words = (payload - 20) / 4;
    uint32_t s = 0;
    for (uint32_t i = 0; i < words * 2; ++i) s += le16(&p[20 + i * 2]);
    const uint16_t sum = uint16_t((~s + 1) ^ (badSum ? 1 : 0));
    put16(&p[4], sum);
    put32(&p[8], words);
    put16(&p[12], uint16_t(~sum));
    put32(&p[16], ~words);
    for (uint32_t i = 0; i < payload; ++i) mem[e + 256 + i] = p[i];
    ++counter;
  }
};

// The whole-transfer bus (the GENI engine's shape): one transfer = one chip-select window.
struct ByteBus {
  ChipModel *m;
  uint32_t maxLen = 0, sleptMs = 0;
  static int xfer(void *ctx, const uint8_t *tx, uint8_t *rx, uint32_t len)
  {
    ByteBus *b = static_cast<ByteBus *>(ctx);
    if (len > 65536) return -22;   // the DMA buffer
    if (len > b->maxLen) b->maxLen = len;
    b->m->begin();
    for (uint32_t i = 0; i < len; ++i) {
      const uint8_t o = b->m->out(i);
      if (rx) rx[i] = o;
      b->m->take(tx[i]);
    }
    b->m->end();
    return 0;
  }
  static void sleep(void *ctx, unsigned ms) { static_cast<ByteBus *>(ctx)->sleptMs += ms; }
};

// A bit-level mode-0 slave around the same model, for bitSpiTransfer.
struct BitSlave {
  ChipModel *m;
  bool cs = true, clk = false, mosi = false;
  uint8_t shiftIn = 0, cur = 0;
  unsigned bits = 0;
  size_t index = 0;
  uint64_t edges = 0;
  bool misoLevel() const { return !cs && (cur & 0x80); }
  void setCs(bool high)
  {
    if (cs && !high) { m->begin(); index = 0; bits = 0; cur = m->out(0); }
    if (!cs && high) m->end();
    cs = high;
  }
  void setClk(bool high)
  {
    if (!cs && !clk && high) {   // rising: sample
      shiftIn = uint8_t(shiftIn << 1 | (mosi ? 1 : 0));
      ++edges;
    }
    if (!cs && clk && !high) {   // falling: next bit out
      cur = uint8_t(cur << 1);
      if (++bits == 8) {
        m->take(shiftIn);
        bits = 0;
        ++index;
        cur = m->out(index);
      }
    }
    clk = high;
  }
};
BitSlave *gSlave;
#include "TouchSpiTiming.h"
struct touch_spi {};
static inline void touch_spi_set(touch_spi *, touch_spi_pin pin, int high)
{
  if (pin == TOUCH_SPI_MOSI) gSlave->mosi = high;
  if (pin == TOUCH_SPI_CLK) gSlave->setClk(high);
  if (pin == TOUCH_SPI_CS) gSlave->setCs(high);
}
static inline uint32_t touch_spi_get(touch_spi *, touch_spi_pin) { return gSlave->misoLevel(); }
static inline void touch_spi_barrier(touch_spi *) {}
static inline void touch_spi_pace(touch_spi *) {}
static inline void touch_spi_pace_queued(touch_spi *) {}
static inline void touch_spi_pace_loaded(touch_spi *, uint32_t) {}
static inline void touch_delay_us(unsigned) {}
int bitXfer(void *, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
  touch_spi bus;
  touch_spi_transfer(&bus, tx, rx, len);
  return 0;
}

// ------------------------------------------------------------------------------------------------------------- images
std::vector<uint8_t> syntheticImage(bool cascade2nd, uint32_t seed)
{
  std::vector<uint8_t> d(0x10000, 0);
  uint32_t x = seed;
  for (size_t i = 0x100; i < 0xf000; ++i) { x = x * 1103515245u + 12345u; d[i] = uint8_t(x >> 16); }
  const uint32_t end = 0x100;
  put32(&d[0], end);   put32(&d[4], 0x000000); put32(&d[8], 0x1fff);    // ILM: bin = the header's end
  put32(&d[12], 0x4000); put32(&d[16], 0x040000); put32(&d[20], 0x0fff); // DLM
  d[0x20] = cascade2nd ? 0x02 : 0x00;
  d[0x28] = 0;
  // Info record 0: the header itself (bin 0 < end) to SRAM 0x80000, 0x3f bytes; the rest empty.
  put32(&d[0x30], 0x080000); put32(&d[0x34], 0x3f); put32(&d[0x38], 0); put32(&d[0x3c], 0x12345678);
  if (cascade2nd) { put32(&d[end - 0x10], 0x090000); put32(&d[end - 0x0c], 0x1f); put32(&d[end - 0x08], 0x40); put32(&d[end - 0x04], 0); }
  d[0xf000] = 0x17; d[0xf001] = 0xe8;   // version and its complement
  d[0xfffd] = 'N'; d[0xfffe] = 'V'; d[0xffff] = 'T';
  return d;
}

struct Rig {
  ChipModel m;
  ByteBus bb{&m};
  std::vector<uint8_t> tx = std::vector<uint8_t>(63 * 1024 + 8), rx = std::vector<uint8_t>(kMaxFrame + 8);
  Chip c;
  explicit Rig(bool bits)
  {
    c.tx = tx.data();
    c.rx = rx.data();
    c.txBytes = uint32_t(tx.size());
    c.rxBytes = uint32_t(rx.size());
    if (bits) c.bus = Bus{nullptr, bitXfer, ByteBus::sleep, 512, 64};
    else c.bus = Bus{&bb, ByteBus::xfer, ByteBus::sleep, 63 * 1024, kMaxFrame - 2};
    if (bits) c.bus.ctx = &bb;
  }
};

void testParse()
{
  for (bool casc : {false, true}) {
    const std::vector<uint8_t> d = syntheticImage(casc, 7);
    Image im;
    CHECK(parseImage(d.data(), uint32_t(d.size()), im) == kOk);
    CHECK(im.bytes == 0x10000 && im.version == 0x17 && im.cascade2nd == casc);
    CHECK(im.part[0].bin == 0x100 && im.part[0].size == 0x1fff && im.part[1].sram == 0x040000 && im.part[1].size == 0x0fff);
    CHECK(im.part[0].crc == crc32Words(d.data() + 0x100, 0x1fff, uint32_t(d.size()) - 0x100));
    CHECK(im.count == 2 + (casc ? (0x100 / 2 - 0x30 + 15) / 16 + 1 : (0x100 - 0x30) / 16));
    CHECK(im.part[2].sram == 0x080000 && im.part[2].size == 0x3f);
    if (casc) CHECK(im.part[3].sram == 0x090000 && im.part[3].bin == 0x40);   // after the header: the cascaded second header
    std::vector<uint8_t> bad = d;
    bad[0xf001] ^= 1;
    CHECK(parseImage(bad.data(), uint32_t(bad.size()), im) == kErrImage);
    bad = d;
    bad[0xffff] = 'X';
    CHECK(parseImage(bad.data(), uint32_t(bad.size()), im) == kErrImage);
    bad = d;
    put32(bad.data() + 8, 0xffffffffu);
    CHECK(parseImage(bad.data(), uint32_t(bad.size()), im) == kErrImage);
    CHECK(parseImage(d.data(), 0x1000, im) == kErrParam);
  }
}

// identify, download, start, frames: the whole bring-up on the model.
bool bringUp(Rig &r, const std::vector<uint8_t> &fw, const char *what)
{
  Image im;
  CHECK(parseImage(fw.data(), uint32_t(fw.size()), im) == kOk);
  CHECK(identify(r.c) == kOk);
  CHECK(r.c.table == int(r.m.answerTable) && r.c.e && r.c.cascade && r.c.eventBuf == kEventCascadeE && r.c.pollInfo == kPollInfoCascadeE);
  CHECK(r.m.engResets == 1);
  const int rc = download(r.c, im, fw.data(), uint32_t(fw.size()));
  if (rc) std::printf("  %s: download rc %d at attempt %u stage %u (model boot checks %u, failed %u)\n", what, rc, r.c.attempt, r.c.stage,
                      r.m.bootChecks, r.m.bootFails);
  CHECK(rc == kOk && r.m.st == ChipModel::St::running && r.c.resetState >= 0xa0);
  CHECK(r.c.attempt == 1 && r.m.bootFails == 0);
  CHECK(start(r.c, true, 2) == kOk && r.c.stylusRc == kOk && r.c.baselineRc == kOk && r.c.modeRc == kOk);
  CHECK(r.c.payload == 5192 && r.c.payloadReported == 5192 && r.c.fwInfoValid && r.c.fwVersion == 0x21 && r.c.calibrated);
  // The stock driver's and Ubuntu's order and values: stylus scanning off, the idle baseline updated (1), operating mode 2.
  CHECK(r.m.hostCmds.size() == 3 && r.m.hostCmds[0] == std::make_pair(uint8_t(kCmdStylus), uint16_t(0)) &&
        r.m.hostCmds[1] == std::make_pair(uint8_t(kCmdIdleBaseline), uint16_t(1)) &&
        r.m.hostCmds[2] == std::make_pair(uint8_t(kCmdOpMode), uint16_t(2)));
  return rc == kOk;
}

void testBringUpBytes()
{
  {   // The page select itself needs three TX bytes even when the transfer only writes one data byte.
    Rig r(false);
    r.c.txBytes = 2;
    r.c.bus.maxWrite = 1;
    CHECK(writeByte(r.c, kEngReset, 0x5a) == kErrParam && r.bb.maxLen == 0);
    r.c.txBytes = 3;
    CHECK(writeByte(r.c, kEngReset, 0x5a) == kOk && r.bb.maxLen == 3 && r.m.engResets == 1);
  }
  for (unsigned table = 0; table < 3; ++table)
    for (bool casc : {false, true}) {
      Rig r(false);
      r.m.answerTable = table;
      bringUp(r, syntheticImage(casc, 11 + table), "synthetic");
      CHECK(r.bb.maxLen <= 63 * 1024 + 1);
      std::vector<uint8_t> f(kMaxFrame + 8);
      r.m.produce(3, [](uint32_t, uint32_t) { return 0; });
      CHECK(readFrame(r.c, f.data(), uint32_t(f.size())) == kOk && f[0] == 0);
      CHECK(frameKind(f.data(), uint32_t(f.size())) == FrameKind::data && packetChecksum(f.data() + kTransportBytes, r.c.payload) == 1);
      PacketFields pf;
      CHECK(packetFields(f.data() + kTransportBytes, r.c.payload, pf));
      CHECK(pf.marker == 0xa5 && pf.rows == 40 && pf.cols == 60 && pf.type == 3 && pf.counter == 0);
      r.m.produce(3, [](uint32_t, uint32_t) { return 0; }, true);
      CHECK(readFrame(r.c, f.data(), uint32_t(f.size())) == kOk && packetChecksum(f.data() + kTransportBytes, r.c.payload) == 0);
      r.m.produce(3, [](uint32_t, uint32_t) { return 0; }, false, 0x77);
      CHECK(readFrame(r.c, f.data(), uint32_t(f.size())) == kOk && frameKind(f.data(), uint32_t(f.size())) == FrameKind::handshake);
      r.m.produce(3, [](uint32_t, uint32_t) { return 0; }, false, 0xfd);
      CHECK(readFrame(r.c, f.data(), uint32_t(f.size())) == kOk && frameKind(f.data(), uint32_t(f.size())) == FrameKind::watchdog);
    }
  // Commands never taken: start still completes, the results say so (5 tries each).
  {
    Rig r(false);
    r.m.takeCommands = false;
    const std::vector<uint8_t> fw = syntheticImage(false, 9);
    Image im;
    parseImage(fw.data(), uint32_t(fw.size()), im);
    CHECK(identify(r.c) == kOk && download(r.c, im, fw.data(), uint32_t(fw.size())) == kOk);
    CHECK(start(r.c, true, 2) == kOk && r.c.stylusRc == kErrTimeout && r.c.baselineRc == kErrTimeout && r.c.modeRc == kErrTimeout &&
          r.m.hostCmds.size() == 15);
    CHECK(start(r.c, false, 0x10000) == kOk && r.c.stylusRc == kErrTimeout && r.c.baselineRc == 1 && r.c.modeRc == 1 &&
          r.m.hostCmds.size() == 20);
  }
  // No controller: the trim never matches.
  {
    Rig r(false);
    r.m.id[3] = 0x00;
    CHECK(identify(r.c) == kErrChip && r.c.tries == 15);
  }
  // After a suspend or the display's return (TouchPower.h): the probe reads the firmware info and the reset state only. Kept after
  // the start; a controller that lost its SRAM (the panel's power went) reads as lost; the download brings it back; another image
  // (a different version) is not the one start() saw.
  {
    Rig r(false);
    const std::vector<uint8_t> fw = syntheticImage(true, 13);
    CHECK(bringUp(r, fw, "probe"));
    const unsigned transfers = r.m.transfers, hostCmds = unsigned(r.m.hostCmds.size());
    bool kept = false;
    CHECK(probeState(r.c, &kept) == kOk && kept && r.c.probeVersion == 0x21 && r.c.probeReset >= kResetStateInit);
    CHECK(r.m.hostCmds.size() == hostCmds && r.m.transfers > transfers && r.m.bootChecks == 1);   // reads only: no command, no boot
    r.m.st = ChipModel::St::rom;
    for (uint32_t i = 0; i < 4; ++i) r.m.mem.erase(r.m.eventBuf() + kEvFwInfo + i);
    r.m.mem[r.m.eventBuf() + kEvResetComplete] = 0;
    CHECK(probeState(r.c, &kept) == kOk && !kept);
    Image im;
    parseImage(fw.data(), uint32_t(fw.size()), im);
    FrameRecovery recovery;
    for (unsigned n = 0; n < kWatchdogRun; ++n) recovery.observed(FrameResult::watchdog);
    CHECK(recovery.due(100, true) && !recovery.due(100, false));
    CHECK(download(r.c, im, fw.data(), uint32_t(fw.size())) == kOk && start(r.c, true, 2) == kOk);
    recovery.finished(100, true);
    CHECK(!recovery.pending && !recovery.watchdog);
    // A dropped frame or a handshake (alive, no frame) is held through; a watchdog block interrupts a contact.
    CHECK(!interruptsContact(FrameResult::usable) && !interruptsContact(FrameResult::duplicate) &&
          !interruptsContact(FrameResult::handshake) && !interruptsContact(FrameResult::invalid) &&
          interruptsContact(FrameResult::watchdog));
    FrameRecovery handshake;
    handshake.observed(FrameResult::invalid);
    CHECK(handshake.faults == 1);
    handshake.observed(FrameResult::handshake);
    CHECK(!handshake.pending && handshake.faults == 0 && handshake.watchdog == 0);
    CHECK(probeState(r.c, &kept) == kOk && kept);
    r.m.mem[r.m.eventBuf() + kEvFwInfo] = 0x22;
    r.m.mem[r.m.eventBuf() + kEvFwInfo + 1] = 0xdd;
    CHECK(probeState(r.c, &kept) == kOk && !kept);
  }
  // A corrupt SRAM write (the model drops the CRC on): three attempts, then the reset state is never reached.
  {
    Rig r(false);
    const std::vector<uint8_t> fw = syntheticImage(false, 5);
    Image im;
    parseImage(fw.data(), uint32_t(fw.size()), im);
    CHECK(identify(r.c) == kOk);
    Image bad = im;
    bad.count = kMaxPartitions + 1;
    CHECK(download(r.c, bad, fw.data(), uint32_t(fw.size())) == kErrParam);
    const uint32_t maxWrite = r.c.bus.maxWrite;
    r.c.bus.maxWrite = 0;
    CHECK(download(r.c, im, fw.data(), uint32_t(fw.size())) == kErrParam);
    r.c.bus.maxWrite = maxWrite;
    im.part[0].crc ^= 1;
    CHECK(download(r.c, im, fw.data(), uint32_t(fw.size())) == kErrTimeout && r.m.bootChecks == 3 && r.m.bootFails == 3 && r.c.stage == 8);
  }
}

void testStaleIrqDrain()
{
  Rig r(false);
  bringUp(r, syntheticImage(false, 12), "stale IRQ");
  const auto zero = [](uint32_t, uint32_t) { return 0; };
  r.m.counter = 0xffff;
  r.m.produce(3, zero);
  FrameSequence seq{0xffff, true};
  r.bb.maxLen = 0;
  CHECK(peekFrame(r.c, seq) == FramePeek::duplicate && r.bb.maxLen == kTransportBytes + kChecksumPrefixBytes + 1);
  r.m.produce(3, zero);
  CHECK(peekFrame(r.c, seq) == FramePeek::fresh && seq.last == 0xffff);
  r.m.produce(3, zero, false, 0x77);
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);
  r.m.produce(3, zero, false, 0xfd);
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);
  r.m.counter = 0xfffe;
  r.m.produce(3, zero);
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);   // backwards
  r.m.counter = 0;
  r.m.produce(3, zero);
  const uint32_t header = r.c.eventBuf + kTransportBytes - 1;
  r.m.mem[header] = 0;
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);
  r.m.mem[header] = 0xa5;
  r.m.mem[header + 12] ^= 1;
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);   // torn header
  const uint32_t txBytes = r.c.txBytes;
  r.c.txBytes = kTransportBytes;
  r.bb.maxLen = 0;
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable && r.bb.maxLen == 0);
  r.c.txBytes = txBytes;
  r.c.bus.xfer = [](void *, const uint8_t *, uint8_t *, uint32_t) { return -5; };
  CHECK(peekFrame(r.c, seq) == FramePeek::unusable);

  StaleIrq storm;
  unsigned drains = 0;
  for (unsigned i = 1; i <= 100; ++i) {
    CHECK(storm.probeNext() == (i != 1 && i != 8));
    if (storm.drainNext()) {
      CHECK(i == 8);
      ++drains;
    }
    storm.observed(FrameResult::duplicate, i * 50);
  }
  CHECK(drains == 1);
  storm.expire(5400);
  CHECK(storm.probeNext());
  storm.expire(5401);
  CHECK(!storm.probeNext());
  for (unsigned i = 0; i < 7; ++i) storm.observed(FrameResult::duplicate, 5500 + i);
  CHECK(storm.drainNext());
  storm.observed(FrameResult::usable, 5507);   // a drain can return a fresh frame
  CHECK(!storm.probeNext() && !storm.drainNext());
  storm.observed(FrameResult::duplicate, 5508);
  storm.observed(FrameResult::watchdog, 5509);
  CHECK(!storm.probeNext());
}

void testStaleIrqBackoff()
{
  StaleIrq storm;
  for (unsigned i = 1; i <= 100; ++i) {
    storm.observed(FrameResult::duplicate, i * 16);
    CHECK(storm.backoffMs() == (i < 16 ? 0u : i < 32 ? 16u : 32u));
  }
  storm.reset();
  CHECK(storm.backoffMs() == 0);
}

void testStaleIrqReDoze()
{
  StaleIrq storm;
  for (unsigned i = 1; i < 16; ++i) storm.observed(FrameResult::duplicate, 3983 + i);
  CHECK(!storm.reDozeDue(4000, 1000));
  storm.observed(FrameResult::duplicate, 3999);
  CHECK(!storm.reDozeDue(3999, 1000));
  CHECK(storm.reDozeDue(4000, 1000));
  storm.reDozed = true;
  CHECK(!storm.reDozeDue(4001, 1000));
  storm.observed(FrameResult::usable, 4002);
  for (unsigned i = 0; i < 16; ++i) storm.observed(FrameResult::duplicate, 4003 + i);
  CHECK(!storm.reDozeDue(4019, 4002));   // fresh contact delays the next command
  for (uint64_t now = 4050; now < 7002; now += 32) storm.observed(FrameResult::duplicate, now);
  CHECK(storm.reDozeDue(7002, 4002));

  Rig r(false);
  bringUp(r, syntheticImage(false, 13), "storm re-doze");
  StormDoze ack;
  const unsigned slept = r.bb.sleptMs;
  CHECK(sendHostCommand(r.c, kCmdOpMode, kIdleOpMode) == kOk);
  CHECK(r.m.hostCmds.size() == 4 && r.m.hostCmds.back() == std::make_pair(uint8_t(1), uint16_t(2)));
  CHECK(r.bb.sleptMs == slept);
  ack.sent(100);
  CHECK(!ack.due(109) && ack.due(110));
  uint8_t status = 0xff;
  CHECK(read(r.c, r.c.eventBuf + kEvHostCmd, &status, 1) == kOk);
  CHECK(ack.observed(116, true, status) == StormDoze::Ack::done && !ack.pending());
  ack.sent(200);
  CHECK(ack.observed(216, true, 0xbf) == StormDoze::Ack::wait && !ack.due(225) && ack.due(226));
  CHECK(ack.observed(310, true, 0xbf) == StormDoze::Ack::failed && !ack.pending());
  ack.sent(400);
  CHECK(ack.observed(416, false, 0) == StormDoze::Ack::failed && !ack.pending());
  ack.sent(500);
  ack.cancel();
  CHECK(!ack.due(516));
}

void testBringUpBits()
{
  Rig r(true);
  BitSlave s{&r.m};
  gSlave = &s;
  bringUp(r, syntheticImage(true, 3), "synthetic by hand");
  std::vector<uint8_t> f(kMaxFrame + 8);
  r.m.produce(3, [](uint32_t rr, uint32_t cc) { return rr == 5 && cc == 7 ? 500 : 0; });
  CHECK(readFrame(r.c, f.data(), uint32_t(f.size())) == kOk && packetChecksum(f.data() + kTransportBytes, r.c.payload) == 1);
  CHECK(le16(f.data() + kTransportBytes + 64 + (5 * 60 + 7) * 2) >= 1496);
  CHECK(s.edges > 100000);
}

void testRealImages(int argc, char **argv)
{
  for (int i = 1; i < argc; ++i) {
    std::ifstream f(argv[i], std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.empty()) { std::printf("FAIL: cannot read image %d\n", i); ++failures; continue; }
    Image im;
    const int rc = parseImage(d.data(), uint32_t(d.size()), im);
    CHECK(rc == kOk);
    if (rc) continue;
    uint32_t total = 0;
    for (uint32_t k = 0; k < im.count; ++k) total += im.part[k].size ? im.part[k].size + 1 : 0;
    Rig r(false);
    const bool ok = bringUp(r, d, "image");
    std::printf("  image %d: %zu bytes, %u partitions, %u bytes to SRAM, cascaded second header %s: model download %s\n", i, d.size(),
                im.count, total, im.cascade2nd ? "yes" : "no", ok ? "passes the CRC check" : "FAILED");
  }
}

// ------------------------------------------------------------------------------------------------------------- the matrix
std::vector<uint8_t> packet(uint8_t type, uint16_t no, int32_t (*extra)(uint32_t, uint32_t), bool badSum = false)
{
  ChipModel m;
  m.counter = no;
  m.produce(type, [extra](uint32_t r, uint32_t c) { return extra ? extra(r, c) : 0; }, badSum);
  std::vector<uint8_t> p(m.payload);
  for (uint32_t i = 0; i < m.payload; ++i) p[i] = m.get(m.eventBuf() + 256 + i);
  return p;
}
int32_t blob(uint32_t r, uint32_t c)
{
  if (r == 10 && c == 45) return 600;
  return r >= 9 && r <= 11 && c >= 44 && c <= 46 ? 300 : 0;
}
int32_t blobAndNoisyRow(uint32_t r, uint32_t c) { return blob(r, c) + (r == 30 ? 150 : 0); }
int32_t drift(uint32_t, uint32_t) { return 40; }

void testMatrix()
{
  auto m = std::make_unique<Matrix>();
  MatrixConfig flipped;
  flipped.flipY = true;   // the CSOT orientation (Project-SunUEFI's test case)
  matrixReset(*m, flipped);
  uint16_t no = 0;
  auto feed = [&](uint8_t type, int32_t (*extra)(uint32_t, uint32_t), bool bad = false) {
    const std::vector<uint8_t> p = packet(type, no++, extra, bad);
    return matrixFeed(*m, p.data(), uint32_t(p.size()));
  };
  CHECK(feed(1, nullptr, true) == Feed::badChecksum && m->badChecksum == 1);
  for (unsigned n = 0; n < 8; ++n) CHECK(feed(6, nullptr) == Feed::learning);   // pen frames never become the type
  for (unsigned n = 0; n < kProbeFrames; ++n) CHECK(feed(1, nullptr) == Feed::learning);
  CHECK(m->refType == 1);
  for (unsigned n = 0; n < kRefFrames; ++n) CHECK(feed(1, nullptr) == Feed::learning);
  CHECK(m->haveReference && m->rows == 40 && m->cols == 60);
  CHECK(feed(1, nullptr) == Feed::decoded && !m->touching);
  CHECK(feed(1, blobAndNoisyRow) == Feed::decoded && m->touching);
  const int32_t x = int32_t((45 * 1024 + 512) * 3200ll / (60 * 1024)), y = 2136 - int32_t((10 * 1024 + 512) * 2136ll / (40 * 1024));
  CHECK(m->x >= x - 2 && m->x <= x + 2 && m->y >= y - 2 && m->y <= y + 2);
  CHECK(y > 2136 / 2 && !m->calibrated);   // reversed: row 10 of 40 lands in the lower half
  CHECK(feed(2, blob) == Feed::otherType && m->touching);
  CHECK(feed(1, nullptr) == Feed::decoded && !m->touching);
  for (unsigned n = 0; n < 20; ++n) CHECK(feed(1, drift) == Feed::decoded && !m->touching);   // a uniform shift is no touch
  // No flip (the default, BOE): Y along the rows as they come.
  MatrixConfig cfg;
  matrixReset(*m, cfg);
  for (unsigned n = 0; n < kProbeFrames + kRefFrames; ++n) feed(1, nullptr);
  CHECK(feed(1, blob) == Feed::decoded && m->touching && m->y >= 2136 - y - 2 && m->y <= 2136 - y + 2);
  // The tip: down on the second frame with a contact, up after three without.
  Tip t;
  CHECK(tipUpdate(t, true, 100, 100) == TipEvent::none);
  CHECK(tipUpdate(t, true, 101, 100) == TipEvent::down && t.down && t.x == 101);
  CHECK(tipUpdate(t, true, 101, 100) == TipEvent::none);
  CHECK(tipUpdate(t, true, 150, 120) == TipEvent::move && t.x == 150 && t.y == 120);
  CHECK(tipUpdate(t, false, 0, 0) == TipEvent::none && tipUpdate(t, false, 0, 0) == TipEvent::none);
  CHECK(tipUpdate(t, true, 151, 120) == TipEvent::move);   // a dropout of two frames keeps the drag
  CHECK(tipUpdate(t, false, 0, 0) == TipEvent::none && tipUpdate(t, false, 0, 0) == TipEvent::none);
  CHECK(tipUpdate(t, false, 0, 0) == TipEvent::up && !t.down && t.x == 151);
  CHECK(tipUpdate(t, true, 10, 10) == TipEvent::none && tipUpdate(t, false, 0, 0) == TipEvent::none);   // one noisy frame: no click
  CHECK(tipUpdate(t, true, 10, 10) == TipEvent::none && tipUpdate(t, true, 10, 10) == TipEvent::down);
  CHECK(tipCancel(t) == TipEvent::up && tipCancel(t) == TipEvent::none && t.downs == 2 && t.ups == 2);
}

static void testPacketBounds()
{
  auto m = std::make_unique<Matrix>();
  matrixReset(*m, MatrixConfig());
  const auto good = packet(1, 0, nullptr);
  constexpr unsigned matrixEnd = 64 + 40 * 60 * 2;
  for (size_t n : {size_t(0), size_t(19), size_t(63), size_t(matrixEnd - 1), good.size() - 1}) {
    const std::vector<uint8_t> shortPacket(good.begin(), good.begin() + n);
    CHECK(packetChecksum(shortPacket.data(), uint32_t(n)) == -1);
    const Feed expected = n < 64 ? Feed::skipped : Feed::badChecksum;
    CHECK(matrixFeed(*m, shortPacket.data(), uint32_t(n)) == expected);
  }
  for (unsigned offset : {4u, 8u, 12u, 16u, 64u, matrixEnd - 1}) {
    auto bad = good;
    bad[offset] ^= 1;
    CHECK(packetChecksum(bad.data(), uint32_t(bad.size())) == (offset < 20 ? -1 : 0));
    CHECK(matrixFeed(*m, bad.data(), uint32_t(bad.size())) == Feed::badChecksum);
  }
  auto withChecksumEnd = [&](unsigned end, uint8_t rows, uint8_t cols) {
    auto p = good;
    p[48] = cols;
    p[49] = rows;
    const uint32_t words = (end - 20) / 4;
    uint32_t sum = 0;
    for (unsigned i = 20; i < end; i += 2) sum += le16(p.data() + i);
    const uint16_t check = uint16_t(0u - sum);
    put16(p.data() + 4, check);
    put32(p.data() + 8, words);
    put16(p.data() + 12, uint16_t(~check));
    put32(p.data() + 16, ~words);
    CHECK(packetChecksum(p.data(), uint32_t(p.size())) == 1);
    return matrixFeed(*m, p.data(), uint32_t(p.size()));
  };
  CHECK(withChecksumEnd(24, 40, 60) == Feed::skipped);
  CHECK(withChecksumEnd(matrixEnd - 4, 40, 60) == Feed::skipped);
  CHECK(withChecksumEnd(matrixEnd, 0, 60) == Feed::skipped);
  CHECK(withChecksumEnd(matrixEnd, 255, 255) == Feed::skipped);
  CHECK(m->probeCount == 0 && m->refCount == 0);
  CHECK(withChecksumEnd(matrixEnd, 40, 60) == Feed::learning && m->probeCount == 1);
}

// ------------------------------------------------------------------------------------------------------------- calibration
// The synthetic calibration (tests/synthetic-calibration.json uses the same formulas): non-uniform steps of 51..55 px.
Calibration synthetic()
{
  Calibration c{};
  c.present = true;
  for (int i = 0; i < 40; ++i) c.rowMap[i] = 26 + 53 * i + (i % 3 == 0 ? 1 : 0);
  for (int i = 0; i < 60; ++i) c.columnMap[i] = 26 + 53 * i + (i * 2) % 3;
  c.rowMaximum = 21360;
  c.columnMaximum = 32000;
  c.edgeBase = 2700;
  c.edgeSize = 600;
  c.edgeGain = 4350;
  c.projectVendorId = kVendorBoe;
  c.invertY = -1;
  return c;
}
// piano-thp's domainContact over a blob's 3 x 3 nodes (weights delta - 25), computed here independently, pixels x 10.
int32_t weighted(const int32_t *map, const int32_t weights[3], int first)
{
  int64_t sum = 0, w = 0;
  for (int k = 0; k < 3; ++k) {
    sum += int64_t(weights[k]) * map[first + k] * 10;
    w += weights[k];
  }
  return int32_t((2 * sum + w) / (2 * w));
}
int32_t blobAt(uint32_t r, uint32_t c, uint32_t r0, uint32_t c0)
{
  if (r == r0 && c == c0) return 600;
  return int32_t(r) >= int32_t(r0) - 1 && r <= r0 + 1 && int32_t(c) >= int32_t(c0) - 1 && c <= c0 + 1 ? 300 : 0;
}

void testCalibration()
{
  const Calibration c = synthetic();
  CHECK(calibrationValid(c));
  {
    Calibration bad = c;
    bad.rowMap[7] = bad.rowMap[6];
    CHECK(!calibrationValid(bad));
    bad = c;
    bad.columnMap[59] = 3200;
    CHECK(!calibrationValid(bad));
    bad = c;
    bad.edgeSize = 10680;
    CHECK(!calibrationValid(bad));
    bad = c;
    bad.present = false;
    CHECK(!calibrationValid(bad));
  }
  // The edge mapping: identity inside, stretched to the ends, monotonic, the low edge of Y one unit lower.
  CHECK(mapEdgeAxis(5000, 32000, false, c) == 5000 && mapEdgeAxis(600, 32000, false, c) == 600 && mapEdgeAxis(31400, 32000, false, c) == 31400);
  CHECK(mapEdgeAxis(0, 32000, false, c) == 1 && mapEdgeAxis(0, 21360, true, c) == 0 && mapEdgeAxis(31999, 32000, false, c) == 31999);
  CHECK(mapEdgeAxis(400, 32000, false, c) == 600 - 4350 * 200 / 2700 && mapEdgeAxis(400, 32000, false, c) < 400);
  CHECK(mapEdgeAxis(31700, 32000, false, c) == 31400 + 4350 * 300 / 2700 && mapEdgeAxis(31700, 32000, false, c) > 31700);
  int32_t last = -1;
  bool monotonic = true;
  for (int32_t v = 0; v < 21360; v += 7) {
    const int32_t m = mapEdgeAxis(v, 21360, true, c);
    monotonic = monotonic && m >= last;
    last = m;
  }
  CHECK(monotonic);
#ifdef PIANO_TOUCH_SYNTHETIC_HEADER
  // The generator's round trip: the JSON file through the header equals the formulas.
  CHECK(kSyntheticCalibrationPresent && calibrationValid(kSyntheticCalibration) && kSyntheticCalibration.invertY == -1 &&
        kSyntheticCalibration.projectVendorId == kVendorBoe && kSyntheticCalibration.edgeGain == c.edgeGain);
  CHECK(std::memcmp(kSyntheticCalibration.rowMap, c.rowMap, sizeof c.rowMap) == 0 &&
        std::memcmp(kSyntheticCalibration.columnMap, c.columnMap, sizeof c.columnMap) == 0);
#endif
  // The centroid exactly, on an asymmetric blob without noise: the weights are delta - 25 (corners of 30 count 5, not 30), a node of
  // another contact (its signal rises away from the peak, or its peak is as near) none.
  {
    auto m = std::make_unique<Matrix>();
    MatrixConfig cfg;
    cfg.cal = &c;
    matrixReset(*m, cfg);
    m->rows = 40;
    m->cols = 60;
    auto at = [&](int r, int cc) -> int32_t & { return m->delta[r * 60 + cc]; };
    at(10, 45) = 600; at(10, 44) = 300; at(10, 46) = 40; at(9, 45) = at(11, 45) = 200;
    at(9, 44) = at(11, 44) = at(9, 46) = at(11, 46) = 30;
    at(10, 47) = 25;                      // no more than the offset: not counted, and the end of the contact
    at(10, 48) = 500;
    at(12, 45) = 260;                     // 200 then 260: another finger's, not yet a peak of its own
    m->cand[0] = Matrix::Candidate{10, 45, 600, false};
    const detail::NodeBox b = detail::contactNodes(*m, 1, 0, 1);
    CHECK(b.r0 == 9 && b.r1 == 11 && b.c0 == 44 && b.c1 == 46);
    const int64_t wx[3] = {275 + 5 + 5, 575 + 175 + 175, 15 + 5 + 5}, wy[3] = {175 + 5 + 5, 275 + 575 + 15, 175 + 5 + 5};
    int64_t sx = 0, sy = 0, w = 0;
    for (int k = 0; k < 3; ++k) {
      CHECK(m->colWeight[44 + k] == wx[k] && m->rowWeight[9 + k] == wy[k]);
      sx += wx[k] * c.columnMap[44 + k] * 10;
      sy += wy[k] * c.rowMap[9 + k] * 10;
      w += wx[k];
    }
    CHECK(axisPosition(m->colWeight, b.c0, b.c1, 60, [&](int32_t i) { return int64_t(c.columnMap[i]) * 10; }) == (2 * sx + w) / (2 * w));
    CHECK(axisPosition(m->rowWeight, b.r0, b.r1, 40, [&](int32_t i) { return int64_t(c.rowMap[i]) * 10; }) == (2 * sy + w) / (2 * w));
    // Two peaks two nodes apart: the node between them is nobody's.
    m->cand[1] = Matrix::Candidate{10, 47, 500, false};
    at(10, 46) = 300; at(10, 47) = 500;
    const detail::NodeBox two = detail::contactNodes(*m, 2, 0, 2);
    CHECK(two.c0 == 44 && two.c1 == 45);
    // Nothing above the offset: the peak's own electrode.
    at(10, 45) = 20;
    const detail::NodeBox none = detail::contactNodes(*m, 1, 0, 3);
    CHECK(axisPosition(m->colWeight, none.c0, none.c1, 60, [&](int32_t i) { return int64_t(c.columnMap[i]) * 10; }) == c.columnMap[45] * 10);
  }
  // At the border: a finger whose half is off the glass counts up to its mirror image; two nodes always do; the other border alike.
  {
    const int32_t low[6] = {500, 600, 500, 300, 100, 20};   // centred on node 1: 0, 1, 2 and no more
    int32_t high[60] = {};
    for (int i = 0; i < 6; ++i) high[59 - i] = low[i];
    auto node = [](int32_t i) { return int64_t(i) * 1024; };
    const int64_t x = axisPosition(low, 0, 5, 60, node), y = axisPosition(high, 54, 59, 60, node);
    CHECK(x > 1024 - 110 && x < 1024 + 110 && y > 58 * 1024 - 110 && y < 58 * 1024 + 110);
    const int32_t edge[4] = {700, 300, 60, 5};
    CHECK(axisPosition(edge, 0, 3, 60, node) == (2 * 300 * 1024 + 1000) / 2000);   // off the glass's edge: the first two nodes
  }
  // Contacts through the matrix with the calibration: interior (no edge mapping), at an edge, reversed Y, and the fallback.
  auto m = std::make_unique<Matrix>();
  auto learn = [&](MatrixConfig cfg) {
    matrixReset(*m, cfg);
    for (uint16_t no = 0; no < kProbeFrames + kRefFrames; ++no) {
      const std::vector<uint8_t> p = packet(1, no, nullptr);
      matrixFeed(*m, p.data(), uint32_t(p.size()));
    }
  };
  auto touch = [&](uint32_t r0, uint32_t c0) {
    ChipModel model;
    model.counter = 200;
    model.produce(1, [r0, c0](uint32_t r, uint32_t cc) { return blobAt(r, cc, r0, c0); });
    std::vector<uint8_t> p(model.payload);
    for (uint32_t i = 0; i < model.payload; ++i) p[i] = model.get(model.eventBuf() + 256 + i);
    return matrixFeed(*m, p.data(), uint32_t(p.size())) == Feed::decoded && m->touching;
  };
  const int32_t sides[3] = {3 * 275, 2 * 275 + 575, 3 * 275};   // column (or row) weights of the 3 x 3 blob
  MatrixConfig cfg;
  cfg.cal = &c;
  learn(cfg);
  CHECK(m->calibrated);
  CHECK(touch(10, 45));
  int32_t ex = weighted(c.columnMap, sides, 44) / 10, ey = weighted(c.rowMap, sides, 9) / 10;
  CHECK(m->x >= ex - 1 && m->x <= ex + 1 && m->y >= ey - 1 && m->y <= ey + 1);
  const int32_t linearX = int32_t((45 * 1024 + 512) * 3200ll / (60 * 1024)), linearY = int32_t((10 * 1024 + 512) * 2136ll / (40 * 1024));
  CHECK(ex != linearX && ey != linearY);   // the non-uniform maps move the contact off the linear node centre
  // Row 20, column 0: X inside the edge band (stretched toward 0), Y interior. The blob's columns 0 and 1 weigh 1125 and 825.
  CHECK(touch(20, 0));
  const int32_t rawX = int32_t((2 * (1125ll * c.columnMap[0] * 10 + 825ll * c.columnMap[1] * 10) + 1950) / (2 * 1950));
  CHECK(rawX < 600 && m->x >= mapEdgeAxis(rawX, 32000, false, c) / 10 - 1 && m->x <= mapEdgeAxis(rawX, 32000, false, c) / 10 + 1);
  CHECK(m->x < rawX / 10);
  // Reversed Y (CSOT): rowMaximum - 1 - y, in tenths of a pixel.
  cfg.flipY = true;
  learn(cfg);
  CHECK(touch(10, 45));
  const int32_t fy = (21360 - 1 - weighted(c.rowMap, sides, 9)) / 10;
  CHECK(m->y >= fy - 1 && m->y <= fy + 1 && m->x >= ex - 1 && m->x <= ex + 1);
  // An invalid calibration: the linear map, as without one.
  Calibration broken = c;
  broken.rowMap[3] = 0;
  cfg.cal = &broken;
  cfg.flipY = false;
  learn(cfg);
  CHECK(!m->calibrated && touch(10, 45) && m->x >= linearX - 2 && m->x <= linearX + 2 && m->y >= linearY - 2 && m->y <= linearY + 2);
#ifdef PIANO_TOUCH_UNIT_HEADER
  if (kUnitCalibrationPresent) {
    // The unit's file: valid, a piano panel, 40..70 px electrode pitch, a centred contact inside the panel. Nothing printed.
    const Calibration &u = kUnitCalibration;
    bool pitch = true;
    for (int i = 1; i < 40; ++i) pitch = pitch && u.rowMap[i] - u.rowMap[i - 1] >= 40 && u.rowMap[i] - u.rowMap[i - 1] <= 70;
    for (int i = 1; i < 60; ++i) pitch = pitch && u.columnMap[i] - u.columnMap[i - 1] >= 40 && u.columnMap[i] - u.columnMap[i - 1] <= 70;
    CHECK(calibrationValid(u) && (u.projectVendorId == kVendorBoe || u.projectVendorId == kVendorCsot) && pitch);
    cfg.cal = &u;
    learn(cfg);
    CHECK(m->calibrated && touch(20, 30) && m->x > 1200 && m->x < 2000 && m->y > 700 && m->y < 1400);
    std::printf("  unit calibration: valid, panel %s, a centred contact lands mid-panel\n", u.projectVendorId == kVendorBoe ? "BOE" : "CSOT");
  }
#endif
}

void testOrientation()
{
  const Calibration boe = synthetic();
  Calibration csot = boe, invert = boe, noInvert = boe, unknown = boe, broken = boe;
  csot.projectVendorId = kVendorCsot;
  invert.invertY = 1;
  noInvert.invertY = 0;
  unknown.projectVendorId = -1;
  broken.edgeBase = 0;
  constexpr uint32_t kAuto = 4;
  Orientation o = chooseOrientation(kPanelBoe, nullptr, kAuto);
  CHECK(!o.flipX && o.flipY && o.panel == kPanelBoe && !o.mismatch && std::strcmp(o.why, "BOE panel: Y reversed") == 0);
  o = chooseOrientation(kPanelCsot, nullptr, kAuto);
  CHECK(!o.flipX && o.flipY && o.panel == kPanelCsot && std::strcmp(o.why, "CSOT panel: Y reversed") == 0);
  o = chooseOrientation(kPanelBoe, &boe, kAuto);
  CHECK(o.flipY && !o.mismatch && o.calibrationPanel == kPanelBoe);
  o = chooseOrientation(kPanelBoe, &csot, kAuto);   // they disagree: the calibration decides the orientation
  CHECK(o.mismatch && o.panel == kPanelCsot && o.flipY);
  o = chooseOrientation(kPanelCsot, &boe, kAuto);
  CHECK(o.mismatch && o.panel == kPanelBoe && o.flipY);
  o = chooseOrientation(kPanelUnknown, &boe, kAuto);
  CHECK(!o.mismatch && o.panel == kPanelBoe && o.flipY);
  o = chooseOrientation(kPanelUnknown, nullptr, kAuto);   // nothing known: CSOT, Y reversed
  CHECK(o.panel == kPanelCsot && o.flipY);
  o = chooseOrientation(kPanelBoe, &invert, kAuto);
  CHECK(o.flipY && !o.flipX && std::strcmp(o.why, "the calibration's invert_y") == 0);
  o = chooseOrientation(kPanelBoe, &noInvert, kAuto);     // explicit "invert_y": false in calibration still overrides to false
  CHECK(!o.flipY && !o.flipX && std::strcmp(o.why, "the calibration's invert_y") == 0);
  o = chooseOrientation(kPanelCsot, &unknown, kAuto);
  CHECK(!o.mismatch && o.panel == kPanelCsot && o.flipY);
  o = chooseOrientation(kPanelBoe, &broken, kAuto);   // an invalid calibration counts as none
  CHECK(o.calibrationPanel == kPanelUnknown && o.flipY);
  // This unit's Y from the build (PIANO_TOUCH_INVERT_Y): before the calibration's invert_y and the panel, after piano-touch-flip.
  o = chooseOrientation(kPanelBoe, &noInvert, kAuto, 1);
  CHECK(o.flipY && !o.flipX && std::strstr(o.why, "PIANO_TOUCH_INVERT_Y=1"));
  o = chooseOrientation(kPanelBoe, &boe, kAuto, 0);
  CHECK(!o.flipY && !o.flipX && std::strstr(o.why, "PIANO_TOUCH_INVERT_Y=0"));
  o = chooseOrientation(kPanelUnknown, nullptr, kAuto, 1);   // without a calibration too
  CHECK(o.flipY);
  o = chooseOrientation(kPanelCsot, &invert, kAuto, 0);      // before the file's invert_y and the CSOT default
  CHECK(!o.flipY);
  o = chooseOrientation(kPanelBoe, &boe, 0, 1);              // an explicit piano-touch-flip=0 still wins
  CHECK(!o.flipY && !o.flipX);
  o = chooseOrientation(kPanelBoe, &noInvert, 2, 0);         // and piano-touch-flip=2
  CHECK(o.flipY);
  o = chooseOrientation(kPanelBoe, &boe, kAuto, -1);         // no override: panel default (Y reversed)
  CHECK(o.flipY);
#ifdef PIANO_TOUCH_UNIT_HEADER
  CHECK(kUnitInvertYOverride >= -1 && kUnitInvertYOverride <= 1);
#endif
  for (uint32_t f = 0; f < 4; ++f) {
    o = chooseOrientation(kPanelBoe, &csot, f);
    CHECK(o.flipX == bool(f & 1) && o.flipY == bool(f & 2));
  }
}

// ------------------------------------------------------------------------------------------------------------- the rotation latch
// piano-touch-rotate=1 (TouchRotation.h, sensors.md 5a.3): a request takes effect at the next touch-down only (pat_latch with a
// touch-down), never a rotation that is not one of the four (the mapping itself: tests/touch_native_host.cpp testRotation).
void testRotationLatch()
{
  PatRotation r;
  pat_init(&r);
  CHECK(pat_request(&r, 90) && pat_latch(&r, 0) == 0 && pat_latch(&r, 1) == 90 && !pat_request(&r, 91) && pat_latch(&r, 1) == 90);
}

// ---------------------------------------------------------------------------------------------------------- contacts and touches
// Synthetic scenes: contacts as Gaussian blobs at panel positions (pixels; the linear map, node centres at (i + 1/2) / n of the
// panel) on the model's baseline and its +-4 noise, made straight into a THP packet (the ChipModel's layout and checksum).
struct Spot {
  double x, y, amp = 600, sigma = 0.8;   // panel pixels; the peak's delta; the spread in nodes
};
constexpr double kNodeW = double(kPanelW) / 60, kNodeH = double(kPanelH) / 40;
static std::vector<uint8_t> scenePacket(uint16_t counter, const std::vector<Spot> &spots, uint8_t type = 1)
{
  constexpr uint32_t payload = 5192;
  std::vector<uint8_t> p(payload, 0);
  p[0] = 0xa5;
  put16(&p[2], counter);
  p[24] = 2;
  put16(&p[28], counter);
  p[48] = 60;
  p[49] = 40;
  p[56] = type;
  for (uint32_t r = 0; r < 40; ++r)
    for (uint32_t c = 0; c < 60; ++c) {
      double v = 0;
      for (const Spot &s : spots) {
        const double dx = ((c + 0.5) * kNodeW - s.x) / kNodeW, dy = ((r + 0.5) * kNodeH - s.y) / kNodeH;
        v += s.amp * std::exp(-(dx * dx + dy * dy) / (2 * s.sigma * s.sigma));
      }
      put16(&p[64 + (r * 60 + c) * 2], uint16_t(1000 + int((r * 7 + c * 13 + counter * 5) % 9) - 4 + int(v)));
    }
  const uint32_t words = (payload - 20) / 4;
  uint32_t sum = 0;
  for (uint32_t i = 0; i < words * 2; ++i) sum += le16(&p[20 + i * 2]);
  const uint16_t check = uint16_t(~sum + 1);
  put16(&p[4], check);
  put32(&p[8], words);
  put16(&p[12], uint16_t(~check));
  put32(&p[16], ~words);
  return p;
}
static Spot finger(double x, double y, double amp = 600) { return Spot{x, y, amp, 0.8}; }
static Spot palmSpot(double x, double y) { return Spot{x, y, 500, 3.0}; }
static double nodeX(double c) { return (c + 0.5) * kNodeW; }
static double nodeY(double r) { return (r + 0.5) * kNodeH; }

// The frame loop's portable half on synthetic frames: matrix, tracker, the rotation, the native touch screen's router, as
// PianoTouch::frame/touches run them, a frame every 8 ms. Every report the router makes is kept (and the frame it came in), its notes too.
struct Pipeline {
  ContactStall stall;
  std::unique_ptr<Matrix> m = std::make_unique<Matrix>();
  Tracker tr;
  NativeRouter nat;
  uint16_t counter = 0;
  uint64_t now = 100000;
  uint32_t rotation = 0, frame = 0;
  bool accepting = true;   // touchAccepting(): fPower.reporting() && !inputQuiescing()
  struct Sent {
    std::vector<uint8_t> report;
    uint32_t frame;
    uint64_t ms;
  };
  std::vector<Sent> sent;
  std::vector<NativeNote> notes;
  std::vector<TrackNote> trackNotes;
  explicit Pipeline(TrackConfig tc = TrackConfig(), MatrixConfig mc = MatrixConfig())
  {
    matrixReset(*m, mc);
    trackerReset(tr, tc);
    nativeReset(nat, false);
    for (unsigned n = 0; n < kProbeFrames + kRefFrames; ++n) {
      const std::vector<uint8_t> p = scenePacket(counter++, {});
      matrixFeed(*m, p.data(), uint32_t(p.size()));
    }
  }
  void take(const NativeOut &o)
  {
    for (unsigned i = 0; i < o.count; ++i) sent.push_back(Sent{std::vector<uint8_t>(o.report[i], o.report[i] + kScreenReportBytes), frame, now});
    for (unsigned i = 0; i < o.noteCount; ++i) notes.push_back(o.notes[i]);
  }
  void update(const MatrixPoint *points, unsigned count)
  {
    if (!accepting) return;   // frame(): a decoded frame while touch is not accepted goes no further than the reference
    stall.decoded(now, count);
    trackerUpdate(tr, points, count, now);
    route(now);
  }
  void route(uint64_t)
  {
    for (unsigned i = 0; i < tr.noteCount; ++i) trackNotes.push_back(tr.notes[i]);
    NativeOut o;
    nativeFrame(nat, tr, rotation, accepting, o);
    take(o);
    CHECK(nativeBalanced(nat));   // nativeCheck("frame")
  }
  void step(const std::vector<Spot> &spots, uint64_t dtMs = 8)
  {
    now += dtMs;
    ++frame;
    const std::vector<uint8_t> p = scenePacket(counter++, spots);
    CHECK(matrixFeed(*m, p.data(), uint32_t(p.size())) == Feed::decoded);
    update(m->points, m->pointCount);
  }
  void hold(const std::vector<Spot> &spots, unsigned frames)
  {
    for (unsigned i = 0; i < frames; ++i) step(spots);
  }
  void none(unsigned frames = 6) { hold({}, frames); }
  // lost(): every contact ends, every live touch cancelled
  void lose()
  {
    trackerCancel(tr);
    NativeOut o;
    nativeCancel(nat, o);
    take(o);
    CHECK(nativeBalanced(nat));   // nativeCheck("cancel")
  }
  unsigned noted(NativeNoteKind k) const
  {
    unsigned n = 0;
    for (const NativeNote &x : notes) n += x.kind == k;
    return n;
  }
  // a slot with its tip down in a report
  static bool touching(const std::vector<uint8_t> &r)
  {
    for (unsigned s = 0; s < kScreenSlots; ++s)
      if (r[1 + kScreenSlotBytes * s] & kSlotTip && !(r[1 + kScreenSlotBytes * s] & kSlotUntouch)) return true;
    return false;
  }
  // nothing touching and the last report releases everything, by the end
  bool clean() const { return nativeIdle(nat) && (sent.empty() || !touching(sent.back().report)); }
};
static bool near(double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; }
// Positions: the centroid lands within about 6 px (0.45 mm) of a Gaussian's centre (tests/touch_press_host.cpp has them in mm).
constexpr double kPx = 12;

// The matrix's points: two fingers apart are two points, a ridge with no dip one, a palm one large blob with its peaks counted, a
// weak peak kept (below the threshold, above the low level) but not strong; the single contact unchanged among them.
static void testPoints()
{
  Pipeline p;
  Matrix &m = *p.m;
  auto feed = [&](const std::vector<Spot> &spots) {
    const std::vector<uint8_t> pk = scenePacket(p.counter++, spots);
    return matrixFeed(m, pk.data(), uint32_t(pk.size())) == Feed::decoded;
  };
  CHECK(feed({finger(nodeX(20), nodeY(10)), finger(nodeX(40), nodeY(25), 700)}));
  CHECK(m.pointCount == 2 && m.points[0].strong && m.points[1].strong && m.peaks == 2);
  CHECK(m.points[0].peak > m.points[1].peak && near(m.points[0].x, nodeX(40), 3) && near(m.points[0].y, nodeY(25), 3));
  CHECK(m.points[0].area >= 5 && m.points[0].area <= 16 && m.points[0].blobPeaks == 1 && m.touching);
  CHECK(near(m.x, nodeX(40), 3));   // the single contact: the strongest
  // Two fingers three nodes apart (fingertips side by side): still two, neither pulled toward the other.
  CHECK(feed({finger(nodeX(20), nodeY(20)), finger(nodeX(23), nodeY(20))}) && m.pointCount == 2);
  for (uint32_t i = 0; i < m.pointCount; ++i)
    CHECK(near(m.points[i].x, nodeX(20), kPx) || near(m.points[i].x, nodeX(23), kPx));
  // A finger resting exactly between two electrodes (its peak node flickers between them with the noise): one position, steady.
  {
    int32_t lo = INT32_MAX, hi = INT32_MIN, ylo = INT32_MAX, yhi = INT32_MIN;
    for (int k = 0; k < 40; ++k) {
      CHECK(feed({finger(nodeX(29.5), nodeY(19.5))}) && m.pointCount == 1);
      lo = std::min(lo, m.points[0].x);
      hi = std::max(hi, m.points[0].x);
      ylo = std::min(ylo, m.points[0].y);
      yhi = std::max(yhi, m.points[0].y);
    }
    CHECK(hi - lo <= 3 && yhi - ylo <= 3 && near(lo, nodeX(29.5), kPx) && near(ylo, nodeY(19.5), kPx));
  }
  // Across a sweep: the position follows the finger monotonically, within the tolerance everywhere.
  {
    int32_t last = -1;
    bool monotonic = true, close = true;
    for (double x = nodeX(20); x <= nodeX(24); x += 2) {
      CHECK(feed({finger(x, nodeY(10.3))}) && m.pointCount == 1);
      monotonic = monotonic && m.points[0].x >= last - 2;
      close = close && near(m.points[0].x, x, kPx);
      last = m.points[0].x;
    }
    CHECK(monotonic && close);
  }
  // A ridge: two maxima two nodes apart with the node between almost as high: one contact (merged).
  const uint32_t mergedBefore = m.merged;
  CHECK(feed({Spot{nodeX(30), nodeY(20), 500, 0.6}, Spot{nodeX(31), nodeY(20), 260, 0.6}, Spot{nodeX(32), nodeY(20), 520, 0.6}}));
  CHECK(m.pointCount == 1 && m.merged == mergedBefore + 1);
  // A palm: one blob of many nodes; a hand's ridges (three bumps on it) count as its peaks.
  CHECK(feed({palmSpot(nodeX(15), nodeY(20))}) && m.pointCount >= 1 && m.points[0].area >= 48);
  CHECK(feed({palmSpot(nodeX(15), nodeY(20)), Spot{nodeX(11), nodeY(17), 250, 0.7}, Spot{nodeX(19), nodeY(17), 250, 0.7},
              Spot{nodeX(15), nodeY(25), 250, 0.7}}));
  CHECK(m.pointCount >= 1 && m.points[0].blobPeaks >= 3 && m.pointCount <= kBlobPoints);
  // A weak peak (above 60 % of the threshold, below it): a point, not strong, and no single contact.
  CHECK(feed({finger(nodeX(30), nodeY(30), 150)}) && m.pointCount == 1 && !m.points[0].strong && !m.touching && m.peaks == 0);
  CHECK(feed({finger(nodeX(30), nodeY(30), 90)}) && m.pointCount == 0);
  // A palm's peaks cannot crowd out a finger: kBlobPoints a blob at most, the finger still listed.
  std::vector<Spot> crowd = {palmSpot(nodeX(15), nodeY(20)), finger(nodeX(50), nodeY(10), 300)};
  for (int k = 0; k < 12; ++k) crowd.push_back(Spot{nodeX(10 + (k % 4) * 3), nodeY(15 + (k / 4) * 4), 300, 0.6});
  CHECK(feed(crowd));
  bool fingerListed = false;
  for (uint32_t i = 0; i < m.pointCount; ++i) fingerListed = fingerListed || (near(m.points[i].x, nodeX(50), kPx) && m.points[i].area < 30);
  CHECK(fingerListed && m.pointCount <= 1 + kBlobPoints);
}

// The tracker alone: stable IDs while fingers move and pass each other, a dropout under `hold` frames kept, the hysteresis, the
// first-frame confirmation of a strong peak, palms (by size, by peaks, a finger that flattens, the remnant of a lifting palm).
static void testTracker()
{
  {   // The matrix can yield twice as many points as the tracker has slots.
    Tracker tr;
    TrackConfig cfg;
    trackerReset(tr, cfg);
    MatrixPoint points[kMaxPoints] = {};
    for (unsigned i = 0; i < kMaxPoints; ++i) {
      points[i].x = int32_t(100 + 190 * i);
      points[i].y = 500;
      points[i].peak = 600;
      points[i].area = 1;
      points[i].strong = true;
    }
    for (unsigned t = 0; t < cfg.confirm; ++t) trackerUpdate(tr, points, kMaxPoints, 8 * t);
    CHECK(trackerActive(tr, true) == kMaxTracks && tr.noSlot >= kMaxPoints - kMaxTracks);
    uint8_t ids[kMaxTracks] = {};
    for (unsigned i = 0; i < kMaxTracks; ++i) ids[i] = tr.t[i].id;
    std::reverse(points, points + kMaxPoints);
    trackerUpdate(tr, points, kMaxPoints, 32);
    for (unsigned i = 0; i < kMaxTracks; ++i) CHECK(tr.t[i].id == ids[i] && ids[i] != 0);
    trackerCancel(tr);
    CHECK(trackerLive(tr) == 0 && tr.ups == kMaxTracks);
    trackerUpdate(tr, points, kMaxPoints, 40);
    CHECK(trackerLive(tr) == kMaxTracks && tr.t[0].id != ids[0]);
  }
  {   // where a contact came down and its longest way in one frame, for a problem report (W-646): a finger that lands beside one that just
      // lifted is taken for it, and that leap is what tells
    Tracker tr;
    TrackConfig cfg;
    trackerReset(tr, cfg);
    MatrixPoint at{};
    at.x = 1000, at.y = 800, at.peak = 600, at.area = 9, at.strong = true;
    uint64_t ms = 0;
    for (; ms < 40; ms += 8, at.x += 10) trackerUpdate(tr, &at, 1, ms);
    const Track &k = tr.t[0];
    CHECK(trackerLive(tr) == 1 && k.landX == 1000 && k.landY == 800 && k.leap == 10);
    const uint8_t id = k.id;
    at.y += 300;
    trackerUpdate(tr, &at, 1, ms);
    CHECK(k.id == id && k.landX == 1000 && k.landY == 800 && k.leap >= 300 && k.leap <= 310);
    trackerUpdate(tr, &at, 1, ms + 8);
    CHECK(k.leap >= 300 && k.rawX - k.landX == 50 && k.rawY - k.landY == 300);   // kept to the lift
    trackerCancel(tr);
    at.x = 200, at.y = 100;
    trackerUpdate(tr, &at, 1, ms + 500);
    CHECK(trackerLive(tr) == 1 && tr.t[0].landX == 200 && tr.t[0].landY == 100 && tr.t[0].leap == 0);   // a new contact starts anew
  }
  {   // two fingers crossing in X on rows 200 px apart: each keeps its ID
    Pipeline p;
    p.step({finger(800, 900), finger(2400, 1100)});
    CHECK(trackerActive(p.tr, true) == 2);
    uint8_t left = 0, right = 0;
    for (const Track &t : p.tr.t)
      if (t.state == TrackState::active) (t.x < 1600 ? left : right) = t.id;
    for (int k = 1; k <= 40; ++k) p.step({finger(800 + 40 * k, 900), finger(2400 - 40 * k, 1100)});
    bool same = true;
    for (const Track &t : p.tr.t)
      if (t.state == TrackState::active) same = same && (t.y < 1000 ? t.id == left && t.x > 2300 : t.id == right && t.x < 900);
    CHECK(same && trackerActive(p.tr, true) == 2 && p.tr.downs == 2 && p.tr.ups == 0);
  }
  {   // a dropout: two frames missing keep the ID, three end the contact
    Pipeline p;
    p.hold({finger(1000, 1000)}, 5);
    const uint8_t id = p.tr.t[0].id;
    p.none(2);
    CHECK(trackerActive(p.tr, false) == 1);
    p.hold({finger(1010, 1000)}, 3);
    CHECK(p.tr.t[0].id == id && p.tr.downs == 1 && p.tr.ups == 0);
    p.none(3);
    CHECK(trackerLive(p.tr) == 0 && p.tr.ups == 1);
    p.hold({finger(1010, 1000)}, 2);
    CHECK(p.tr.downs == 2 && p.tr.t[0].id != id);
  }
  {   // frames 200 ms apart (no edge and the old fixed fallback): the lift is seen at the first frame without the contact, not 3
    Pipeline p;
    p.step({finger(1000, 1000)}, 200);
    p.step({finger(1000, 1000)}, 200);
    p.step({}, 200);
    CHECK(trackerLive(p.tr) == 0 && p.tr.ups == 1 && p.nat.downs == 1 && p.nat.ups == 1);
  }
  {   // hysteresis: a contact fading to below the threshold continues; the same weak blob alone starts nothing
    Pipeline p;
    p.hold({finger(1500, 700)}, 3);
    for (int a = 600; a >= 140; a -= 40) p.step({finger(1500, 700, a)});
    CHECK(trackerActive(p.tr, false) == 1 && p.tr.downs == 1);
    p.none(3);
    p.hold({finger(1500, 700, 150)}, 10);
    CHECK(trackerLive(p.tr) == 0 && p.tr.downs == 1);
  }
  {   // confirmation: a strong first peak counts in its first frame, a weaker one in its second; one weak frame is nothing
    Pipeline p;
    p.step({finger(600, 600, 600)});
    CHECK(trackerActive(p.tr, false) == 1);
    p.none(3);
    p.step({finger(600, 600, 300)});
    CHECK(trackerActive(p.tr, false) == 0 && trackerLive(p.tr) == 1);
    p.step({});
    CHECK(trackerLive(p.tr) == 0 && p.tr.downs == 1);
    p.step({finger(600, 600, 300)});
    p.step({finger(600, 600, 300)});
    CHECK(trackerActive(p.tr, false) == 1 && p.tr.downs == 2);
  }
  {   // palms: a large blob never starts a contact; neither do its peaks
    Pipeline p;
    p.hold({palmSpot(1200, 1200)}, 20);
    CHECK(trackerActive(p.tr, true) == 0 && p.tr.palmPoints > 0 && p.tr.downs == 0);
    // its remnant as it lifts (a fingertip-sized blob where it was) is the palm's, for as long as it stays
    p.hold({finger(1250, 1150)}, 80);
    CHECK(trackerActive(p.tr, true) == 0 && trackerActive(p.tr, false) == 1 && p.tr.palms == 1);
    p.none(3);
    // 500 ms later the place is free again: a finger there is a finger
    p.none(70);
    p.hold({finger(1250, 1150)}, 3);
    CHECK(trackerActive(p.tr, true) == 1);
  }
  {   // a finger that flattens into a palm is a palm until it lifts; a palm away from a finger leaves the finger alone
    Pipeline p;
    p.hold({finger(1000, 1000)}, 3);
    p.hold({palmSpot(1000, 1000)}, 3);
    p.hold({finger(1000, 1000)}, 3);
    CHECK(trackerActive(p.tr, false) == 1 && trackerActive(p.tr, true) == 0 && p.tr.palms == 1);
    Pipeline q;
    q.hold({palmSpot(900, 1300), finger(2500, 500)}, 10);
    CHECK(trackerActive(q.tr, true) == 1);
  }
  {   // palm by peaks: three bumps in one blob of modest size
    TrackConfig tc;
    tc.palmNodes = 0;   // size off: the peaks alone decide
    Pipeline p(tc);
    p.hold({Spot{nodeX(20), nodeY(20), 450, 1.3}, Spot{nodeX(17), nodeY(20), 450, 1.0}, Spot{nodeX(23), nodeY(20), 450, 1.0}}, 5);
    CHECK(p.m->pointCount >= 1 && p.m->points[0].blobPeaks >= 3 && trackerActive(p.tr, true) == 0);
  }
}

// Both dark display and system sleep suspend the transport.
static void testPower()
{
  TouchPower p;
  CHECK(p.step(false, -1) == PowerStep::none && p.reporting() && p.reading());
  CHECK(p.step(false, 1) == PowerStep::none);
  CHECK(p.step(false, 0) == PowerStep::mute && p.muted() && !p.reporting() && !p.reading());
  CHECK(p.step(false, 0) == PowerStep::none && p.muted());
  CHECK(p.step(true, 0) == PowerStep::suspend && !p.reading() && !p.reporting());
  CHECK(p.step(true, 1) == PowerStep::none && !p.reading());
  CHECK(p.step(false, 0) == PowerStep::resume && p.muted());       // back into a dark display: still muted
  CHECK(p.step(false, -1) == PowerStep::unmute && p.reporting());  // not published any more: on
  CHECK(p.step(true, 1) == PowerStep::suspend && p.step(false, 1) == PowerStep::resume && p.reporting());
  CHECK(p.suspends == 2 && p.resumes == 2 && p.mutes == 1 && p.unmutes == 1);
  TouchPower q;
  q.followDisplay = false;
  CHECK(q.step(false, 0) == PowerStep::none && q.reporting() && q.step(true, 0) == PowerStep::suspend && q.step(false, 0) == PowerStep::resume &&
        q.reporting());
  CHECK(q.step(false, 1, true) == PowerStep::mute && !q.reporting());  // the M5a hold overrides the reporting policy
  CHECK(q.step(true, 1, true) == PowerStep::suspend && !q.reading());
  CHECK(q.step(false, 1) == PowerStep::resume && q.reporting());       // the panel worker released the hold
  PanelPark park;
  park.request();
  CHECK(park.state() == PanelPark::requested && park.cancelRequest());
  CHECK(!park.acknowledge() && park.state() == PanelPark::released);

  // The panel worker waits for an acknowledgement. The serving loop cancels the live touch (a drag) before acknowledging.
  Pipeline g;
  g.hold({finger(800, 1000)}, 2);
  for (int k = 1; k <= 20; ++k) g.step({finger(800 + 10 * k, 1000)});
  CHECK(g.nat.downs == 1 && !nativeIdle(g.nat));
  TouchPower panel;
  panel.followDisplay = false;
  park.request();
  const PowerStep muted = panel.step(false, 1, true);
  CHECK(muted == PowerStep::mute && powerEndsTouches(muted));
  g.lose();
  CHECK(park.acknowledge() && park.state() == PanelPark::held && !park.cancelRequest());
  CHECK(g.clean() && g.nat.cancels == 1 && g.noted(NativeNoteKind::cancel) == 1 && g.sent.size() >= 2);
  Rig spi(false);
  spi.c.eventBuf = spi.m.eventBuf();
  spi.c.payload = spi.m.payload;
  spi.m.produce(1, [](uint32_t, uint32_t) { return 0; });
  std::vector<uint8_t> bytes(kMaxFrame);
  auto readIfRunning = [&] {
    if (park.state() != PanelPark::released || !panel.reading()) return false;
    return readFrame(spi.c, bytes.data(), uint32_t(bytes.size())) == kOk;
  };
  CHECK(!readIfRunning() && spi.bb.maxLen == 0);
  CHECK(panel.step(true, 0, true) == PowerStep::suspend);
  CHECK(!readIfRunning() && spi.bb.maxLen == 0);
  park.release();
  CHECK(!readIfRunning());
  CHECK(panel.step(false, 1) == PowerStep::resume && panel.reporting());
  CHECK(readIfRunning() && spi.bb.maxLen > 0);
  CHECK(packetChecksum(bytes.data() + kTransportBytes, spi.c.payload) == 1);
  trackerReset(g.tr, TrackConfig());
  nativeReset(g.nat, false);
  g.sent.clear();
  g.hold({finger(1200, 700)}, 8);
  g.none();
  CHECK(g.nat.downs == 1 && g.nat.ups == 1 && g.nat.cancels == 0 && g.clean());
}

static void testCorruptFramesDuringContact()
{
  Pipeline g;
  g.hold({finger(800, 1000)}, 2);
  for (int k = 1; k <= 20; ++k) g.step({finger(800 + 10 * k, 1000)});
  CHECK(g.nat.downs == 1 && !nativeIdle(g.nat));
  const uint64_t lastDecoded = g.now;
  const auto corrupt = packet(1, 0, nullptr, true);
  for (uint64_t t = 10; t <= kStallMs; t += 10) {
    CHECK(matrixFeed(*g.m, corrupt.data(), uint32_t(corrupt.size())) == Feed::badChecksum);
    const StallAction action = g.stall.action(!g.clean(), lastDecoded + t);
    CHECK(action == (t < kStallMs ? StallAction::none : StallAction::cancel));
    if (action == StallAction::cancel) {
      g.now = lastDecoded + t;
      g.lose();
    }
  }
  CHECK(g.clean() && g.nat.cancels == 1 && g.nat.ups == 0 && !g.sent.empty());
  CHECK(g.stall.action(false, lastDecoded + kStallMs) == StallAction::none);
}

// W-181 through the real report path (decoded matrix frames, the tracker, the router): 2, 3, 5 and 10 fingers down at a system sleep,
// a display off and a panel park. Each touch ends once (a cancel), the last report holds no tip and no range in any of the ten slots,
// the counters balance, and frames that arrive after the transition (the fingers still there) open nothing and send nothing.
static void testRealPathTransitions()
{
  struct Case { const char *what; bool systemOff; int display; bool hold; };
  const Case cases[] = {{"system sleep", true, 1, false}, {"display off", false, 0, false}, {"panel park", false, 1, true}};
  for (unsigned n : {2u, 3u, 5u, 10u})
    for (const Case &k : cases) {
      Pipeline g;
      TouchPower power;
      std::vector<Spot> spots;
      for (unsigned i = 0; i < n; ++i) spots.push_back(finger(200 + 300 * i, 900));
      g.hold(spots, 6);
      CHECK(g.nat.downs == n && nativeOpen(g.nat) == n);
      const PowerStep step = power.step(k.systemOff, k.display, k.hold);
      CHECK(powerEndsTouches(step));
      g.lose();
      g.accepting = power.reporting();
      if (g.nat.cancels != n) std::printf("  real path, %s, %u fingers: cancels %u\n", k.what, n, g.nat.cancels);
      CHECK(!g.accepting && g.nat.cancels == n && g.nat.ups == 0 && nativeOpen(g.nat) == 0 && nativeBalanced(g.nat));
      CHECK(g.sent.size() >= 2);
      if (g.sent.size() >= 2) {
        const std::vector<uint8_t> &cancel = g.sent[g.sent.size() - 2].report, &release = g.sent.back().report;
        unsigned untouched = 0;
        for (unsigned s = 0; s < kScreenSlots; ++s) {
          const uint8_t a = cancel[1 + kScreenSlotBytes * s], b = release[1 + kScreenSlotBytes * s];
          untouched += (a & (kSlotTip | kSlotUntouch)) == (kSlotTip | kSlotUntouch);
          CHECK(!(b & (kSlotTip | kSlotInRange)));   // every slot released: no tip, no range
        }
        CHECK(untouched == n);
      }
      const size_t sent = g.sent.size();
      g.hold(spots, 4);   // the fingers still there: dropped before the tracker
      CHECK(g.sent.size() == sent && g.nat.downs == n && trackerLive(g.tr) == 0 && g.clean());
      const PowerStep again = power.step(true, k.display, k.hold);   // two transitions in a row
      if (powerEndsTouches(again)) g.lose();
      CHECK(g.sent.size() == sent && g.nat.cancels == n);
      CHECK(power.step(false, 1) != PowerStep::none && power.reporting());
      g.accepting = true;
      g.hold(spots, 4);
      g.none();
      CHECK(g.nat.downs == 2 * n && g.nat.ups == n && g.nat.cancels == n && g.clean() && nativeBalanced(g.nat));
    }
}

static void testSilentContactStall()
{
  // The first empty frame is still coasting. A stall after a decoded clear frame is the lift (an up, never a cancel), at the
  // decoded lift time, even with time-based tracker lift disabled.
  TrackConfig tc;
  tc.liftMs = 0;
  for (bool two : {false, true}) {
    Pipeline clear(tc);
    std::vector<Spot> spots{finger(800, 1000)};
    if (two) spots.push_back(finger(1200, 1000));
    clear.hold(spots, two ? 65 : 40);
    clear.none(1);
    CHECK(trackerLive(clear.tr) && clear.nat.ups == 0 && clear.m->pointCount == 0);
    clear.now += kStallMs - 1;
    CHECK(clear.stall.action(true, clear.now) == StallAction::none);
    CHECK(clear.stall.action(true, ++clear.now) == StallAction::lift);
    trackerLift(clear.tr);
    clear.route(clear.stall.lastDecodedMs);
    clear.none(1);   // the lifting slots are free from the next frame on
    CHECK(!trackerLive(clear.tr) && clear.clean());
    CHECK(clear.nat.downs == (two ? 2u : 1u) && clear.nat.ups == clear.nat.downs && clear.nat.cancels == 0);
    CHECK(clear.noted(NativeNoteKind::up) == clear.nat.downs);
  }

  // A second point on the last frame means the panel never confirmed clear glass. Silence then cancels, never lifts.
  Pipeline unclear;
  unclear.hold({finger(800, 1000)}, 4);
  unclear.none(1);
  unclear.step({finger(1500, 600, 300)});
  CHECK(trackerLive(unclear.tr) && unclear.nat.ups == 0 && unclear.m->pointCount == 1);
  unclear.now += kStallMs;
  CHECK(unclear.stall.action(true, unclear.now) == StallAction::cancel);
  unclear.lose();
  CHECK(!trackerLive(unclear.tr) && unclear.nat.cancels == 1 && unclear.nat.ups == 0 && unclear.clean());
  unclear.hold({finger(1200, 700)}, 4);
  unclear.none();
  CHECK(unclear.nat.downs == 2 && unclear.nat.ups == 1 && unclear.clean());
}

// The CPU latency hold of a read burst: taken at the first busy pass, kept through the burst and 1.5 s after, then released.
static void testBurstHold()
{
  BurstHold h;
  CHECK(h.step(1000, false) == 0 && !h.held);
  CHECK(h.step(1001, true) == 1 && h.held && h.takes == 1);
  CHECK(h.step(1009, true) == 0 && h.step(1500, false) == 0 && h.held);
  CHECK(h.step(1009 + kHoldMs - 1, false) == 0 && h.step(1009 + kHoldMs, false) == -1 && !h.held);
  CHECK(h.step(5000, false) == 0 && h.step(5001, true) == 1 && h.takes == 2);
}

void testClock()
{
  CHECK(rcgRate(0, 0, 0) == 19200000);                                  // XO, divider bypassed: the reset state
  CHECK(rcgRate(1u << 8 | 11, 0, 0) == 100000000);                     // GPLL0 600 MHz, 2 x 600 / 12
  CHECK(rcgRate(6u << 8 | 1, 0, 0) == 300000000);                      // GPLL0 even, divider 1
  CHECK(rcgRate(3u << 8, 0, 0) == 0);                                  // an unknown source
  CHECK(rcgRate(2u << 12, 1, uint32_t(~(4 - 1))) == 19200000 / 4);     // M/N 1/4 (N register ~(N - M))
  std::map<uint32_t, uint32_t> g = {{kQspiRefRcg + 4, 1u << 8 | 11}, {kSe2Divider, 1}};
  const Se2Clock c = se2Clock([&](uint32_t off) { return g.count(off) ? g[off] : 0u; });
  CHECK(c.sourceHz == 100000000 && c.seHz == 50000000);
  g[kQspiRefRcg + 0x14] = 1;
  g[kQspiRefRcg + 0x1c] = 0;   // DFS: performance level 0 is XO
  CHECK(se2Clock([&](uint32_t off) { return g.count(off) ? g[off] : 0u; }).seHz == 9600000);
  CHECK(geniDivider(19200000, 9600000) == 2 && geniDivider(19200000, 19200000) == 1 && geniDivider(100000000, 9600000) == 11);
  CHECK(geniDivider(0, 9600000) == 0 && geniDivider(19200000000u / 10, 1) == 0);
  CHECK(branchOn(0x00000001) && branchOn(0x80000002) && !branchOn(0x80000001) && branchOn(0));
  CHECK(kVoteBits == 0x013c0000u && kGpio[kMiso] == 40 && kGpio[kCs] == 43 && kGpio[kIrq] == 162 && kGpio[kLcdId] == 100);
}

// Keep the old image comparisons isolated from the production IRQ worker.
#include "n52_historical.h"
// The frame pace against a model of the NT36532E (TouchPace.h). Active (a finger, a start): a frame is ready kScan us after the
// read of the previous one ended; it raises the line (a rising edge the host's TLMM latch keeps, unless the test loses it) and
// waits; a read that starts before it is ready, or an announced frame left unread for unreadLimit us, puts the controller into its
// watchdog state (the attend1/attend2 hypotheses of 2026-11-11, kept). Idle (op mode 2, nobody touching, from idleAfter us after a
// start or the last finger; idleAfter 0: never, the model of 2026-11-11): it announces a frame only every announce us and rewrites
// its buffer by itself in between; a read it did not announce collides with that with the odds desk-diag gives (2026-11-12: about
// one in 6 in the first second of idling, after a start, one in 700 later at the 100 ms rest pace): the watchdog state. In it the
// line rises every kScan us (the tablet: ~150 edges a second), every frame a watchdog block, until a download. A finger wakes an
// idle controller: its first frame announced wake us later.
struct FeedModel {
  uint64_t scanUs = 6500, unreadLimitUs = 450000;
  uint64_t startUs = 0;   // the first frame after a download's start comes this much later than a scan (the tablet: ~850 ms)
  uint64_t idleAfterUs = 0, announceUs = 1500000, wakeUs = 30000;
  uint32_t entryOdds = 6, restOdds = 700;
  uint64_t readyAt = 6500, lastActiveUs = 0, idleSinceUs = 0;
  bool edgeOut = false, watchdog = false, idle = false;
  uint32_t collisions = 0, starvations = 0, downloads = 0, unannounced = 0, idleCollisions = 0, idleEntries = 0, announces = 0;
  uint64_t rng = 0x9e3779b97f4a7c15ull;
  // Free-running (w49-r5u6, 2026-12-06): from freeRunFromUs to freeRunUntilUs the controller scans a frame every freeRunUs and
  // announces it, whether it was read or not; the next scan rewrites the buffer, so a read still running then gets a torn frame (a
  // bad checksum). Afterwards it idles (one frame announced every announceUs).
  uint64_t freeRunUs = 0, freeRunFromUs = 0, freeRunUntilUs = 0, lastAnnounceUs = 0;
  bool freeRunDone = false, lastTorn = false;
  uint32_t torn = 0, freeRunReads = 0;
  bool freeRunning(uint64_t t) const { return freeRunUs && !watchdog && t >= freeRunFromUs && t < freeRunUntilUs; }
  bool chance(uint32_t odds)
  {
    rng = rng * 6364136223846793005ull + 1442695040888963407ull;
    return (rng >> 33) % odds == 0;
  }
  bool pending(uint64_t t) const { return !watchdog && t >= readyAt; }
  // Each step: the finger (active from its landing on), the idle entry, the edge. Returns true when the line rose.
  bool step(uint64_t t, bool finger)
  {
    if (freeRunning(t)) {
      idle = false;
      if (t < readyAt) return false;
      if (t - readyAt >= freeRunUs) readyAt = t;   // entering the free run
      lastAnnounceUs = readyAt;
      readyAt += freeRunUs;   // the next scan, read or not, on the controller's own clock
      edgeOut = true;
      return true;
    }
    if (freeRunUs && !freeRunDone && !watchdog && t >= freeRunUntilUs) {
      freeRunDone = idle = true;
      ++idleEntries;
      idleSinceUs = t;
      readyAt = t + announceUs;
      edgeOut = false;
    }
    if (finger && !watchdog) {
      if (idle) {
        idle = false;
        readyAt = t + wakeUs;
        edgeOut = false;
      }
      lastActiveUs = t;
    }
    if (!idle && !watchdog && idleAfterUs && !finger && t >= lastActiveUs + idleAfterUs) {
      idle = true;
      ++idleEntries;
      idleSinceUs = t;
      readyAt = t + announceUs;
      edgeOut = false;
    }
    if (!edgeOut && t >= readyAt) {
      edgeOut = true;
      if (idle && !watchdog) ++announces;
      return true;
    }
    return false;
  }
  // A read from t for readUs: the frame (false: a watchdog frame, or a collision that starts the watchdog).
  bool read(uint64_t t, uint64_t readUs)
  {
    lastTorn = false;
    if (freeRunning(t)) {
      ++freeRunReads;
      if (!edgeOut) ++unannounced;
      lastTorn = t + readUs > readyAt;   // the next scan began rewriting the buffer during the read
      if (lastTorn) ++torn;
      edgeOut = false;
      return true;
    }
    if (watchdog) {
      readyAt = t + readUs + scanUs;   // its next 0xfd block
      edgeOut = false;
      return false;
    }
    if (idle) {
      if (edgeOut) {   // an announced idle frame
        readyAt = t + readUs + announceUs;
        edgeOut = false;
        return true;
      }
      ++unannounced;
      if (chance(t - idleSinceUs < 1000000 ? entryOdds : restOdds)) {
        ++idleCollisions;
        ++collisions;
        watchdog = true;
        readyAt = t + readUs + scanUs;
        edgeOut = false;
        return false;
      }
      return true;   // a frame it was rewriting by itself (good or torn)
    }
    if (t < readyAt) {
      ++collisions;
      ++unannounced;
      watchdog = true;
      readyAt = t + readUs + scanUs;
      edgeOut = false;
      return false;
    }
    if (!edgeOut) ++unannounced;   // ready, its edge not out yet in this step: a read on the line's level (the model's line)
    readyAt = t + readUs + scanUs;
    edgeOut = false;
    return true;
  }
  void check(uint64_t t)
  {
    if (freeRunning(t)) return;
    if (!watchdog && edgeOut && t >= readyAt && t - readyAt > unreadLimitUs) {
      ++starvations;
      watchdog = true;
    }
  }
  void download(uint64_t t)
  {
    ++downloads;
    watchdog = idle = false;
    readyAt = t + 190000 + scanUs + startUs;   // ~185 ms for the download, then the first frame (startUs: the controller's start)
    lastActiveUs = t + 190000 + startUs;
    edgeOut = false;
  }
};

// The loop's rules: the pre-N52 ones (n52_historical.h readOn), the ones before 2026-11-12's announced-frame rule
// (blind: piano-touch-noedge=50, the desk-diag image, with the start's grace; noGrace: without it, the desk1 image), or the attend
// images' of 2026-11-11 (previous: the latch dropped after each idle sleep, 12 ms without an edge while busy, the idle period + 10
// ms at rest and blind after three edge-less reads, 500 ms reads with 250 ms waits with the display off).
struct LoopRules {
  bool previous = false;
  bool noGrace = false;
  uint32_t blindMs = 0;
  bool restWhileActive = false;   // w49-r5u6's busy rule: an active controller (edges within kQuietMs) did not keep the busy pace
};
const LoopRules kDefaultRules{}, kAttendRules{true}, kDeskDiagRules{false, false, kNoEdgeBusyMs}, kDesk1Rules{false, true, kNoEdgeBusyMs};
const LoopRules kW49Rules{false, false, 0, true};
struct FeedRun {
  unsigned reads = 0, frames = 0, wakeups = 0, edgeReads = 0, levelReads = 0, blindReads = 0, downloads = 0, watchdogFrames = 0;
  unsigned stalls = 0, settled = 0, quiets = 0;
  unsigned tornReads = 0, lostContacts = 0, restPassesActive = 0, lateFreeRunReads = 0, restFreeRunReads = 0, restTorn = 0;
  uint64_t secondSeenUs = 0, firstRestAfterFreeRunUs = 0, maxFreeRunWaitUs = 0;
  uint64_t firstSeenUs = 0, maxGapUs = 0, maxWaitUs = 0, learnedUs = 0, lastLiftUs = 0;
  FeedModel m;
};
struct FeedSetup {
  uint64_t durationUs = 0, mutedUntilUs = 0, fingerOn = ~0ull, fingerOff = ~0ull;
  unsigned loseEdges = 0;          // every Nth edge never reaches the latch (0: none; 1: none at all, the latch broken)
  uint64_t scanUs = 6500;
  uint64_t watchdogAt = 0;         // the controller goes to 0xfd by itself then (0: never)
  uint64_t startUs = 0;
  uint64_t idleAfterUs = 0;        // the controller idles (0: never)
  uint64_t freeRunUs = 0, freeRunFromUs = 0, freeRunUntilUs = 0;   // the controller free-running (FeedModel)
  uint64_t finger2On = ~0ull, finger2Off = ~0ull;                  // a second touch
};
static FeedRun simulateFeed(LoopRules rules, const FeedSetup &s)
{
  constexpr uint64_t kReadUs = 5100;
  FeedRun r;
  r.m.scanUs = s.scanUs;
  r.m.readyAt = s.scanUs;
  r.m.startUs = s.startUs;
  r.m.idleAfterUs = s.idleAfterUs;
  r.m.freeRunUs = s.freeRunUs;
  r.m.freeRunFromUs = s.freeRunFromUs;
  r.m.freeRunUntilUs = s.freeRunUntilUs;
  TouchPace pace = touchPace(kIdleReadMs, 0, rules.blindMs);
  WatchdogRecovery wd;
  StartGrace grace;
  // The controller is stepped every millisecond; the loop runs its passes at the times it schedules (a wake-up each).
  uint64_t t = 0, nextPass = 0, lastRead = 0;
  bool latch = false, dropLatch = false, edgePending = false, rest = false, touching = false;
  Quiet quiet;
  unsigned edgeCount = 0, wdtRun = 0, prevBlind = 0;
  // The decoder's learning (TouchMatrix.h): 16 probe frames, 32 samples; with the controller quiet, 4 and 4 (matrixSettle).
  unsigned probe = 0, samples = 0;
  bool locked = false, learned = false;
  auto relearn = [&] { probe = samples = 0; locked = learned = false; };
  while (t < s.durationUs) {
    const bool finger2 = t >= s.finger2On && t < s.finger2Off;
    const bool finger = (t >= s.fingerOn && t < s.fingerOff) || finger2;
    if (s.watchdogAt && t >= s.watchdogAt && !r.m.watchdog && r.m.downloads == 0) r.m.watchdog = true;
    if (r.m.step(t, finger)) {   // the rising edge, into TLMM's latch (unless lost)
      ++edgeCount;
      if (!s.loseEdges || (s.loseEdges > 1 && edgeCount % s.loseEdges)) latch = true;
    }
    r.m.check(t);
    if (t < nextPass) {
      t += 1000;
      continue;
    }
    ++r.wakeups;
    if (dropLatch) {   // the attend images dropped the latch after each idle sleep
      dropLatch = false;
      latch = false;
    }
    if (latch) {
      latch = false;
      edgePending = true;
      quiet.edge(t / 1000);
      grace.edge();
    }
    const bool muted = t < s.mutedUntilUs;
    const uint64_t since = t - lastRead;
    const bool level = r.m.pending(t);
    ReadOn on = ReadOn::none;
    if (rules.previous) {
      bool readNow;
      if (muted) readNow = since >= 500000;
      else if (rest) readNow = edgePending || since >= (prevBlind >= 3 ? kIdleReadMs : kIdleReadMs + 10) * 1000ull;
      else readNow = edgePending || since >= 12000;
      if (readNow) on = edgePending ? ReadOn::edge : ReadOn::blind;
    } else {
      const bool levelPending = !edgePending && since >= kNoEdgeMinMs * 1000ull && level;
      ReadCue cue{edgePending, levelPending, true, muted, rest, !rules.noGrace && grace.holds(t / 1000), since / 1000};
      on = readOn(pace, cue);
    }
    if (on != ReadOn::none) {
      if (on == ReadOn::edge) ++r.edgeReads;
      else if (on == ReadOn::level) ++r.levelReads;
      else ++r.blindReads;
      if (on != ReadOn::blind && r.m.pending(t) && t - r.m.readyAt > r.maxWaitUs) r.maxWaitUs = t - r.m.readyAt;
      if (rules.previous) prevBlind = edgePending ? 0 : prevBlind + 1;
      edgePending = false;
      if (lastRead && t - lastRead > r.maxGapUs) r.maxGapUs = t - lastRead;
      lastRead = t;
      ++r.reads;
      const bool freeRun = r.m.freeRunning(t);
      if (freeRun) {
        const uint64_t wait = t - r.m.lastAnnounceUs;
        if (wait > r.maxFreeRunWaitUs) r.maxFreeRunWaitUs = wait;
        if (wait + kReadUs > r.m.freeRunUs) ++r.lateFreeRunReads;
        if (rest) ++r.restFreeRunReads;
      }
      const bool read = r.m.read(t, kReadUs);
      const bool tornFrame = r.m.lastTorn;
      const bool frame = read && !tornFrame;
      t += kReadUs;
      if (tornFrame) {   // a bad checksum: not a frame; a contact forming or on is lost (PianoTouch::serve lost())
        ++r.tornReads;
        if (rest) ++r.restTorn;
        if (touching) ++r.lostContacts;
        touching = false;
      } else if (frame) {
        ++r.frames;
        wdtRun = 0;
        if (!learned) {
          if (!locked && ++probe >= kProbeFrames) locked = true;
          else if (locked && ++samples >= kRefFrames) learned = true;
          if (learned && !r.learnedUs) r.learnedUs = t;
        }
        const bool was = touching;
        touching = learned && finger;
        if (touching && !r.firstSeenUs) r.firstSeenUs = t;
        if (touching && finger2 && !r.secondSeenUs) r.secondSeenUs = t;
        if (was && !touching) r.lastLiftUs = t;
      } else {
        ++r.watchdogFrames;
        if (++wdtRun >= kHistoricalWatchdogRun && !muted) {
          if (rules.previous ? r.m.downloads < 3 : wd.due(t / 1000)) {
            wd.downloaded(t / 1000);
            r.m.download(t);
            t += 190000;
            lastRead = t;   // as PianoTouch::serve: the wait starts again at the download's end
            quiet.started(t / 1000);
            edgePending = latch = false;   // firmware(): the latch emptied after the download
            wdtRun = 0;
            relearn();
            ++r.downloads;
            grace.started(t / 1000);
          }
        }
      }
    }
    // The controller quiet: the reference formed from what came (matrixSettle).
    if (!rules.previous && quiet.step(t / 1000)) ++r.quiets;
    if (!rules.previous && quiet.quiet && !locked && probe >= kQuietFrames) locked = true;
    if (!rules.previous && quiet.quiet && !learned && locked && samples >= kQuietFrames) {
      learned = true;
      ++r.settled;
      if (!r.learnedUs) r.learnedUs = t;
    }
    // A contact without frames (kStallMs): taken as the lift.
    if (!rules.previous && stalled(touching, t / 1000, lastRead / 1000)) {
      ++r.stalls;
      touching = false;
      r.lastLiftUs = t;
    }
    // The next pass.
    if (muted) {   // the display off
      const uint64_t gone = t - lastRead;
      nextPass = t + (rules.previous ? 250000 : gone >= kMutedReadMs * 1000ull ? kMutedReadMs * 1000ull : kMutedReadMs * 1000ull - gone);
      continue;
    }
    const bool learning = !learned && (rules.previous || rules.blindMs || !quiet.quiet);
    const bool busy = rules.previous || rules.blindMs || rules.restWhileActive ? touching || learning || wdtRun
                                                                               : paceBusy(touching, learning, wdtRun, true, quiet);
    rest = pace.idle(t / 1000, busy);
    if (rest && r.m.freeRunning(t)) ++r.restPassesActive;
    if (rest && s.freeRunUs && t >= s.freeRunUntilUs && !r.firstRestAfterFreeRunUs) r.firstRestAfterFreeRunUs = t;
    nextPass = t + 1000;   // busy: the latch every 1 ms
    if (rest && !edgePending) {
      const uint64_t due = lastRead + pace.idleMs * 1000ull;
      if (rules.previous) {
        const uint64_t lead = prevBlind < 3 ? 2000 : 0;
        if (t + lead < due) {
          nextPass = due - lead;
          dropLatch = true;
        }
      } else if (t < due) {
        nextPass = due;
      } else if (!rules.blindMs) {
        nextPass = t + pace.idleMs * 1000ull;   // the latch looked at again in one idle period
      }
    }
  }
  return r;
}

static void testPace()
{
  // The decision itself (readOn): an announced frame (an edge, the line still high) is read at once while busy, after the idle
  // period at rest, after kMutedReadMs with the display off; nothing else is ever read unless the old rules are asked for.
  {
    const TouchPace p = touchPace(50, 0), old = touchPace(50, 0, kNoEdgeBusyMs), every = touchPace(0, 0);
    CHECK(TouchPace::clampIdle(0) == 0 && TouchPace::clampIdle(1) == kIdleReadMinMs && TouchPace::clampIdle(9999) == kIdleReadMaxMs);
    CHECK(TouchPace::clampBlind(0) == 0 && TouchPace::clampBlind(1) == kNoEdgeMinMs && TouchPace::clampBlind(999) == kNoEdgeOldMs);
    CHECK(p.blindMs == 0 && old.blindMs == kNoEdgeBusyMs && kNoEdgeMinMs * 1000 > kFrameCycleUs && kMaxWaitMs == 200);
    auto cue = [](bool edge, bool level, bool muted, bool rest, uint64_t since, bool latch = true, bool grace = false) {
      return ReadCue{edge, level, latch, muted, rest, grace, since};
    };
    CHECK(readOn(p, cue(true, false, false, false, 0)) == ReadOn::edge);
    CHECK(readOn(p, cue(false, true, false, false, 30)) == ReadOn::level);
    CHECK(readOn(p, cue(false, false, false, false, 100000)) == ReadOn::none);   // busy: never by a timer
    CHECK(readOn(p, cue(true, false, false, true, 49)) == ReadOn::none && readOn(p, cue(true, false, false, true, 50)) == ReadOn::edge);
    CHECK(readOn(p, cue(false, false, false, true, 100000)) == ReadOn::none);    // at rest: an idling controller is not read
    CHECK(readOn(p, cue(true, false, true, false, 199)) == ReadOn::none && readOn(p, cue(true, false, true, false, 200)) == ReadOn::edge);
    auto dark = cue(true, false, true, false, 999);
    dark.mutedMs = 1000;
    CHECK(readOn(p, dark) == ReadOn::none);
    ++dark.sinceMs;
    CHECK(readOn(p, dark) == ReadOn::edge);
    dark.muted = false;
    dark.sinceMs = 0;
    CHECK(readOn(p, dark) == ReadOn::edge);
    CHECK(readOn(p, cue(false, false, true, false, 100000)) == ReadOn::none);    // the display off: nor then
    CHECK(readOn(every, cue(true, false, false, false, 0)) == ReadOn::edge && readOn(every, cue(false, false, false, false, 9999)) == ReadOn::none);
    // Without a latch every read is blind, every kNoEdgeOldMs (the level-1 loop).
    CHECK(readOn(p, cue(false, false, false, false, 199, false)) == ReadOn::none && readOn(p, cue(false, false, false, false, 200, false)) == ReadOn::blind);
    // The old rules (piano-touch-noedge=50): busy 50 ms, at rest the idle period + 50, the display off 200; never in the start's grace.
    CHECK(readOn(old, cue(false, false, false, false, 49)) == ReadOn::none && readOn(old, cue(false, false, false, false, 50)) == ReadOn::blind);
    CHECK(readOn(old, cue(false, false, false, true, 99)) == ReadOn::none && readOn(old, cue(false, false, false, true, 100)) == ReadOn::blind);
    CHECK(readOn(old, cue(false, false, true, false, 200)) == ReadOn::blind && readOn(old, cue(false, false, false, false, 50, true, true)) == ReadOn::none);
    CHECK(stalled(true, 1250, 1000) && !stalled(true, 1249, 1000) && !stalled(false, 9999, 0) && !stalled(true, 10, 20));
    // Quiet: no edge for kQuietMs; the single frames an idling controller announces keep it quiet, a burst of kActiveEdges ends it.
    Quiet q;
    CHECK(!q.step(399) && q.step(400) && q.quiet && q.quiets == 1 && !q.step(5000));
    CHECK(!q.edge(6000) && !q.edge(7500) && !q.edge(9000) && q.quiet);   // an idling controller's frames, 1.5 s apart
    CHECK(!q.edge(9010) && q.edge(9020) && !q.quiet && !q.edge(9030));    // a burst: active
    CHECK(!q.step(9429) && q.step(9430) && q.quiets == 2);
    q.started(20000);
    CHECK(!q.quiet && !q.step(20399) && q.step(20400));
    CHECK(std::string(readOnName(ReadOn::blind)) == "without either" && std::string(readOnName(ReadOn::edge)) == "on an edge");
  }
  // 1. The 2026-11-11 runs, reproduced by the attend images' rules on the model without idling: the display off for 70 s at boot
  //    starves the controller (attend1); no edges at all while a finger is down makes the 12 ms reads collide with the scan
  //    (attend2: 0xfd at once, three downloads, given up). The pre-N52 rules keep it out of both.
  {
    const FeedSetup boot{80000000, 70000000};
    const FeedRun prev = simulateFeed(kAttendRules, boot), now = simulateFeed(kDefaultRules, boot);
    std::printf("feed: display off 70 s at boot: attend rules %u watchdogs (max %llu ms unread), pre-N52 %u (an announced frame waits "
                "at most %llu ms)\n", prev.m.starvations + prev.m.collisions, (unsigned long long)(prev.maxGapUs / 1000),
                now.m.starvations + now.m.collisions, (unsigned long long)(now.maxWaitUs / 1000));
    CHECK(prev.m.starvations >= 1);
    CHECK(now.m.starvations == 0 && now.m.collisions == 0 && now.downloads == 0 && now.maxWaitUs <= kMaxWaitMs * 1000ull + 1000);
    CHECK(now.blindReads == 0);
  }
  {
    FeedSetup noEdges{30000000, 0, 10000000, 20000000, 1, 7500};   // no edges, a 12.6 ms cycle
    const FeedRun prev = simulateFeed(kAttendRules, noEdges), now = simulateFeed(kDefaultRules, noEdges);
    std::printf("feed: no edges, a finger for 10 s: attend rules %u collisions, %u downloads; pre-N52 %u, %u (%u reads on the line, "
                "%u without)\n", prev.m.collisions, prev.downloads, now.m.collisions, now.downloads, now.levelReads, now.blindReads);
    CHECK(prev.m.collisions >= 1 && prev.downloads >= 1);
    CHECK(now.m.collisions == 0 && now.m.starvations == 0 && now.downloads == 0 && now.frames > 300 && now.blindReads == 0);
  }
  // 2. The pre-N52 rules on the model without idling: edges always, every 3rd edge lost, none at all (then the line's level);
  //    cycles of 11.6 and 16 ms; with and without a finger; the display off at boot. Never a watchdog, never a read without an
  //    announced frame, an announced frame read within kMaxWaitMs.
  for (unsigned lose : {0u, 3u, 1u})
    for (uint64_t scan : {6500ull, 11000ull})
      for (uint64_t muted : {0ull, 5000000ull}) {
        const FeedRun r = simulateFeed(kDefaultRules, FeedSetup{20000000, muted, 8000000, 12000000, lose, scan});
        CHECK(r.m.collisions == 0 && r.m.starvations == 0 && r.downloads == 0 && r.blindReads == 0 && r.m.unannounced <= r.levelReads);
        CHECK(r.maxWaitUs <= kMaxWaitMs * 1000ull + 1000);
      }
  // 3. desk-diag (2026-11-12): 20 minutes nobody touching; the controller idles ~0.3 s after each start (about 12 frames, then one
  //    announced every 1.5 s). The rules of that image (reads without an edge: busy 50 ms, at rest 100 ms) put it into the watchdog
  //    state ~2 s after every download and every minute or two at rest: the download loop. The pre-N52 ones read only its
  //    announced frames: no watchdog, the reference from the quiet controller's frames (matrixSettle) within seconds.
  {
    const FeedSetup desk{1200000000, 0, ~0ull, ~0ull, 0, 6500, 0, 0, 300000};
    const FeedRun old = simulateFeed(kDeskDiagRules, desk), now = simulateFeed(kDefaultRules, desk);
    std::printf("feed: 20 min at rest, the controller idling: desk-diag's rules %u downloads (%u reads without an edge, %u collisions); "
                "pre-N52 %u downloads, %u collisions, %u reads (%u without an edge), %u wake-ups, the reference after %llu ms (%u settled)\n",
                old.downloads, old.blindReads, old.m.collisions, now.downloads, now.m.collisions, now.reads, now.blindReads, now.wakeups,
                (unsigned long long)(now.learnedUs / 1000), now.settled);
    CHECK(old.downloads >= 20 && old.m.idleCollisions >= 20);
    CHECK(now.downloads == 0 && now.m.collisions == 0 && now.m.starvations == 0 && now.blindReads == 0 && now.m.unannounced == 0);
    CHECK(now.reads >= now.m.announces && now.reads <= now.m.announces + 40);   // the start's ~25, then every announced frame, nothing else
    CHECK(now.learnedUs && now.learnedUs < 10000000 && now.settled == 1 && now.quiets == 1);
    CHECK(now.wakeups <= 24 * 1200);   // a look at the latch per idle period: ~20 a second, ~0.7 reads
    // desk1's (without the start's grace) as well.
    const FeedRun desk1 = simulateFeed(kDesk1Rules, desk);
    CHECK(desk1.downloads >= 20);
  }
  // 4. A touch on the idling controller (it wakes and announces every frame): read within an idle period and its wake, ~80 frames
  //    a second under the finger, the lift seen in its frames (not a stall), then idle again; no watchdog, nothing unannounced.
  {
    uint64_t worst = 0;
    for (uint64_t phase = 0; phase < 60000; phase += 1777) {
      const uint64_t on = 20000000 + phase;
      const FeedRun r = simulateFeed(kDefaultRules, FeedSetup{on + 3000000, 0, on, on + 1000000, 0, 6500, 0, 0, 300000});
      CHECK(r.firstSeenUs && r.firstSeenUs - on <= (kIdleReadMs + 30 + 13 + 6) * 1000ull);
      CHECK(r.m.collisions == 0 && r.downloads == 0 && r.blindReads == 0 && r.stalls == 0 && r.lastLiftUs >= on + 1000000);
      if (r.firstSeenUs) worst = std::max(worst, r.firstSeenUs - on);
    }
    const FeedRun busy = simulateFeed(kDefaultRules, FeedSetup{26000000, 0, 20000000, 25000000, 0, 6500, 0, 0, 300000});
    std::printf("feed: a touch on the idling controller read at most %llu ms after it landed; a finger: %u frames in 5 s\n",
                (unsigned long long)(worst / 1000), busy.frames);
    CHECK(busy.frames >= 380 && busy.edgeReads == busy.reads);
  }
  // 5. The watchdog by itself (the controller's own): the download at once, then every 10 s while it comes back, never given up;
  //    its blocks are read as it announces them (the line rises all the time in that state).
  {
    WatchdogRecovery wd;
    CHECK(wd.due(1000));
    wd.downloaded(1000);
    CHECK(!wd.due(5000) && !wd.due(10999) && wd.due(11000));
    wd.downloaded(11000);
    CHECK(!wd.due(20000) && wd.due(21000) && wd.downloads == 2);
    const FeedRun r = simulateFeed(kDefaultRules, FeedSetup{10000000, 0, ~0ull, ~0ull, 0, 6500, 3000000});
    CHECK(r.downloads == 1 && !r.m.watchdog && r.frames > 100 && r.blindReads == 0);   // it came back after the download
    const FeedRun idling = simulateFeed(kDefaultRules, FeedSetup{60000000, 0, ~0ull, ~0ull, 0, 6500, 3000000, 0, 300000});
    CHECK(idling.downloads == 1 && !idling.m.watchdog && idling.m.collisions == 0 && idling.blindReads == 0);
  }
  // 6. desk1 (2026-11-12): after a download the controller's first frame comes ~850 ms later. Without the start's grace the old
  //    rules read 50 ms after the download without an edge, inside the start: the watchdog again, download after download; the
  //    grace and the pre-N52 rules wait for the first edge.
  {
    StartGrace g;
    CHECK(!g.holds(0));
    g.started(1000);
    CHECK(g.holds(1500) && g.holds(2999) && !g.holds(3000) && g.expired == 1);
    g.started(5000);
    CHECK(g.holds(5100) && g.edge() && !g.edge() && !g.holds(5200) && g.edges == 1 && g.starts == 2);
    const FeedSetup start{40000000, 0, ~0ull, ~0ull, 0, 6500, 3000000, 850000};
    const FeedRun old = simulateFeed(kDesk1Rules, start), grace = simulateFeed(kDeskDiagRules, start), now = simulateFeed(kDefaultRules, start);
    std::printf("feed: a start of 850 ms after each download: desk1's rules %u downloads, %u collisions (back: %s); desk-diag's %u, %u; "
                "pre-N52 %u, %u (back: %s)\n", old.downloads, old.m.collisions, old.m.watchdog ? "no" : "yes", grace.downloads,
                grace.m.collisions, now.downloads, now.m.collisions, now.m.watchdog ? "no" : "yes");
    CHECK(old.downloads >= 3 && old.m.collisions >= 2);
    CHECK(grace.downloads == 1 && grace.m.collisions == 0);
    CHECK(now.downloads == 1 && now.m.collisions == 0 && !now.m.watchdog && now.frames > 300);
    // A line that never rises after the start: the old rules read without edges again 2 s later; the pre-N52 ones wait.
    const FeedRun dead = simulateFeed(kDeskDiagRules, FeedSetup{20000000, 0, ~0ull, ~0ull, 1, 6500, 3000000, 850000});
    CHECK(dead.reads > 50);
  }
}

// w49-r5u6 (2026-12-06, both pads): the controller stays active after a lift, scanning a frame every ~10 ms whether it was read or
// not. The rest pace that began kHoldMs after the lift read the latch once per idle period, mid-rewrite (~47 % bad checksums); each
// bad frame dropped a forming contact and the controller never went quiet: touch dead. The busy pace holds while the controller is
// active (n52_historical.h paceBusy): every announced frame read on time, never torn; the idle pace only kQuietMs after its last edge
// (and kHoldMs after that). A second touch during the active stretch is seen at once.
static void testActiveAfterLift()
{
  Quiet q;
  q.started(0);
  CHECK(paceBusy(false, false, false, true, q) && !paceBusy(false, false, false, false, q));   // active; no latch: as before
  CHECK(q.step(400) && !paceBusy(false, false, false, true, q) && paceBusy(true, false, false, true, q) && paceBusy(false, false, true, true, q));
  constexpr uint64_t kOn = 2000000, kOff = 2500000, kRunUntil = 8000000, kTap = 5000000, kScan = 9700;   // ~103 Hz
  FeedSetup s{12000000, 0, kOn, kOff};
  s.freeRunUs = kScan;
  s.freeRunFromUs = kOff;
  s.freeRunUntilUs = kRunUntil;
  s.finger2On = kTap;
  s.finger2Off = kTap + 500000;
  const FeedRun before = simulateFeed(kW49Rules, s), now = simulateFeed(kDefaultRules, s);
  std::printf("feed: active %llu s after a lift (a scan every %.1f ms): w49's rules %u of %u reads torn, %u contacts lost, %u rest passes "
              "while active (%u of %u rest-paced reads torn), the tap %s; busy until quiet: %u torn, max wait %llu us, the tap seen after %llu ms, idle pace %llu ms after "
              "the last scan\n", (unsigned long long)((kRunUntil - kOff) / 1000000), kScan / 1000.0, before.tornReads,
              before.m.freeRunReads, before.lostContacts, before.restPassesActive, before.restTorn, before.restFreeRunReads, before.secondSeenUs ? "seen" : "never seen", now.tornReads,
              (unsigned long long)now.maxFreeRunWaitUs, (unsigned long long)((now.secondSeenUs - kTap) / 1000),
              (unsigned long long)((now.firstRestAfterFreeRunUs - now.m.lastAnnounceUs) / 1000));
  // The failure reproduced: rest-paced reads of the active controller, torn at about the tablet's rate (~47 %).
  CHECK(before.restPassesActive > 0 && before.restFreeRunReads >= 20 && before.restTorn * 3 >= before.restFreeRunReads);
  // The fix: every announced frame read before the next scan, none torn, nothing read unannounced, no rest pass while active.
  CHECK(now.m.freeRunReads > (kRunUntil - kOff) / kScan * 9 / 10 && now.tornReads == 0 && now.lateFreeRunReads == 0);
  CHECK(now.maxFreeRunWaitUs <= 2000 && now.m.unannounced == 0 && now.restPassesActive == 0 && now.lostContacts == 0);
  CHECK(now.m.collisions == 0 && now.m.starvations == 0 && now.downloads == 0 && now.blindReads == 0);
  CHECK(now.secondSeenUs && now.secondSeenUs - kTap <= 30000);
  // The idle pace again only after kQuietMs without an edge and the hold.
  CHECK(now.m.lastAnnounceUs + kScan >= kRunUntil && now.firstRestAfterFreeRunUs + 1000 >= now.m.lastAnnounceUs + (kQuietMs + kHoldMs) * 1000ull &&   // ms clocks
        now.firstRestAfterFreeRunUs <= now.m.lastAnnounceUs + (kQuietMs + kHoldMs + 20) * 1000ull);
  CHECK(now.quiets >= 1);
}

// The reference of a controller that went quiet (TouchMatrix.h matrixSettle): the type from at least kQuietFrames probe frames, then
// the median of at least kQuietFrames samples; a touch afterwards decodes as with a full reference.
static void testSettle()
{
  static ChipModel cm;
  static Matrix m;
  matrixReset(m, MatrixConfig{});
  auto frame = [&](int32_t (*extra)(uint32_t, uint32_t)) {
    cm.produce(3, extra);
    ++cm.counter;
    std::vector<uint8_t> p(cm.payload);
    for (uint32_t i = 0; i < cm.payload; ++i) p[i] = cm.get(cm.eventBuf() + 256 + i);
    return matrixFeed(m, p.data(), uint32_t(p.size()));
  };
  auto none = [](uint32_t, uint32_t) { return 0; };
  CHECK(!matrixSettle(m) && m.refType < 0);
  for (unsigned n = 0; n < 3; ++n) CHECK(frame(none) == Feed::learning);
  CHECK(!matrixSettle(m) && m.refType < 0);   // 3 probe frames: not yet
  CHECK(frame(none) == Feed::learning && !matrixSettle(m) && m.refType == 3 && !m.haveReference);
  for (unsigned n = 0; n < 3; ++n) CHECK(frame(none) == Feed::learning);
  CHECK(!matrixSettle(m) && !m.haveReference);   // 3 samples
  CHECK(frame(none) == Feed::learning && matrixSettle(m) && m.haveReference && m.refCount == kQuietFrames);
  CHECK(frame(none) == Feed::decoded && !m.touching);
  CHECK(frame([](uint32_t rr, uint32_t c) { return rr >= 19 && rr <= 21 && c >= 29 && c <= 31 ? (rr == 20 && c == 30 ? 900 : 400) : 0; }) ==
            Feed::decoded && m.touching);
  CHECK(matrixSettle(m, 0));   // with a reference: true, nothing changes
}

// The at-rest interrupt branch (PianoTouch::serve's fPin.wait, piano-touch-irq now the pre-N52) against a synthetic edge: the
// controller idles and announces a frame every 1.5 s. Delivered, the wait ends on the edge and the frame is read at once (no
// idle-period quantization; the kernel's wake adds the sub-millisecond slice the host cannot model); not delivered, the wait
// times out at the idle period with the edge latched -- that is a miss, and three in a row (fMiss) put the latch look per idle
// period back, which is where the edge is taken then, up to one idle period late (what the polled form piano-touch-irq=0 does).
static void testIrqIdleEdge()
{
  auto run = [](bool irq, bool deliver, uint64_t phase, uint64_t durationMs, uint64_t *maxLatency, uint64_t *wakes, uint64_t *reads,
                bool *fellBack) {
    const uint32_t idleMs = kIdleReadMs, periodMs = 1500;   // the quiet controller's announced frame
    uint64_t t = 0, lastRead = 0, edgeAt = 0, nextPass = 0, steadyLatency = 0;
    bool latched = false, pending = false, live = irq, proven = false;
    uint32_t missRun = 0;
    *maxLatency = *wakes = *reads = 0;
    *fellBack = false;
    while (t < durationMs) {
      if (t >= periodMs && t % periodMs == phase % periodMs) {   // announced (the first period is the loop's bring-up)
        latched = true;
        edgeAt = t;
      }
      if (t < nextPass) {
        ++t;
        continue;
      }
      ++*wakes;
      if (latched) {
        latched = false;
        pending = true;
      }
      if (pending) {
        pending = false;
        ++*reads;
        const uint64_t latency = t - edgeAt;
        if (latency > *maxLatency) *maxLatency = latency;
        if (*reads > 1) steadyLatency = latency;   // from the second frame on the interrupt wait is armed (fEdgeSeen)
        lastRead = t;
        if (irq && live) {
          missRun = deliver ? 0 : missRun + 1;   // delivered: the edge woke the wait; else it latched under a timeout
          proven = deliver && *reads > 1;
          if (missRun >= 3) {
            live = false;   // fMiss's limit: the summary line is done for
            *fellBack = true;
          }
        }
      }
      // The next wake, mirroring serve(): before the idle period's end sleep; after it the wait (interrupt) or the look (polled;
      // also until the first edge is seen, and after the fallback).
      const uint64_t due = lastRead + idleMs;
      uint64_t next;
      if (t < due) next = due;
      else if (!irq || !live || *reads == 0) next = t + idleMs;
      else {
        uint64_t nextEdge = (t / periodMs) * periodMs + phase % periodMs;   // the next announcement after t
        if (nextEdge <= t) nextEdge += periodMs;
        const uint64_t deadline = t + idleIrqGuardMs(idleMs, false, proven, false);
        next = deliver && nextEdge < deadline ? nextEdge : deadline;
      }
      nextPass = next;
      ++t;
    }
    if (irq && deliver) CHECK(steadyLatency == 0);
    if (irq && !deliver) CHECK(steadyLatency > 0 && steadyLatency <= idleMs);   // the fallback took it (checked by the caller too)
  };
  for (uint64_t phase = 1; phase < kIdleReadMs; phase += 7) {
    uint64_t irqLat = 0, irqWakes = 0, irqReads = 0, pollLat = 0, pollWakes = 0, pollReads = 0;
    bool fellBack = false;
    run(true, true, phase, 60000, &irqLat, &irqWakes, &irqReads, &fellBack);
    CHECK(!fellBack);
    run(false, false, phase, 60000, &pollLat, &pollWakes, &pollReads, &fellBack);
    CHECK(pollLat > 0 && pollLat <= kIdleReadMs);   // the polled edge waits for the next latch look, at most one idle period
    CHECK(irqReads == pollReads && irqReads >= 38);   // the same frames are read either way (~39 a minute, desk-diag's pace)
    CHECK(irqWakes < pollWakes / 6);
  }
  {   // the line live but never delivering: three latched edges under timeouts put the latch look back
    uint64_t lat = 0, wakes = 0, reads = 0;
    bool fellBack = false;
    run(true, false, 5, 300000, &lat, &wakes, &reads, &fellBack);
    CHECK(fellBack);
  }
  // Settled minute with no frames. The first edge reaches the worker without waiting for the guard, even just after arming.
  const uint32_t quiet = idleIrqGuardMs(kIdleReadMs, false, true, false);
  CHECK(quiet == 1000 && 60000 / kIdleReadMs == 1200 && 60000 / quiet == 60);
  CHECK(idleIrqGuardMs(kIdleReadMs, false, false, false) == kIdleReadMs);
  CHECK(idleIrqGuardMs(kIdleReadMs, false, true, true) == kIdleReadMs);
  CHECK(idleIrqGuardMs(kIdleReadMs, true, true, false) == 20);
  std::printf("pre-N52 settled touch timer wakes/min: %u -> %u\n", 60000 / kIdleReadMs, 60000 / quiet);
}

static void testRearmResample()
{
  auto m = std::make_unique<Matrix>();
  MatrixConfig cfg;
  matrixReset(*m, cfg);
  uint16_t no = 0;
  auto feed = [&](int32_t (*extra)(uint32_t, uint32_t)) {
    const std::vector<uint8_t> p = packet(1, no++, extra);
    return matrixFeed(*m, p.data(), uint32_t(p.size()));
  };
  for (unsigned n = 0; n < kProbeFrames + kRefFrames; ++n) CHECK(feed(nullptr) == Feed::learning);
  CHECK(m->haveReference && m->refType == 1);

  // Simulate post-cover-wake raw baseline shift (+984 peak after controller idle-baseline recalibration):
  // drift is frozen (>= threshold / 2) and TouchRearm stays blocked until kResampleFrames triggers a fresh reference.
  auto shiftedGlass = [](uint32_t r, uint32_t c) -> int32_t {
    if (r == 18 && c == 28) return 984;
    return (r >= 17 && r <= 19 && c >= 27 && c <= 29) ? 420 : 0;
  };
  TouchRearm rearm;
  rearm.quiesce();
  for (unsigned i = 0; i < TouchRearm::kResampleFrames; ++i) {
    CHECK(feed(shiftedGlass) == Feed::decoded && m->pointCount > 0);
    bool resample = false;
    CHECK(!rearm.report(m->pointCount, &resample));
    CHECK(resample == (i + 1 == TouchRearm::kResampleFrames));
    if (resample) matrixClearReference(*m);
  }
  CHECK(!m->haveReference && m->refType == 1);
  for (unsigned n = 0; n < kRefFrames; ++n) CHECK(feed(shiftedGlass) == Feed::learning);
  CHECK(m->haveReference);
  bool resample = false;
  CHECK(feed(shiftedGlass) == Feed::decoded && m->pointCount == 0);
  CHECK(!rearm.report(m->pointCount, &resample) && !rearm.waiting && !resample);
  auto shiftedPlusFinger = [](uint32_t r, uint32_t c) -> int32_t {
    const int32_t base = (r == 18 && c == 28) ? 984 : ((r >= 17 && r <= 19 && c >= 27 && c <= 29) ? 420 : 0);
    return base + blob(r, c);
  };
  CHECK(feed(shiftedPlusFinger) == Feed::decoded && m->pointCount == 1 && rearm.report(m->pointCount));
}

// The idle mode asked for again after a touch: the baseline command 3 s after the last use, the mode command 250 ms later, both once
// when the controller goes quiet; 6, 12, 24, 48 and then 60 s apart while it does not.
void testWireSleep()
{
  // The read of a frame at the two rates in use: 5447 bytes after the prefix, 2269 and 4539 us on the wire.
  CHECK(wireSleepUs(5447, 19200) == 2139 && wireSleepUs(5447, 9600) == 4409);
  // Short transfers are polled, and an unknown rate never sleeps.
  CHECK(!wireSleepUs(2, 9600) && !wireSleepUs(256, 9600) && !wireSleepUs(64, 9600) && !wireSleepUs(5447, 0));
  // Never within a wake of the end, at any length and rate (1000 is the least piano-touch-khz).
  unsigned wrong = 0;
  for (uint32_t khz : {1000u, 9600u, 19200u})
    for (uint32_t n = 1; n <= 64 * 1024; ++n) {
      const uint64_t wire = uint64_t(n) * 8000 / khz, us = wireSleepUs(n, khz);
      wrong += us && (us < kWakeUs || us + kWakeUs != wire);
    }
  CHECK(!wrong);
}

void testIdleDoze()
{
  using Send = IdleDoze::Send;
  {
    IdleDoze d;
    std::vector<std::pair<uint64_t, Send>> sent;
    for (uint64_t now = 1000; now <= 400000; now += 8) {
      const Send s = d.step(now, now > 2000, false, 2000, true);
      if (s != Send::none) sent.push_back({now, s});
    }
    const uint64_t asks[] = {5000, 11000, 23000, 47000, 95000, 155000, 215000, 275000, 335000, 395000};
    CHECK(sent.size() == 2 * std::size(asks));
    for (unsigned i = 0; i < std::size(asks) && 2 * i + 1 < sent.size(); ++i) {
      CHECK(sent[2 * i].second == Send::baseline && sent[2 * i].first >= asks[i] && sent[2 * i].first < asks[i] + 100);
      CHECK(sent[2 * i + 1].second == Send::mode && sent[2 * i + 1].first - sent[2 * i].first >= IdleDoze::kModeAfterMs &&
            sent[2 * i + 1].first - sent[2 * i].first < IdleDoze::kModeAfterMs + 16);
    }
  }
  {   // quiet: nothing more; awake again by itself (three edges): another 3 s first, at the first pace
    IdleDoze d;
    CHECK(d.step(100, false, false, 100, true) == Send::none);
    CHECK(d.step(3099, true, false, 100, true) == Send::none);
    CHECK(d.step(3100, true, false, 100, true) == Send::baseline && d.step(3349, true, false, 100, true) == Send::none);
    CHECK(d.step(3350, true, false, 100, true) == Send::mode);
    for (uint64_t now = 3400; now < 60000; now += 500) CHECK(d.step(now, true, true, 100, true) == Send::none);
    CHECK(d.step(60000, true, false, 100, true) == Send::none && d.step(62000, true, false, 100, true) == Send::none);
    CHECK(d.step(62899, true, false, 100, true) == Send::none && d.step(62900, true, false, 100, true) == Send::baseline);
    CHECK(d.tries == 1);
  }
  {   // a finger between the two commands: no mode command, and 3 s from its lift
    IdleDoze d;
    CHECK(d.step(3000, true, false, 0, true) == Send::baseline);
    CHECK(d.step(3100, false, false, 3100, true) == Send::none && d.step(3300, true, false, 3292, true) == Send::none);
    CHECK(d.step(6099, true, false, 3292, true) == Send::none && d.step(6292, true, false, 3292, true) == Send::baseline);
  }
  {   // piano-touch-baseline=0: the mode alone
    IdleDoze d;
    CHECK(d.step(3000, true, false, 0, false) == Send::mode && d.step(3300, true, false, 0, false) == Send::none);
  }
}

int main(int argc, char **argv)
{
  testParse();
  testBringUpBytes();
  testStaleIrqDrain();
  testStaleIrqBackoff();
  testStaleIrqReDoze();
  testWireSleep();
  testIdleDoze();
  testBringUpBits();
  testRealImages(argc, argv);
  testMatrix();
  testPacketBounds();
  testCalibration();
  testOrientation();
  testRotationLatch();
  testPoints();
  testTracker();
  testBurstHold();
  testPower();
  testRearmResample();
  testCorruptFramesDuringContact();
  testSilentContactStall();
  testRealPathTransitions();
  testClock();
  testPace();
  testActiveAfterLift();
  testIrqIdleEdge();
  testSettle();
  if (failures) {
    std::printf("PianoTouch host tests: %d FAILED\n", failures);
    return 1;
  }
  std::printf("PASS: PianoTouch host tests (NT36532E model over whole transfers and by hand, %d real image(s), matrix, calibration, "
              "orientation, tip, the rotation latch, points, tracker, palms, the native router, burst hold, clocks, "
              "pace, the active controller after a lift, the quiet reference, power states, the probe)\n", argc - 1);
  return 0;
}
