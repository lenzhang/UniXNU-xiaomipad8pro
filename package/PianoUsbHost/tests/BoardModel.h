// SPDX-License-Identifier: GPL-2.0-or-later
// The board around the USB-C port as a register model for the host tests: CoreModel.h's controller, the QMP combo PHY with its clocks and
// resets, the QUP engine and the DIO4485 behind it (from package/PianoDp/tests/dp_sm8750_host.cpp's Board), the SPMI arbiter with the PHY's
// two supplies and the eUSB2 repeater, and the orientation line. What the hardware would not survive aborts the test.
#pragma once
#include <array>
#include <cstdlib>
#include <functional>
#include <map>
#include "CoreModel.h"
#include "Dio4485.h"
#include "../../include/PianoSpmi.h"

#ifndef CHECK
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)
#endif

// PianoA830's words: the lock of GCC's vote words and the users of each bit (PianoGccBranches.h).
extern "C" {
volatile uint32_t sm8750_gcc_vote_owner;
volatile uint8_t sm8750_gcc_branch_users[32];
}

namespace boardmodel {
using namespace pianousbhost;
using pianohw::kGcc;
using dio4485::Aux;

constexpr uint64_t kSpmiCore = 0x0c400000, kSpmiCnfg = 0x0c42d000, kSpmiObsv = 0x0c440000;

struct Board {
  coremodel::Model core;
  uint64_t us = 0;

  // ---- the QUP engine and the DIO4485
  static constexpr uint32_t kOff = 1u << 31, kWrap = 0xfu << 18, kSe3 = 1u << 25, kOthers = 0x40;
  std::map<uint64_t, uint32_t> regs{
      {dio4485::kVote, kWrap | kOthers}, {dio4485::kRcg + 4, 0x400}, {dio4485::kProtocol, 0x0301},
      {tlmmCfg(kGpioMuxSda), 0x201}, {tlmmCfg(kGpioMuxScl), 0x202}};
  std::array<uint8_t, 256> mux{0xf6, 0, 0, 0, 0x98, 0x18};
  uint32_t geniIrq = 0;
  uint8_t muxIndex = 0;
  unsigned geniCommand = 0, muxStores = 0;
  bool stretched = false, rxByte = false, nack = false;
  uint64_t sbuOffAt = 0;
  std::function<bool()> gccLocked = [] { return true; };
  std::function<void()> onMuxByte;   // before each byte to the switch
  Aux sbu() const { return !(mux[4] & 0x60) ? Aux::off : (mux[5] & 0x60) ? Aux::reverse : Aux::normal; }

  // ---- the combo PHY
  bool phyGdsc = false, aux = false, comAux = false, pipe = false, ref = false, phyFails = false;
  uint32_t bcr[2] = {}, pipeMux = 2, lockAfterUs = 4000;
  std::map<uint32_t, uint32_t> qmp;
  uint64_t usb3Since = 0;      // when the USB 3 half was started; 0: it is off
  unsigned phyResets = 0;      // times a running display or USB 3 link was lost to a reset or to other pins
  unsigned phyStores = 0;
  bool phyOn() const { return phyGdsc && aux && comAux && ref && !bcr[0] && !bcr[1]; }
  bool usb3Up() const { return phyOn() && pipe && !pipeMux && usb3Since && !phyFails && us - usb3Since >= lockAfterUs; }
  bool phyReverse() { return qmp[kDpComTypec] & kTypecPortSelectVal; }
  uint32_t phyMode() { return qmp[kDpComPhyMode]; }

  // ---- SPMI: APID n is the n-th peripheral
  struct Peripheral {
    uint16_t ppid;
    std::array<uint8_t, 256> regs{};
  };
  std::array<Peripheral, 3> spmi{{{0x3c2}, {0x6c3}, {0x7fd}}};
  std::map<uint64_t, uint32_t> spmiChannel;
  Peripheral &repeater() { return spmi[2]; }
  // ---- the orientation line
  bool reverse = false;

  Board()
  {
    const auto ldo = [](Peripheral &p, unsigned mv) {
      p.regs[4] = 4;
      p.regs[8] = p.regs[0x46] = 0x80;
      p.regs[0x40] = uint8_t(mv);
      p.regs[0x41] = uint8_t(mv >> 8);
    };
    ldo(spmi[0], 880);
    ldo(spmi[1], 1200);
    repeater().regs[kRepForceEn5] = 0x23;
    repeater().regs[kRepForceVal5] = 0x95;
  }

  void sync()
  {
    core.phyClock = usb3Up();
  }
  bool in(uint64_t pa, uint64_t base, uint64_t bytes) const { return pa >= base && pa < base + bytes; }
  bool qupWord(uint64_t pa) const
  {
    using namespace dio4485;
    return pa == kVote || pa == kMasterAhb || pa == kSlaveAhb || pa == kBranch || in(pa, kRcg, 0x60) || in(pa, kQup, kQupBytes);
  }

