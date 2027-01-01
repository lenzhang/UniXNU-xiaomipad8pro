// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: the SC8541 driver's implementation (ChargePump.h declares it). Header-only like Gauge.h, so the kext and the host
// tests (tests/cp_driver_host.cpp) compile the same code. Sequences: private/host-checks/20261123-charging/CP-SPEC.md section 2.4.
#ifndef PIANO_POWER_CHARGE_PUMP_IMPL_H
#define PIANO_POWER_CHARGE_PUMP_IMPL_H
#include "ChargePump.h"

namespace pianopower {

inline bool cpWriteAllowed(uint8_t reg, uint8_t mask, uint8_t value, int savedWd)
{
  const uint8_t v = uint8_t(value & mask);
  if (v != value) return false;                                   // no bits outside the mask
  for (const CpAllowedWrite &w : kCpAllowed)
    if (w.reg == reg && w.mask == mask && v >= w.lo && v <= w.hi) return true;
  // the watchdog field back to what it read before the driver took it (only that value, only CTRL3's field)
  return reg == PIANO_CP_REG_CTRL3 && mask == PIANO_CP_WD_MASK && savedWd >= 0 && v == uint8_t(savedWd);
}

inline void Sc8541::fail(uint32_t fault)
{
  faults_ |= fault;
  lost_ = true;            // no further writes this boot except the stop below
  switching_ = false;
}

// A transfer that failed for the first time: it is made again, and only counted.
inline void Sc8541::again(uint8_t reg, I2cResult r)
{
  ++busCount_.repeated;
  busCount_.reg = reg;
  busCount_.result = r;
}

inline void Sc8541::busError(uint8_t reg, I2cResult r)
{
  ++busCount_.failed;
  busCount_.reg = reg;
  busCount_.result = r;
  faults_ |= PIANO_CP_FAULT_BUS;
  if (++busErrors_ >= PIANO_CP_MAX_BUS_ERRORS) {
    lost_ = true;           // the hardware watchdog ends any switching: no more kicks reach it
    switching_ = false;
  }
}

inline bool Sc8541::readOnce(I2cBus &bus, uint8_t reg, uint8_t *value)
{
  const I2cResult r = bus.readRegisterByte(PIANO_CP_ADDRESS, reg, value);
  if (r != I2cResult::ok) {busError(reg, r); return false;}
  busErrors_ = 0;
  return true;
}

// One failed transfer ended a session at 10.2 A, and the next read was fine (tablet 2, 2027-01-01). The stock driver and the Linux port end
// theirs at the first failed read too, but on the SoC's I2C controller; this bus is clocked by software, and a worker held up in the middle of
// a transfer breaks it. The chip's protections and its watchdog do not depend on any of these reads.
inline bool Sc8541::readReg(I2cBus &bus, uint8_t reg, uint8_t *value)
{
  const I2cResult r = bus.readRegisterByte(PIANO_CP_ADDRESS, reg, value);
  if (r == I2cResult::ok) {busErrors_ = 0; return true;}
  again(reg, r);
  return readOnce(bus, reg, value);
}

inline bool Sc8541::writeChecked(I2cBus &bus, uint8_t reg, uint8_t mask, uint8_t value)
{
  if (lost_ || !present_) return false;
  if (!cpWriteAllowed(reg, mask, value, wdSaved_)) {fail(PIANO_CP_FAULT_REFUSED); return false;}
  uint8_t old = 0, back = 0;
  if (!readReg(bus, reg, &old)) return false;
  // sim (fork B): the bits outside mask come from the register; two agreeing reads first, so a read corrupted on the wire is never
  // written back into another field (a flipped bit 3 of CTRL2 is EN_BYPASS)
  // A pair that disagrees is read once more, both of it.
  if (mask != 0xff) {
    uint8_t second = 0;
    if (!readReg(bus, reg, &second)) return false;
    if (second != old) {
      again(reg, I2cResult::ok);
      if (!readReg(bus, reg, &old) || !readReg(bus, reg, &second)) return false;
      if (second != old) {fail(PIANO_CP_FAULT_READBACK); return false;}
    }
  }
  const uint8_t next = uint8_t((old & ~mask) | value);
  I2cResult w = bus.writeRegisterByte(PIANO_CP_ADDRESS, reg, next);
  if (w != I2cResult::ok) {
    again(reg, w);
    w = bus.writeRegisterByte(PIANO_CP_ADDRESS, reg, next);   // the same whole value: nothing that depends on how far the first one came
  }
  if (w != I2cResult::ok) {busError(reg, w); return false;}
  if (!readReg(bus, reg, &back)) return false;
  if ((back & mask) != value) {   // the register or the read of it: the register if it says so twice
    again(reg, I2cResult::ok);
    if (!readReg(bus, reg, &back)) return false;
  }
  if ((back & mask) != value) {fail(PIANO_CP_FAULT_READBACK); return false;}
  return true;
}

inline bool Sc8541::probe(I2cBus &bus)
{
  uint8_t id = 0;
  if (!readReg(bus, PIANO_CP_REG_DEVICE, &id)) return false;
  present_ = id == PIANO_CP_DEVICE_ID;
  if (!present_) faults_ |= PIANO_CP_FAULT_ID;
  return present_;
}

inline bool Sc8541::renew(I2cBus &bus)
{
  if (!lost_) return true;
  if (switching_ || guardAtMs_) return false;   // a stop is still being proven
  uint8_t id = 0, a = 0, b = 0;
  if (bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_DEVICE, &id) != I2cResult::ok || id != PIANO_CP_DEVICE_ID ||
      bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_CTRL2, &a) != I2cResult::ok ||
      bus.readRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_CTRL2, &b) != I2cResult::ok ||
      ((a | b) & (PIANO_CP_CHG_EN | PIANO_CP_EN_BYPASS))) return false;
  lost_ = false;
  busErrors_ = 0;
  return true;
}

