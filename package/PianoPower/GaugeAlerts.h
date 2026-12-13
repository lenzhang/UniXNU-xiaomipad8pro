// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Read-only gauge alerts. ISC level 3 asserts DTPT; an unrecognized ISC
// byte is unknown, never an alarm level or permission to raise current.
#ifndef PIANO_POWER_GAUGE_ALERTS_H
#define PIANO_POWER_GAUGE_ALERTS_H
#include <stdint.h>
#include "Gauge.h"

namespace pianopower {
struct GaugeAlerts {
  uint8_t isc[2] = {}, soa[2] = {};
  // Same per-field bits as PianoCharge.SafetyValid (bit 0 is CP control).
  uint32_t valid = 0, alarms = 0;
  uint8_t firstIsc[2] = {}, firstSoa[2] = {};
  uint32_t retried = 0, retryValid = 0, rereads = 0;
  // Charge round 3 (2026-12-13). A read that failed on the bus is no observation: the field keeps its last successful
  // reading, alarm or clear, for kKeepMs. Stock (fg_comp strategy_fg_dtpt_monitor_work, both getters) and the Ubuntu port
  // (xiaomi_mca_dtpt_poll) read every 5 s and count a failed read as level 0 for good; here it is the last reading for two of
  // those periods, then unknown as before. Captured on the tablet: one failed read of pack B's ISC byte (SafetyValid 0x17)
  // in one decision ended a steady 9 V session; the next sample, 9 ms later, read 0x1f.
  // A byte that was read and is not a level (above 3, all-ones after its rereads) is an observation and is never held over.
  static constexpr uint64_t kKeepMs = 10000;
  uint64_t okMs[5] = {};            // per SafetyValid bit (bit 0: the pump's control byte, sampleSafety's)
  uint32_t held = 0, holds = 0;     // fields standing on an earlier reading this sample; samples that needed one (saturates)

  void beginSample() { retried = retryValid = 0; }

  // Observe all-ones again before the caller votes or queues any writes.
  // This is a new transaction under the same pin owner, never a cached clear.
  // A persistent value or failed reread keeps the first read's safety meaning.
  uint32_t readPack(I2cBus &bus, unsigned pack)
  {
    const uint32_t ib = 2u << (2 * pack), sb = 4u << (2 * pack);
    uint32_t reads = 0;
    if (readField(bus, 0x72, isc[pack], firstIsc[pack], ib, 2)) reads |= ib;
    if (readField(bus, 0x70, soa[pack], firstSoa[pack], sb, 1)) reads |= sb;
    return reads;
  }

  void sampled(uint32_t readValid)
  {
    held = 0;
    valid = readValid & 0x1e;
    for (unsigned i = 0; i < 2; ++i) {
      const uint32_t ib = 2u << (2 * i), sb = 4u << (2 * i);
      if (isc[i] > 3) valid &= ~ib;
      // Only a recognized, successful read can replace an earlier vote.
      // A missing other field cannot hide a confirmed alarm on this one.
      if (valid & ib) alarms = isc[i] == 3 ? alarms | ib : alarms & ~ib;
      if (valid & sb) alarms = soa[i] ? alarms | sb : alarms & ~sb;
    }
  }
  // The same sample with its time: valid stays what this sample read (the log's SafetyValid), held is what stands in.
  void sampled(uint32_t readValid, uint64_t nowMs)
  {
    sampled(readValid);
    held = keep(valid, readValid, 0x1e, nowMs);
    if (held && holds != ~0u) ++holds;
  }
  // Which of `fields` the sample did not read at all (absent from readValid) and may stand on a reading younger than kKeepMs.
  // Records the time of every field in `ok`.
  uint32_t keep(uint32_t ok, uint32_t readValid, uint32_t fields, uint64_t nowMs)
  {
    uint32_t kept = 0;
    for (unsigned i = 0; i < 5; ++i) {
      const uint32_t bit = 1u << i;
      if (!(fields & bit)) continue;
      if (ok & bit) okMs[i] = nowMs ? nowMs : 1;
      else if (!(readValid & bit) && okMs[i] && nowMs >= okMs[i] && nowMs - okMs[i] <= kKeepMs) kept |= bit;
    }
    return kept;
  }
  bool complete() const { return (valid | held) == 0x1e; }
  bool active() const { return alarms != 0; }

 private:
  bool readField(I2cBus &bus, uint8_t reg, uint8_t &raw, uint8_t &first, uint32_t bit, unsigned maxRereads)
  {
    if (bus.readRegisterByte(kGaugeAddress, reg, &raw) != I2cResult::ok) return false;
    first = raw;
    if (raw == 0xff) {
      retried |= bit;
      for (unsigned attempt = 0; attempt < maxRereads && raw == 0xff; ++attempt) {
        ++rereads;
        uint8_t next = raw;
        if (bus.readRegisterByte(kGaugeAddress, reg, &next) != I2cResult::ok) break;
        raw = next;
        retryValid |= bit;
      }
    }
    return true;
  }
};
}  // namespace pianopower
#endif