  uint32_t rd(uint64_t pa)
  {
    using namespace pianohw;
    sync();
    if (qupWord(pa)) return qupRead(pa);
    if (in(pa, kQmp, kQmpBytes)) {
      CHECK(phyOn());   // the bus hangs on a PHY without its clocks
      const uint32_t off = uint32_t(pa - kQmp);
      const uint32_t v = off == kPcs + kPcsStatus1 ? (usb3Up() ? 0 : uint32_t(kPcsPhyStatus)) : qmp[off];
      return v * 0x01010101u;   // the register's byte in all four lanes
    }
    if (pa == kTcsrUsb3ClkRef) return ref;
    if (pa == tlmmIo(kGpioOrientation)) return reverse;
    if (in(pa, kTlmm, 0x100000)) return regs[pa];
    if (in(pa, kGcc, 0x100000)) {
      const uint32_t off = uint32_t(pa - kGcc);
      if (off == kGccUsb3PhyGdsc) return phyGdsc ? kGdscPwrOn : kGdscSwCollapse;
      if (off == kGccUsb3PhyGdsc + kGdscCfgOff) return phyGdsc ? kGdscPowerUpComplete : 0;
      if (off == kGccUsb3PhyAux) return aux ? kCbcrClkEnable : kCbcrClkOff;
      if (off == kGccUsb3PhyComAux) return comAux ? kCbcrClkEnable : kCbcrClkOff;
      if (off == pianohw::kGccUsb3PhyPipe) return pipe ? kCbcrClkEnable : kCbcrClkOff;
      if (off == pianousbhost::kGccUsb3PhyPipeMux) return pipeMux;
      if (off == kGccUsb3PhyPrimBcr) return bcr[0];
      if (off == kGccUsb3DpPhyPrimBcr) return bcr[1];
      return core.rd(pa);
    }
    if (in(pa, kSpmiCore, 0x3000)) {
      const uint32_t off = uint32_t(pa - kSpmiCore);
      if (off == 0) return 0x70020000;
      if (off == 4) return uint32_t(spmi.size());
      const uint32_t n = (off - 0x2000) / 4;
      return off >= 0x2000 && n < spmi.size() ? uint32_t(spmi[n].ppid) << 8 : 0;
    }
    if (in(pa, kSpmiCnfg, 0x1000)) return 0;   // every channel is the application processor's
    if (in(pa, kSpmiObsv, 0x8000) || in(pa, kSpmiChnl, 0x4000)) return spmiChannel[pa];
    return core.rd(pa);
  }

  void wr(uint64_t pa, uint32_t v)
  {
    using namespace pianohw;
    sync();
    if (qupWord(pa) || in(pa, kTlmm, 0x100000)) return qupWrite(pa, v);
    if (in(pa, kQmp, kQmpBytes)) return phyWrite(uint32_t(pa - kQmp), v);
    if (pa == kTcsrUsb3ClkRef) {
      ref = v & 1;
      return;
    }
    if (in(pa, kGcc, 0x100000)) {
      const uint32_t off = uint32_t(pa - kGcc);
      if (off == kGccUsb3PhyGdsc) phyGdsc = !(v & kGdscSwCollapse);
      else if (off == kGccUsb3PhyAux) aux = v & kCbcrClkEnable;
      else if (off == kGccUsb3PhyComAux) comAux = v & kCbcrClkEnable;
      else if (off == pianohw::kGccUsb3PhyPipe) pipe = v & kCbcrClkEnable;
      else if (off == pianousbhost::kGccUsb3PhyPipeMux) pipeMux = v & 3;
      else if (off == kGccUsb3PhyPrimBcr || off == kGccUsb3DpPhyPrimBcr) {
        bcr[off == kGccUsb3DpPhyPrimBcr] = v & 1;
        if (v & 1) phyReset();
      } else CHECK(!"a store to a GCC word that is not the port's");
      return;
    }
    if (in(pa, kSpmiObsv, 0x8000) || in(pa, kSpmiChnl, 0x4000)) return spmiCommand(pa, v);
    core.wr(pa, v);
  }

  void phyReset()
  {
    ++phyResets;
    usb3Since = 0;
    qmp.clear();
  }
  void phyWrite(uint32_t off, uint32_t v)
  {
    CHECK(phyOn() && v <= 0xff);
    ++phyStores;
    if ((off == kDpComTypec || off == kDpComPhyMode) && qmp.count(off) && qmp[off] != v) ++phyResets;
    if (off == kDpComResetOvrd && (v & 5)) ++phyResets;
    qmp[off] = v;
    if (off == kPcs + kPcsStart) usb3Since = (v & 3) == 3 ? (us ? us : 1) : 0;
    if (off == kPcs + kPcsPowerDown && !(v & kSwPwrdn)) usb3Since = 0;
  }