inline bool Sc8541::readCtrl2(I2cBus &bus, uint8_t *ctrl2)
{
  return readReg(bus, PIANO_CP_REG_CTRL2, ctrl2);
}

inline bool Sc8541::readStatus(I2cBus &bus, uint8_t stat[PIANO_CP_STAT_BYTES])
{
  return readWhole(bus, PIANO_CP_REG_STAT_FIRST, stat, PIANO_CP_STAT_BYTES);
}

// The bus is clocked by software. A read held up in the middle ends for the chip, which lets SDA go, and every bit after that is a one:
// the end of the block is all ones, the start is right (tablet 1, 2026-12-31: a die temperature of 0xffff at 36 C, and a protection
// flag of a pump that carried 2.9 A). A block that ends in 0xff is read once more, whole. A trip is not lost with the first read: the
// chip clears CHG_EN itself, and the live status bits stay.
inline bool Sc8541::readWhole(I2cBus &bus, uint8_t reg, uint8_t *out, unsigned n)
{
  for (bool failed = false, ones = false;;) {
    const I2cResult r = bus.readBlock(PIANO_CP_ADDRESS, reg, out, n);
    if (r != I2cResult::ok) {
      if (failed) {busError(reg, r); return false;}
      failed = true;
      again(reg, r);
      continue;
    }
    if (out[n - 1] != 0xff || ones) break;
    ones = true;
    ++blockRereads_;
  }
  busErrors_ = 0;
  return true;
}

inline void Sc8541::pollSwitching(I2cBus &bus)
{
  uint8_t ctrl2 = 0;
  ctrl2Valid_ = readCtrl2(bus, &ctrl2);
  chgEn_ = ctrl2Valid_ && (ctrl2 & PIANO_CP_CHG_EN);
  if (chgEn_) stopProven_ = false;
  if (!switching_ && !chgEn_) return;

  statValid_ = readStatus(bus, stat_);
  // SC8541 protection status at 0x13..0x17 and corresponding latched flags at 0x18..0x1c.
  // Exclude alarms, presence/insert, ADC completion and normal switch-state indications.
  // Register map: https://lists.openwall.net/linux-kernel/2025/10/13/391
  bool fault = ctrl2Valid_ && enabledSeen_ && !chgEn_;
  if (statValid_) {
    for (unsigned i = 0; i < sizeof kCpProtectionMask; ++i)
      fault |= ((stat_[i] | stat_[i + sizeof kCpProtectionMask]) & kCpProtectionMask[i]) != 0;
  }
  if (fault) faults_ |= PIANO_CP_FAULT_HW;
  // Once enable has surfaced (or the chip has reported a trip), a
  // clear bit is no longer explained by START readback latency.
  if (chgEn_ || (fault && ctrl2Valid_)) cancelEnable_ = false;
  enabledSeen_ |= chgEn_;
}

