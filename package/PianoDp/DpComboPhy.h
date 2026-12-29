// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpLinkRegs.h"
#include "DpPort.h"
#include "DpQmpPhy.h"

namespace pianodp {

enum class DpComboMode : uint8_t { UsbOnly = 1, Dp4LaneOnly = 2, Usb3PlusDp2Lane = 3 };
enum class DpResource : uint8_t { AuxClocks, LinkClocks, Count };

struct DpComboOps {
  DpMmioOps mmio;
  // What the display needs of the PHY it shares with USB 3, on or off (PianoUsbcPort.h piano_port_phy): the supplies, domain, clocks,
  // DP_COM mode and orientation are the port owner's, and it never fails to take them back.
  bool (*phy)(void *, bool on, uint8_t lanes, bool reversed);
  // Whether the PHY's registers are powered and clocked.
  bool (*phyReady)(void *);
  // release() is called even after a partial acquire. It returns false when the restoration cannot be verified, and the engine then
  // keeps the PHY. AuxClocks covers the display domain, AHB and AUX. LinkClocks covers LINK and LINK_INTF.
  // LinkClocks gets the QMP link clock rate in Hz, all other resources get 0.
  bool (*acquire)(void *, DpResource, uint32_t);
  bool (*ready)(void *, DpResource);
  bool (*release)(void *, DpResource);
  // The PLL's rail at HBR3 (TURBO) and back; optional in models.
  bool (*pllRail)(void *, bool turbo) = nullptr;
  // Error correction bits of the running stream's mainlink; optional in models.
  bool (*fec)(void *, bool on) = nullptr;
};

class DpAuxEngine;

// One arbiter per combo PHY. The engine's worker serializes operations within
// its lease. The atomic lease excludes a second engine, even during callbacks.
class DpComboPhy {
 public:
  explicit DpComboPhy(DpComboOps ops) : ops_(ops) {}
  DpComboPhy(const DpComboPhy &) = delete;
  DpComboPhy &operator=(const DpComboPhy &) = delete;

  DpComboMode mode() const { return DpComboMode(__atomic_load_n(&mode_, __ATOMIC_ACQUIRE)); }
  // For the log: the checkpoint that refused the last begin() (nullptr after a successful one) and the one that keeps the
  // current restore pending (nullptr once end() has verified everything and released the claim).
  const char *failure() const { return failure_; }
  const char *restoreFailure() const { return restoreFailure_; }

 private:
  friend class DpAuxEngine;
  DpComboOps ops_;
  bool leased_ = false;
  uint8_t mode_ = uint8_t(DpComboMode::UsbOnly);
  bool shared_ = false, reversed_ = false, phyOn_ = false;
  uint32_t acquired_ = 0;
  DpLink link_{};
  const char *failure_ = nullptr, *restoreFailure_ = nullptr;

  bool fail(const char *why)
  {
    failure_ = why;
    return false;
  }
  bool failRestore(const char *why)
  {
    restoreFailure_ = why;
    return false;
  }
  bool begin(unsigned level, const PinInfo &pin, bool reversed, const DpTrainingTicket *ticket);
  bool end();
  bool acquire(DpResource resource, const DpTrainingTicket *ticket, uint32_t hz = 0);
  bool release(DpResource resource);
  bool powerOff();
  bool setPhy(DpLink link, DpDrive drive, const DpTrainingTicket *ticket);
};

} // namespace pianodp