  void spmiCommand(uint64_t pa, uint32_t v)
  {
    using namespace pianospmi;
    const bool observer = in(pa, kSpmiObsv, 0x8000);
    const uint64_t base = observer ? kSpmiObsv : pianohw::kSpmiChnl, stride = observer ? 0x20 : pianohw::kSpmiChnlStride;
    const uint64_t channel = base + (pa - base) / stride * stride;
    const uint32_t off = uint32_t(pa - channel), op = v >> 27, reg = (v >> 4) & 0xff, bytes = (v & 0xf) + 1;
    spmiChannel[pa] = v;
    if (off != kCmd) return;
    auto &p = spmi.at((pa - base) / stride);
    CHECK(!(observer && op != kOpExtReadL) && reg + bytes <= 256);
    uint64_t data = uint64_t(spmiChannel[channel + kWdata1]) << 32 | spmiChannel[channel + kWdata0], out = 0;
    for (unsigned i = 0; i < bytes; ++i) {
      if (op == kOpExtWriteL) p.regs[reg + i] = uint8_t(data >> (8 * i));
      out |= uint64_t(p.regs[reg + i]) << (8 * i);
    }
    if (op == kOpExtReadL) {
      spmiChannel[channel + kRdata0] = uint32_t(out);
      spmiChannel[channel + kRdata1] = uint32_t(out >> 32);
    }
    spmiChannel[channel + kStatus] = kDone;
  }

  uint32_t qupRead(uint64_t pa)
  {
    using namespace dio4485;
    if (in(pa, kQup, kQupBytes)) CHECK((regs[kVote] & (kWrap | kSe3)) == (kWrap | kSe3));   // an unclocked engine hangs the bus
    if (pa == kMasterAhb || pa == kSlaveAhb) return (regs[kVote] & kWrap) == kWrap ? 0 : kOff;
    if (pa == kBranch) return (regs[kVote] & kSe3) ? 0 : kOff;
    if (pa == kSeStatus) return 0;
    if (pa == kMIrq) return geniIrq;
    if (pa == kRxCount) return rxByte ? 0x90000001 : 0;
    if (pa == kTxCount) return 0;
    if (pa == kIoStatus) return stretched ? 1 : 3;
    if (pa == kRxFifo) {
      CHECK(rxByte);
      rxByte = false;
      return mux[muxIndex];
    }
    return regs[pa];
  }
  void qupWrite(uint64_t pa, uint32_t v)
  {
    using namespace dio4485;
    if (in(pa, kQup, kQupBytes)) CHECK((regs[kVote] & (kWrap | kSe3)) == (kWrap | kSe3));
    if (pa == kVote) CHECK(gccLocked() && !((regs[pa] ^ v) & ~(kSe3 | kWrap)));   // the word is shared: under the lock, no other bit
    if (pa == kRcg) regs[pa] = v & ~1u;
    else if (pa == kMIrqClear) geniIrq &= ~v;
    else if (pa == kMCommand) {
      geniCommand = v >> 27;
      if (geniCommand != 7) CHECK(((v >> 9) & 0x7f) == kMuxAddress);
      if (geniCommand == 1) stretched = v & 4;
      if (geniCommand == 2) {
        CHECK(stretched && regs[kRxLen] == 1);
        stretched = false;
        rxByte = true;
        geniIrq = 1;
      }
      if (geniCommand == 7) {
        stretched = false;
        geniIrq = 1;
      }
    } else if (pa == kTxFifo) {
      CHECK(geniCommand == 1);
      if (onMuxByte) onMuxByte();
      muxIndex = uint8_t(v);
      if (nack) {
        geniIrq = 1u << 10;
        return;
      }
      if (regs[kTxLen] == 2) {
        const uint8_t value = uint8_t(v >> 8);
        CHECK(muxIndex == 4 || muxIndex == 5);
        CHECK(muxIndex != 4 || (value & 0x98) == 0x98);   // D+/D- stay on USB: the debug cable's data line
        if (muxIndex == 5) CHECK(!(mux[4] & 0x60) && us - sbuOffAt >= 35);
        if (muxIndex == 4 && !(value & 0x60)) sbuOffAt = us;
        mux[muxIndex] = value;
        ++muxStores;
      }
      geniIrq = 1;
    } else regs[pa] = v;
  }
};

// For the tests that drive one piece alone.
struct Hal {
  Board &b;
  bool railsOk = true, lockOk = true, locked = false;
  uint32_t rd(uint64_t pa) { return b.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { b.wr(pa, v); }
  void delayUs(uint32_t us) { b.us += us; }
  void sleepMs(uint32_t ms) { b.us += uint64_t(ms) * 1000; }
  bool glueClocked() { return b.core.glueOn(); }
  bool rails() { return railsOk; }
  bool gccLock()
  {
    CHECK(!locked);
    return locked = lockOk;
  }
  void gccUnlock()
  {
    CHECK(locked);
    locked = false;
  }
};

}  // namespace boardmodel