inline bool Sc8541::readAdc(I2cBus &bus, piano_cp_adc *adc)
{
  // the stock scales (CP-SPEC.md 2.3): LSB in uV / uA / 0.1 degC per raw unit, as numerator / denominator
  static const struct { uint32_t num, den; } kScale[PIANO_CP_ADC_CHANNELS] = {
    {2500, 1000}, {3750, 1000}, {5000, 1000}, {5000, 1000}, {1250, 1000}, {1250, 1000}, {3125, 1000}, {1, 1}, {1, 1}, {5, 1},
  };
  adc->valid = 0;
  uint8_t ctrl = 0;
  if (!readReg(bus, PIANO_CP_REG_ADC_CTRL1, &ctrl)) return false;
  if (!(ctrl & PIANO_CP_ADC_EN)) return false;                 // not converting: no values (not a fault)
  uint8_t raw[2 * PIANO_CP_ADC_CHANNELS];
  if (!readWhole(bus, PIANO_CP_REG_ADC_BASE, raw, sizeof raw)) return false;
  int32_t v[PIANO_CP_ADC_CHANNELS];
  uint32_t valid = 0;
  for (unsigned c = 0; c < PIANO_CP_ADC_CHANNELS; ++c) {
    const uint32_t r = uint32_t(raw[2 * c]) << 8 | raw[2 * c + 1];
    // all ones is no measurement (163 A, 245 V, 32767 C): no value, and the session's rule for a missing reading applies
    if (r != 0xffff) valid |= 1u << c;
    v[c] = int32_t(uint64_t(r) * kScale[c].num / kScale[c].den);
  }
  adc->ibus_ma = v[PIANO_CP_ADC_IBUS]; adc->vbus_mv = v[PIANO_CP_ADC_VBUS];
  adc->vac1_mv = v[PIANO_CP_ADC_VAC1]; adc->vac2_mv = v[PIANO_CP_ADC_VAC2];
  adc->vout_mv = v[PIANO_CP_ADC_VOUT]; adc->vbat_mv = v[PIANO_CP_ADC_VBAT]; adc->ibat_ma = v[PIANO_CP_ADC_IBAT];
  adc->tsbus_raw = v[PIANO_CP_ADC_TSBUS]; adc->tsbat_raw = v[PIANO_CP_ADC_TSBAT]; adc->tdie_dc = v[PIANO_CP_ADC_TDIE];
  adc->valid = valid;
  return true;
}

inline bool Sc8541::kick(I2cBus &bus)
{
  const uint64_t now = clock_.nowMs(clock_.ctx);
  if (switching_ && lastKickMs_ && now > lastKickMs_ + PIANO_CP_KICK_LATE_MS) {
    // the worker stalled: the hardware watchdog may already have stopped it; stop it ourselves and say so
    faults_ |= PIANO_CP_FAULT_KICK_LATE;
    stop(bus, 0x4b49434bu /* 'KICK' */);
    return false;
  }
  if (!writeChecked(bus, PIANO_CP_REG_CTRL3, PIANO_CP_WD_MASK, PIANO_CP_WD_ACTIVE)) {
    if (switching_ || lost_) stop(bus, 0x57444f47u /* 'WDOG' */);
    return false;
  }
  lastKickMs_ = now;
  return true;
}

inline bool Sc8541::setBusOcp(I2cBus &bus, uint32_t ma)
{
  if (ma < PIANO_CP_BUSOCP_MIN_MA) ma = PIANO_CP_BUSOCP_MIN_MA;
  if (ma > PIANO_CP_BUSOCP_MAX_MA) ma = PIANO_CP_BUSOCP_MAX_MA;
  ma = PIANO_CP_BUSOCP_MIN_MA + (ma - PIANO_CP_BUSOCP_MIN_MA) / 250u * 250u;   // the register's step, rounded down
  if (!writeChecked(bus, PIANO_CP_REG_BUSOCP, 0x9f, PIANO_CP_ENC_BUSOCP(ma))) {
    if (switching_ || lost_) stop(bus, 0x4f435053u /* 'OCPS' */);
    return false;
  }
  busocpMa_ = ma;
  return true;
}

