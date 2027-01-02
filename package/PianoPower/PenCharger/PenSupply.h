// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pen transmitter's rail, run by PianoPower's worker (the donor's pumpPen in ErhaiPower.cpp; see UPSTREAM). The donor's
// PMIC gives a voltage for one message. Piano's rail is the charger firmware's pen boost, behind the SC8541's OVP gate:
//   on:  VBUS read below 4 V; gate forced off; 100 ms; 5.0 V; enable; 5.5, 6.0, 6.5 V, 20 ms before each
//   while on: VBUS read every 2 s; a source ends it (its notification usually does before)
//   off: 5.2 V; 10 ms; disable; gate back as found
// The sequence and every value: linux-sm8750-piano 7f8d6bedde479a01f4a05d6d0581b43c7fd20a01
// drivers/power/supply/xiaomi_mca.c (xiaomi_mca_pen_on, xiaomi_mca_pen_off, the pen part of xiaomi_mca_poll) and
// sc8541_charger.c (SC8541_PEN_ISOLATE, SC8541_PEN_RESTORE), facts only. It never sleeps: each step() sends at most one
// request and due() says when it wants to run without an answer.
#pragma once
#include "../Gauge.h"
#include "../ChargePump.h"
#include "../PianoMca.h"
#include "PenLink.h"

namespace pianopen {

constexpr uint32_t kVbusOnlineUv = 4000000;    // MCA_VBUS_ONLINE_UV
constexpr uint32_t kPollMs = 2000;             // the reference's poll: VBUS while the rail is up, a rail that would not drop
constexpr uint32_t kSupplyMv = 6500;

struct RailWrite {
  uint32_t waitMs;     // before the write
  uint32_t property, value;
};
constexpr RailWrite kRailUp[] = {
    {100, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(5000)},
    {0, PIANO_MCA_PEN_BOOST, PIANO_MCA_PEN_ON},
    {20, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(5500)},
    {20, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(6000)},
    {20, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(kSupplyMv)},
};
constexpr RailWrite kRailDown[] = {
    {0, PIANO_MCA_PEN_VOLTAGE, PIANO_MCA_PEN_MV(5200)},
    {10, PIANO_MCA_PEN_BOOST, PIANO_MCA_PEN_OFF},
};
constexpr unsigned kRailUps = sizeof kRailUp / sizeof kRailUp[0], kRailDowns = sizeof kRailDown / sizeof kRailDown[0];

// The SC8541's OVP gate: forced off while the boost runs, so its output cannot reach the wired input; then as found.
class PenGate {
 public:
  static constexpr uint8_t kReg = 0x40, kManual = 0x40, kOvpGate = 0x20, kMask = kManual | kOvpGate;
  bool owned() const { return owned_; }

  bool isolate(pianopower::I2cBus &bus)
  {
    uint8_t v = 0;
    if (!read(bus, PIANO_CP_REG_CTRL2, v) || (v & PIANO_CP_CHG_EN)) return false;   // the pump switches through this gate
    if (!owned_) {
      if (!read(bus, kReg, v)) return false;
      saved_ = v & kMask;
      owned_ = true;
    }
    return put(bus, kManual);
  }
  bool restore(pianopower::I2cBus &bus)
  {
    if (!owned_) return true;
    if (!put(bus, saved_)) return false;
    owned_ = false;
    return true;
  }

 private:
  static bool read(pianopower::I2cBus &bus, uint8_t reg, uint8_t &v)
  {
    return bus.readRegisterByte(PIANO_CP_ADDRESS, reg, &v) == pianopower::I2cResult::ok;
  }
  static bool put(pianopower::I2cBus &bus, uint8_t bits)
  {
    uint8_t v = 0;
    if (!read(bus, kReg, v)) return false;
    if (bus.writeRegisterByte(PIANO_CP_ADDRESS, kReg, uint8_t((v & ~kMask) | bits)) != pianopower::I2cResult::ok) return false;
    return read(bus, kReg, v) && (v & kMask) == bits;
  }
  bool owned_ = false;
  uint8_t saved_ = 0;
};

class PenSupply {
 public:
  struct Inputs {
    uint64_t now;
    bool reachable;         // the codec is linked
    uint32_t generation;    // of that link
    uint32_t cycle;         // the codec's complete readings so far
    bool allowed;           // no wired source, no USB loan, the pump idle, neither sleep nor shutdown
  };
  enum class Phase : uint8_t { Off, Vbus, UpWait, UpSend, On, Watch, DownWait, DownSend };

  // The boost may be running or the gate is forced off: charging, a USB loan and sleep wait for this to end.
  bool dirty() const { return dirty_; }
  Phase phase() const { return phase_; }
  int32_t downError() const { return downError_; }   // of the last way down; 0 once the rail is off
  uint32_t downFailures() const { return downFailures_; }

  // When step() has something to do without an answer or a request; 0: nothing.
  uint64_t due(bool reachable) const
  {
    return phase_ == Phase::UpWait || ((phase_ == Phase::On || phase_ == Phase::DownWait) && reachable) ? due_ : 0;
  }

