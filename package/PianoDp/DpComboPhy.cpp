// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpComboPhy.h"
#include "UsbHostHw.h"

namespace pianodp {
namespace {

using pianousbhost::kQmp;
static_assert(piano_dp_qmp_dp_com == 0 && piano_dp_qmp_serdes == kQmpDpSerdes &&
              piano_dp_qmp_tx_a == kQmpDpTxA && piano_dp_qmp_tx_b == kQmpDpTxB &&
              piano_dp_qmp_dp_phy == kQmpDpPhy && piano_dp_qmp_vco_div == kDpPhyVcoDiv);
constexpr uint64_t kPhy = kQmp + kQmpDpPhy;
constexpr uint64_t kSerdes = kQmp + kQmpDpSerdes;
constexpr uint32_t kPhyAuxPower = kPdPwrdn | kPdAux | kPdPll | kPdClamp;
// SM8750 uses the v8 serdes/TX layout with the v4 DP PHY programming model.
constexpr uint32_t kSerdesBias = 0x0dc, kSerdesResetSm = 0x118;
constexpr uint32_t kPhyIrqMask = 0x54, kPhyLaneCtl01 = 0x78, kPhyLaneCtl23 = 0x9c;
constexpr uint32_t kTxBias = 0x54, kTxHighZ = 0x58, kTxPolarity = 0x5c, kTxCursorMux = 0x20;
constexpr uint64_t kTxBanks[] = {kQmp + kQmpDpTxA, kQmp + kQmpDpTxB};

constexpr uint32_t resourceBit(DpResource resource) { return 1u << unsigned(resource); }

// The QMP block's registers are 8 bits wide, and on SM8750 a 32-bit load returns that byte in all four byte lanes (every D1
// survey: DP_COM mode 01010101, typec 02020202, DP PHY pd_ctl 78787878; PianoUsbHost's bring-up: PCS_STATUS1 49494949). A store
// keeps the low byte. Read-backs compare that byte only, as Linux's qmp-combo tests its QMP words through masks. A full-word
// compare never matched on the tablet (S36p28b 2026-12-13: the PD_CTL check refused the route).
constexpr bool qmpIs(uint32_t word, uint32_t value) { return word != UINT32_MAX && (word & 0xff) == (value & 0xff); }

template <typename T>
void program(const DpMmioOps &io, uint64_t base, const T &words)
{
  for (const auto &word : words) io.write(base + word.offset, word.value);
}

} // namespace

bool DpComboPhy::acquire(DpResource resource, const DpTrainingTicket *ticket, uint32_t hz)
{
  auto &io = ops_.mmio;
  if (ticket && !ticket->current()) return false;
  acquired_ |= resourceBit(resource);
  if (!ops_.acquire(io.context, resource, hz)) return false;
  for (unsigned i = 0; i <= 20; ++i) {
    if (ticket && !ticket->current()) return false;
    if (ops_.ready(io.context, resource)) return true;
    if (i != 20) io.delay(500);
  }
  return false;
}

bool DpComboPhy::release(DpResource resource)
{
  if (!(acquired_ & resourceBit(resource))) return true;
  if (!ops_.release(ops_.mmio.context, resource)) return false;
  acquired_ &= ~resourceBit(resource);
  return true;
}

// A lease covers begin through end, including rollback after a failed checkpoint.
bool DpComboPhy::begin(unsigned level, const PinInfo &pin, bool reversed, const DpTrainingTicket *ticket)
{
  auto &io = ops_.mmio;
  if (level <= 1 || !pin.supported || (ticket && !ticket->current()) || !io.valid() || !ops_.phy || !ops_.phyReady ||
      !ops_.acquire || !ops_.ready || !ops_.release) return fail("route not usable (pin, ticket or provider)");

  reversed_ = reversed;
  if (!ops_.phy(io.context, true, pin.lanes, reversed)) return fail("the port's owner has no PHY for the display");
  shared_ = true;
  if (!acquire(DpResource::AuxClocks, ticket)) return fail("DP AUX clocks, MMCX vote or DP controller reset not ready");
  if (ticket && !ticket->current()) return fail("the route went away");
  io.write(kPhy + kDpPhyPdCtl, kPhyAuxPower | kPdPsr);
  phyOn_ = true;
  io.write(kPhy + kDpPhyMode, reversed ? 0x4c : 0x5c);
  io.write(kSerdes + kSerdesBias, 0x17);
  program(io, kPhy, piano_dp_qmp_aux_dp_phy);
  io.write(kPhy + kPhyIrqMask, 0x1f);
  if (!qmpIs(io.read(kPhy + kDpPhyPdCtl), kPhyAuxPower | kPdPsr)) return fail("DP PHY PD_CTL read-back");

  __atomic_store_n(&mode_, pin.qmpMode, __ATOMIC_RELEASE);
  failure_ = nullptr;
  return true;
}

bool DpComboPhy::powerOff()
{
  auto &io = ops_.mmio;
  if (phyOn_ && !ops_.phyReady(io.context)) return failRestore("QMP clocks gone before the DP PHY power-off");
  if (link_.lanes) {
    for (uint64_t tx : kTxBanks) {
      io.write(tx + piano_dp_qmp_tx_swing, 0);
      io.write(tx + piano_dp_qmp_tx_pre_emphasis, 0);
    }
  }
  if (phyOn_) {
    io.write(kPhy + kDpPhyPdCtl, kPdPoweredOff);
    if (!qmpIs(io.read(kPhy + kDpPhyPdCtl), kPdPoweredOff)) return failRestore("DP PHY PD_CTL power-off read-back");
  }
  if (ops_.pllRail && !ops_.pllRail(io.context, false)) return failRestore("DP PLL rail not released");
  phyOn_ = false;
  link_ = {};
  return true;
}

bool DpComboPhy::end()
{
  auto &io = ops_.mmio;
  if (!release(DpResource::LinkClocks)) return failRestore("DP link clocks not released");
  if (!powerOff()) return false;

  if (!release(DpResource::AuxClocks)) return failRestore("DP AUX clocks or the MMCX vote not released");
  if (shared_) ops_.phy(io.context, false, 0, false);
  shared_ = false;
  __atomic_store_n(&mode_, uint8_t(DpComboMode::UsbOnly), __ATOMIC_RELEASE);
  __atomic_clear(&leased_, __ATOMIC_RELEASE);
  restoreFailure_ = nullptr;
  return true;
}

bool DpComboPhy::setPhy(DpLink link, DpDrive drive, const DpTrainingTicket *ticket)
{
  DpQmpPhySettings settings;
  if ((ticket && !ticket->current()) || !validDpLaneCount(link.lanes) || !lookupDpQmpPhy(link.rateKhz, drive, settings) ||
      link.lanes > (mode() == DpComboMode::Usb3PlusDp2Lane ? 2u : 4u)) return false;

  auto &io = ops_.mmio;
  if (link.rateKhz != link_.rateKhz || link.lanes != link_.lanes) {
    if (link_.lanes) {
      if (!release(DpResource::LinkClocks) || !powerOff()) return false;
    }

    const uint32_t pair = reversed_ ? kPdLane01 : kPdLane23;
    if (ops_.pllRail && !ops_.pllRail(io.context, link.rateKhz == kDpHbr3Khz)) return false;
    io.write(kPhy + kDpPhyPdCtl, kPhyAuxPower | (link.lanes == 4 ? kPdLane01 | kPdLane23 : pair));
    phyOn_ = true;
    io.write(kPhy + kDpPhyCfg1, 0x0f);
    io.write(kPhy + kPhyLaneCtl01, 5);
    io.write(kPhy + kPhyLaneCtl23, 5);
    io.write(kPhy + kDpPhyVcoDiv, settings.rate->vco_div);

    program(io, kSerdes, piano_dp_qmp_serdes_common);
    for (unsigned i = 0; i < settings.rate->serdes_count; ++i) {
      const auto &word = settings.rate->serdes[i];
      io.write(kSerdes + word.offset, word.value);
    }
    for (uint64_t tx : kTxBanks) program(io, tx, piano_dp_qmp_tx_shared);

    // Start the PLL, synchronize the DP PHY, then enable its lane drivers.
    constexpr uint8_t cfgStart[] = {0x01, 0x05, 0x01, 0x09};
    for (uint8_t cfg : cfgStart) io.write(kPhy + kDpPhyCfg, cfg);
    io.write(kSerdes + kSerdesResetSm, 0x20);
    if (!io.waitSet(kSerdes + kSerdesCReadyStatus, kCReady, 500, 20, ticket) ||
        !io.waitSet(kSerdes + kSerdesCmnStatus, kCmnFreqDone, 500, 20, ticket) ||
        !io.waitSet(kSerdes + kSerdesCmnStatus, kCmnPllLocked, 500, 20, ticket)) return false;

    io.write(kPhy + kDpPhyCfg, 0x19);
    if (!io.waitSet(kPhy + kDpPhyStatus, kPhyTsyncDone | kPhyReady, 500, 20, ticket)) return false;

    for (unsigned bank = 0; bank < 2; ++bank) {
      const bool active = link.lanes == 4 || bank == unsigned(!reversed_);
      const uint32_t bias = active ? (link.lanes == 1 ? 0x3e : 0x3f) : 0x15;
      const uint32_t highZ = active && link.lanes == 1 ? 0x13 : 0x10;
      io.write(kTxBanks[bank] + kTxHighZ, highZ);
      io.write(kTxBanks[bank] + kTxBias, bias);
    }
    io.write(kPhy + kDpPhyCfg, 0x18);
    io.delay(2000);
    if (ticket && !ticket->current()) return false;
    io.write(kPhy + kDpPhyCfg, 0x19);
    if (!io.waitSet(kPhy + kDpPhyStatus, kPhyReady, 500, 20, ticket)) return false;

    for (uint64_t tx : kTxBanks) io.write(tx + kTxPolarity, 0x0a);
    if (!acquire(DpResource::LinkClocks, ticket, settings.rate->link_clk_hz)) return false;
    link_ = link;
  }

  if (ticket && !ticket->current()) return false;
  for (uint64_t tx : kTxBanks) {
    io.write(tx + piano_dp_qmp_tx_swing, settings.swing | kTxCursorMux);
    io.write(tx + piano_dp_qmp_tx_pre_emphasis, settings.preemphasis | kTxCursorMux);
  }
  return true;
}

} // namespace pianodp