inline bool Sc8541::armWatchdog(I2cBus &bus)
{
  // the watchdog first (its saved field kept for the release)
  if (!wdOwned_) {
    uint8_t ctrl3 = 0;
    if (!readReg(bus, PIANO_CP_REG_CTRL3, &ctrl3)) return false;
    wdSaved_ = ctrl3 & PIANO_CP_WD_MASK;
    wdOwned_ = true;
  }
  return writeChecked(bus, PIANO_CP_REG_CTRL3, PIANO_CP_WD_MASK, PIANO_CP_WD_ACTIVE);
}

inline bool Sc8541::start(I2cBus &bus, uint32_t busocpMa)
{
  if (lost_ || !present_ || switching_ || guardAtMs_) return false;   // a stop's guard must finish first
  // VAC OVP: never written; it must read the stock field
  uint8_t usbovp = 0;
  if (!readReg(bus, PIANO_CP_REG_USBOVP, &usbovp)) return false;
  if ((usbovp & PIANO_CP_USBOVP_MASK) != PIANO_CP_USBOVP_STOCK) {faults_ |= PIANO_CP_FAULT_VACOVP; return false;}
  if (!armWatchdog(bus)) return false;
  lastKickMs_ = clock_.nowMs(clock_.ctx);
  // the protections and the ADC, every one read back
  uint32_t ocp = busocpMa ? busocpMa : PIANO_CP_BUSOCP_START_MA;
  if (ocp < PIANO_CP_BUSOCP_MIN_MA) ocp = PIANO_CP_BUSOCP_MIN_MA;
  if (ocp > PIANO_CP_BUSOCP_MAX_MA) ocp = PIANO_CP_BUSOCP_MAX_MA;
  ocp = PIANO_CP_BUSOCP_MIN_MA + (ocp - PIANO_CP_BUSOCP_MIN_MA) / 250u * 250u;
  const struct { uint8_t reg, mask, value; } seq[] = {
    {PIANO_CP_REG_BATOVP, 0xff, PIANO_CP_ENC_BATOVP(PIANO_CP_BATOVP_MV)},
    {PIANO_CP_REG_BATOVP_ALM, 0xff, PIANO_CP_ENC_BATOVP(PIANO_CP_BATOVP_ALM_MV)},
    {PIANO_CP_REG_BUSOVP, 0xff, PIANO_CP_ENC_BUSOVP(PIANO_CP_BUSOVP_MV)},
    {PIANO_CP_REG_BUSOVP_ALM, 0xff, PIANO_CP_ENC_BUSOVP(PIANO_CP_BUSOVP_ALM_MV)},
    {PIANO_CP_REG_BUSOCP, 0x9f, PIANO_CP_ENC_BUSOCP(ocp)},
    {PIANO_CP_REG_BATOCP, 0xff, PIANO_CP_ENC_BATOCP(PIANO_CP_BATOCP_MA)},
    {PIANO_CP_REG_TEMP_CTRL, PIANO_CP_TSHUT_DISABLE, 0},
    {PIANO_CP_REG_CTRL2, PIANO_CP_EN_BYPASS, 0},
    {PIANO_CP_REG_ADC_CTRL2, 0xff, 0},
    {PIANO_CP_REG_ADC_CTRL1, 0xc3, PIANO_CP_ADC_EN},
  };
  for (const auto &w : seq) {
    // Even the bypass write could be disturbed into a delayed enable.
    if (w.reg == PIANO_CP_REG_CTRL2) cancelEnable_ = true;
    if (!writeChecked(bus, w.reg, w.mask, w.value)) {stop(bus, 0x41524d00u /* 'ARM' */); return false;}
  }
  busocpMa_ = ocp;
  // CHG_EN: read-modify-write; it reads back set only some time later, so the session checks it at its next poll
  ctrl2ShadowValid_ = false;
  {uint8_t c = 0, d = 0;   // sim (fork B): CTRL2 as verified before CHG_EN (two agreeing reads), the stop's fallback
   if (readReg(bus, PIANO_CP_REG_CTRL2, &c) && readReg(bus, PIANO_CP_REG_CTRL2, &d) && c == d) {ctrl2Shadow_ = uint8_t(c & ~(PIANO_CP_CHG_EN | PIANO_CP_EN_BYPASS)); ctrl2ShadowValid_ = true;}}
  if (!cpWriteAllowed(PIANO_CP_REG_CTRL2, PIANO_CP_CHG_EN, PIANO_CP_CHG_EN, wdSaved_)) {fail(PIANO_CP_FAULT_REFUSED); return false;}
  // sim (fork B): CHG_EN set on the CTRL2 value just verified by two agreeing reads (EN_BYPASS clear), never on a single read
  if (!ctrl2ShadowValid_) {stop(bus, 0x43544c32u); return false;}
  piano_cp_adc adc{};
  if (!readAdc(bus, &adc) || adc.tdie_dc >= PIANO_CP_TDIE_START_MAX_C * 10 || !readStatus(bus, stat_)) {
    if (adc.tdie_dc >= PIANO_CP_TDIE_START_MAX_C * 10) faults_ |= PIANO_CP_FAULT_HW;
    stop(bus, 0x53544154u);
    return false;
  }
  statValid_ = false;  // the pre-enable read drains historical latched flags
  // once: what a failed one left behind is for the stop to settle
  if (const I2cResult r = bus.writeRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_CTRL2, uint8_t(ctrl2Shadow_ | PIANO_CP_CHG_EN));
      r != I2cResult::ok) {
    busError(PIANO_CP_REG_CTRL2, r);
    stop(bus, 0x43484745u /* 'CHGE' */);
    return false;
  }
  busErrors_ = 0;
  ctrl2Valid_ = chgEn_ = enabledSeen_ = stopProven_ = false;
  switching_ = true;
  return true;
}