  // withBus(f): f(I2cBus &) on the SC8541's bus, its bool passed back. withLink(f): f(PenLinkBridge &) under the link's lock.
  // True: the pen driver has something new to see.
  template <class Bus, class Link>
  bool step(PianoMca &m, const Inputs &in, Bus &&withBus, Link &&withLink)
  {
    bool notify = false;
    if (source_ && in.cycle != sourceCycle_) source_ = false;
    const bool ready = in.reachable && in.allowed && !source_;
    withLink([&](PenLinkBridge &b) {
      notify |= b.onReset(in.generation, ready);
      PenLinkBridge::Action act = b.nextAction();
      if (act.superseded && b.inFlightOn) {
        notify |= b.finish(SupplyStatus::Superseded, 0);
        want_ = false;
        act = b.nextAction();
      }
      notify |= act.notify;
      if (!act.start) return;
      want_ = act.on;
      if (act.on && (phase_ == Phase::On || phase_ == Phase::Watch) && generation_ == in.generation) notify |= b.finish(SupplyStatus::Ok, 0);
      if (!act.on && phase_ == Phase::DownWait) due_ = in.now;   // a retry that was waiting for the next poll
    });
    if (!ready || in.generation != generation_) want_ = want_ && ready && !dirty_;
    generation_ = in.generation;

    const auto end = [&](bool on, SupplyStatus s, int32_t code) {
      withLink([&](PenLinkBridge &b) {
        if (b.inFlight && b.inFlightOn == on) notify |= b.finish(s, code);
      });
    };
    // A source since the codec's last reading. It goes first; the pen waits for a reading without it.
    const auto sourceFirst = [&] {
      source_ = true;
      sourceCycle_ = in.cycle;
      want_ = false;
      withLink([&](PenLinkBridge &b) { notify |= b.onReset(in.generation, false); });
    };
    const auto failed = [](int32_t rc) { return rc == -60 ? SupplyStatus::TimedOut : SupplyStatus::Refused; };

    int32_t rc = 0;
    uint32_t value = 0;
    if (piano_mca_pen_take(&m, &rc, &value) == 1) {
      if (phase_ == Phase::Vbus) {
        phase_ = Phase::Off;
        if (rc) {
          want_ = false;
          end(true, failed(rc), rc);
        } else if (value >= kVbusOnlineUv) {
          sourceFirst();
        } else if (want_) {
          dirty_ = true;
          if (withBus([&](pianopower::I2cBus &b) { return gate_.isolate(b); })) {
            wait(Phase::UpWait, 0, in.now + kRailUp[0].waitMs);
          } else {
            want_ = false;
            if (gateBack(withBus)) dirty_ = false;
            else wait(Phase::DownWait, 0, in.now + kPollMs);
            end(true, SupplyStatus::Refused, 0);
          }
        }
      } else if (phase_ == Phase::Watch) {
        wait(Phase::On, 0, in.now + kPollMs);
        if (rc || value >= kVbusOnlineUv) sourceFirst();   // unreadable counts as a source, as in the reference
      } else if (phase_ == Phase::UpSend) {
        if (rc) {
          want_ = false;
          end(true, failed(rc), rc);
          phase_ = Phase::On;   // whatever it reached: the way down starts below
        } else if (++index_ < kRailUps) {
          wait(Phase::UpWait, index_, in.now + kRailUp[index_].waitMs);
        } else {
          wait(Phase::On, 0, in.now + kPollMs);
          end(true, SupplyStatus::Ok, 0);
        }
      } else if (phase_ == Phase::DownSend) {
        if (index_ + 1 < kRailDowns) {   // a failed voltage write must not keep the boost on
          wait(Phase::DownWait, index_ + 1, in.now + kRailDown[index_ + 1].waitMs);
        } else if (!rc && gateBack(withBus)) {
          dirty_ = false;
          downError_ = 0;
          downFailures_ = 0;
          phase_ = Phase::Off;
        } else {
          // Seen on this firmware: a write answered after its second, or never. The boost and the gate would stay as they are
          // and hold wired charging off, so the way down is walked again at the reference's poll until it is confirmed.
          downError_ = rc ? rc : -5;
          ++downFailures_;
          wait(Phase::DownWait, 0, in.now + kPollMs);
          end(false, failed(rc), downError_);
        }
      }
    }

    if (dirty_ && !want_ && (phase_ == Phase::UpWait || phase_ == Phase::On)) wait(Phase::DownWait, 0, in.now);
    if (!dirty_ && phase_ == Phase::Off) {
      if (want_) send(m, Phase::Vbus, 0, PIANO_MCA_BUS_VOLTAGE, 0);
      else end(false, SupplyStatus::Ok, 0);
    }
    if (phase_ == Phase::UpWait && in.now >= due_)
      send(m, Phase::UpSend, 1, kRailUp[index_].property, kRailUp[index_].value);
    else if (phase_ == Phase::On && in.reachable && in.now >= due_)
      send(m, Phase::Watch, 0, PIANO_MCA_BUS_VOLTAGE, 0);
    else if (phase_ == Phase::DownWait && in.reachable && in.now >= due_)
      send(m, Phase::DownSend, 1, kRailDown[index_].property, kRailDown[index_].value);
    return notify;
  }

 private:
  template <class Bus>
  bool gateBack(Bus &&withBus)
  {
    return !gate_.owned() || withBus([&](pianopower::I2cBus &b) { return gate_.restore(b); });
  }
  void wait(Phase p, unsigned index, uint64_t until)
  {
    phase_ = p;
    index_ = index;
    due_ = until;
  }
  // The channel is this sequence's own and carries one request, so a refusal here is a property the firmware set lacks: it
  // comes back as the answer. The charger firmware itself does not refuse an id it does not know: it answers 0, and has no getter
  // for these two (docs/drivers/stylus.md). A rail it calls up is proved only by the chip's answer.
  void send(PianoMca &m, Phase p, int write, uint32_t property, uint32_t value)
  {
    piano_mca_pen_request(&m, write, property, value);
    phase_ = p;
  }

  PenGate gate_;
  Phase phase_ = Phase::Off;
  bool want_ = false, dirty_ = false, source_ = false;
  unsigned index_ = 0;
  uint32_t generation_ = 0, sourceCycle_ = 0;
  uint64_t due_ = 0;
  int32_t downError_ = 0;
  uint32_t downFailures_ = 0;
};

}  // namespace pianopen
