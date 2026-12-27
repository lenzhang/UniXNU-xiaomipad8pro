// SPDX-License-Identifier: BSD-2-Clause-Patent
// From package/PianoTouch/tests/touch_host.cpp (ChipModel, syntheticImage).
// Keep the wire model independent of the asynchronous menu driver.
#pragma once
#include <map>
#include <vector>
using namespace pianotouch;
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