inline void Sc8541::stop(I2cBus &bus, uint32_t reason)
{
  stopWithEvidence(bus, reason, false);
}

// Transport failure is not evidence of an off stage. Retry a missing
// byte locally, without voting away a successful but disagreeing read.
inline bool Sc8541::stopRead(I2cBus &bus, uint8_t &value, bool *retried)
{
  for (unsigned i = 0; i < PIANO_CP_MAX_BUS_ERRORS; ++i) {
    if (readOnce(bus, PIANO_CP_REG_CTRL2, &value)) return true;   // every failed one is seen here: it takes the proof away
    if (retried) *retried = true;
  }
  return false;
}

inline void Sc8541::stopWithEvidence(I2cBus &bus, uint32_t reason, bool guardConfirmed)
{
  if (guardAtMs_) return;  // preserve the pending guard's deadline
  stopReason_ = reason;
  const bool wasOn = switching_;
  switching_ = false;
  if (!present_) return;
  stopProven_ = false;
  enabledSeen_ = false;
  // sim (fork B): the bits beside CHG_EN from two agreeing reads, else from the value verified at the start (a read corrupted on
  // the wire must not reach another CTRL2 field); EN_BYPASS is always cleared by a stop
  uint8_t ctrl2 = 0, again = 0;
  const bool a = stopRead(bus, ctrl2);
  const bool b = a && stopRead(bus, again);
  const bool agree = a && b && ((ctrl2 ^ again) & uint8_t(~PIANO_CP_CHG_EN)) == 0;
  const uint8_t base = agree ? ctrl2 : ctrl2Shadow_;
  const bool read = agree || ctrl2ShadowValid_;
  const uint8_t stopBits = PIANO_CP_CHG_EN | PIANO_CP_EN_BYPASS;
  // Only a start can owe cancellation before CHG_EN becomes visible. After that,
  // never turn a noisy observation of an off stage into another CTRL2 write.
  // A failed or conflicting observation still needs the full delayed guard.
  // BYPASS alone is not an enable. It is cleared and verified before every
  // start. Do not repair it on an idle chip by writing the enable register.
  const bool confirmed = b && (ctrl2 & again & PIANO_CP_CHG_EN);
  // A positive guard pair survives one bad retry read. Two subsequent
  // clear reads mean the chip has since switched off on its own.
  const bool cleared = b && !((ctrl2 | again) & PIANO_CP_CHG_EN);
  bool retry = !b;
  if (cancelEnable_ || confirmed || (guardConfirmed && !cleared)) {
    if (!wdOwned_) (void)armWatchdog(bus);  // unexpected ON after disarm: still attempt STOP on failure
    const I2cResult w = read ? bus.writeRegisterByte(PIANO_CP_ADDRESS, PIANO_CP_REG_CTRL2, uint8_t(base & ~stopBits)) : I2cResult::refused;
    if (w == I2cResult::ok) {
      cancelEnable_ = false;
      retry = false;
      busErrors_ = 0;
    } else {
      retry = true;
      busError(PIANO_CP_REG_CTRL2, w);
    }
  }
  // the latched status once per falling CHG_EN (the evidence)
  if (wasOn && !statValid_) statValid_ = readStatus(bus, stat_);
  // An incomplete I2C transfer has no clear command to settle. Retry
  // the observation on the next worker pass, keeping the full proof delay.
  const uint64_t now = clock_.nowMs(clock_.ctx);
  proofAtMs_ = now + PIANO_CP_GUARD_MS;
  guardAtMs_ = retry ? now + 100 : proofAtMs_;
}

