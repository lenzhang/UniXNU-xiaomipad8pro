// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpComboPhy.h"
#include "DpObserve.h"
#include "DpStream.h"

namespace pianodp {

struct DpBoardIo {
  DpMmioOps mmio;
  bool (*voteMmcx)(void *, bool);
  bool (*phy)(void *, bool on, uint8_t lanes, bool reversed);   // piano_port_phy
  bool (*voteMx)(void *, bool turbo) = nullptr;                 // the PLL's MX rail (TURBO at HBR3)
};

// All callbacks run on the DP port worker. The register journal records only
// this client's changes and stops unwinding at the first unverified restore.
struct StreamPlan;
class DpSm8750 {
 public:
  explicit DpSm8750(DpBoardIo io) : io_(io) {}
  DpComboOps ops();
  bool startStream(const StreamPlan &);
  bool stopStream();
  // The link's sound (gpl-2.0-only/DpSoundLink.h) of the running stream. False: the registers are not clocked or did not take it.
  bool soundOn(DpLink);
  bool soundOff();
  // The HBR3 PLL's MX rail (TURBO while the link runs at 8.1 Gbit/s).
  bool pllRail(bool turbo);
  // Error correction bits of the running stream's mainlink (DSC); journaled with the stream.
  bool setFec(bool on);
  // Reads back the source stream configuration actually written (observation only; each word is UINT32_MAX
  // when its block is not clocked/readable).
  bool readStreamSource(DpStreamSourceObs &out) const;

 private:
  struct Change {
    uint64_t reg;
    uint32_t mask, saved;
    uint64_t rcg;
  };
  struct Journal {
    Change changes[72];
    unsigned count = 0;
  };

  DpBoardIo io_;
  bool mmcxAttempted_ = false;
  Journal journals_[unsigned(DpResource::Count)]{};
  uint32_t enabled_ = 0;
  Journal pixel_{}, stream_{};
  bool pixelUpdate_ = false;

  bool acquire(DpResource resource, uint32_t hz);
  bool ready(DpResource resource) const;
  bool release(DpResource resource);
  bool auxClocks(Journal &journal);
  bool linkClocks(Journal &journal, uint32_t hz);
  bool qmpOn() const;
  bool dispBusOn() const;
  bool dispOn() const;
  bool auxClocked() const;
  bool linkClocked() const;
  bool pulseDpReset(Journal &journal, uint64_t reg, uint32_t mask);
  bool wait(uint64_t reg, uint32_t mask, uint32_t value, unsigned attempts = 100) const;
  bool updateRcg(uint64_t cmd) const;
  bool set(Journal &journal, uint64_t reg, uint32_t mask, uint32_t value, uint64_t rcg = 0);
  bool restore(Journal &journal);
  bool writeCompression(const StreamPlan &plan);
  bool accessible(uint64_t address) const;
  bool clocked(uint64_t address) const;

  uint32_t read(uint64_t reg) const { return clocked(reg) ? io_.mmio.read(reg) : UINT32_MAX; }
  void write(uint64_t reg, uint32_t val) const { if (clocked(reg)) io_.mmio.write(reg, val); }
  void delay(unsigned us) const { io_.mmio.delay(us); }
  struct LinkBlock {
    const DpSm8750 &board;
    uint32_t read(uint32_t off) const;
    void write(uint32_t off, uint32_t value) const;
  };
};

} // namespace pianodp