inline bool Sc8541::guard(I2cBus &bus)
{
  if (!guardAtMs_) return true;
  if (!guardDue(clock_.nowMs(clock_.ctx))) return false;
  guardAtMs_ = 0;  // a shared-bus hook on the reads must not run this guard recursively
  uint8_t ctrl2 = 0;
  uint8_t confirm = 0;
  const bool early = clock_.nowMs(clock_.ctx) < proofAtMs_;
  bool retried = false;
  if (!stopRead(bus, ctrl2, &retried) || !stopRead(bus, confirm, &retried) ||
      (retried && !((ctrl2 | confirm) & PIANO_CP_CHG_EN))) {
    // Recovered ON evidence permits another clear. Only an uninterrupted
    // pair after the settling interval can prove OFF.
    ctrl2Valid_ = stopProven_ = false;
    faults_ |= PIANO_CP_FAULT_STOP_STUCK;
    guardAtMs_ = clock_.nowMs(clock_.ctx) + 100;
    return false;
  }
  if ((ctrl2 | confirm) & PIANO_CP_CHG_EN) {
    faults_ |= PIANO_CP_FAULT_STOP_STUCK;
    stopWithEvidence(bus, stopReason_, (ctrl2 & confirm & PIANO_CP_CHG_EN) != 0);
    return false;
  }
  if (early) {
    guardAtMs_ = proofAtMs_;
    return false;
  }
  ctrl2Valid_ = stopProven_ = true;
  chgEn_ = cancelEnable_ = false;
  return true;
}

inline bool Sc8541::idleAdc(I2cBus &bus)
{
  if (!wdOwned_ || lost_ || switching_ || guardAtMs_ || !stopProven_ || !ctrl2Valid_ || chgEn_) return false;
  return writeChecked(bus, PIANO_CP_REG_ADC_CTRL1, PIANO_CP_ADC_EN, 0);
}

inline void Sc8541::disarm(I2cBus &bus)
{
  // STOP retries, the buck barrier and hand-back all run with the watchdog retained.
  if (!wdOwned_ || lost_ || switching_ || guardAtMs_ || !stopProven_ || !ctrl2Valid_ || chgEn_) return;
  if (writeChecked(bus, PIANO_CP_REG_CTRL3, PIANO_CP_WD_MASK, uint8_t(wdSaved_))) wdOwned_ = false;
}

inline uint64_t Sc8541::nextDeadline() const
{
  uint64_t d = switching_ ? lastKickMs_ + PIANO_CP_KICK_MS : 0;
  if (guardAtMs_ && (!d || guardAtMs_ < d)) d = guardAtMs_;
  return d;
}

inline void Sc8541::beforeBusTransaction(I2cBus &bus)
{
  if (inHook_) return;
  inHook_ = true;
  const uint64_t now = clock_.nowMs(clock_.ctx);
  if (kickDue(now)) kick(bus);
  if (guardDue(now)) guard(bus);
  inHook_ = false;
}

inline void Sc8541::fill(piano_cp_in *in) const
{
  in->present = present_;
  in->lost = lost_;
  in->switching = chgEn_;
  in->ctrl2_valid = ctrl2Valid_;
  in->stop_proven = stopProven_;
  in->busocp_ma = busocpMa_;
  in->last_kick_ms = lastKickMs_;
  in->stat_valid = statValid_;
  for (unsigned i = 0; i < PIANO_CP_STAT_BYTES; ++i) in->stat[i] = stat_[i];
}

}  // namespace pianopower
#endif  // PIANO_POWER_CHARGE_PUMP_IMPL_H
