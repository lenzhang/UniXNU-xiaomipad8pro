// SPDX-License-Identifier: BSD-2-Clause-Patent
// UfsCoreReset.h (W-671): the three resets below the host controller's own (HCE), which a host reset needs to give a link that holds:
// the device's reset pin, the controller core's reset in the GCC and the PHY brought up again. Written for UniXNU-piano; shared with
// the host harness (tests/). RootRecover.h calls them in Linux's order.
// Hardware spec (facts only, no code), Linux d9d5ae101a165f681bc870ee54938ac351a16634:
//   the pin     pinctrl-sm8750.c [215] UFS_RESET: output bit 0 of TLMM + 0xe3000; sm8750-xiaomi-piano.dts reset-gpios: active low;
//               ufs-qcom.c ufs_qcom_device_reset: 10 us low, 10 us after it
//   the core    gcc-sm8750.c GCC_UFS_PHY_BCR 0x77000 bit 0; ufs-qcom.c ufs_qcom_host_reset: 200 us held, 1 ms after it. It clears the
//               controller's registers and the PHY's. The branch clocks (CBCR), the GDSC and the SMMU's stream have registers of their
//               own outside it: Linux writes none of them again, nor does this.
//   the PHY     sm8750.dtsi 0x1d80000; phy-qcom-qmp-ufs.c: qmp_ufs_offsets_v6, sm8750_ufsphy_cfg (which registers are configuration, and
//               their order: serdes, tx, rx, tx2, rx2, pcs, pcs for HS-G5; rate B's one register is among the pcs ones),
//               qmp_ufs_power_off, qmp_ufs_power_on, qmp_ufs_phy_calibrate (SW_RESET, START, READY polled every 200 us for 10 ms)
// The values are not Linux's: they are those the boot firmware left on this tablet, read before the first reset (phySnapshot).
#ifndef NATIVE_UFS_CORE_RESET_H
#define NATIVE_UFS_CORE_RESET_H

#include <stdint.h>

namespace ufs_core_reset {

enum class Block : unsigned { Gcc, Phy, Tlmm };      // the pages at the addresses below
constexpr uint64_t kGccPage = 0x00100000ULL + 0x77000, kPhyBase = 0x01d80000ULL, kTlmmPage = 0x0f100000ULL + 0xe3000;
constexpr uint32_t kPhyBytes = 0x2000;
constexpr uint32_t kCoreBcr = 0x000, kCoreReset = 1U << 0;
constexpr uint32_t kCoreHeldUs = 200, kCoreSettleUs = 1000;
constexpr uint32_t kDevicePin = 0x000, kDevicePinHigh = 1U << 0, kDevicePinUs = 10;

constexpr uint16_t kSerdes[] = {
  0x110, 0x174, 0x03c, 0x09c, 0x120, 0x124, 0x0f4, 0x0f8, 0x0fc, 0x100, 0x140, 0x13c, 0x268, 0x088, 0x070, 0x074, 0x078, 0x26c,
  0x270, 0x274, 0x080, 0x084, 0x058, 0x05c, 0x028, 0x010, 0x014, 0x018, 0x278, 0x27c, 0x280, 0x020, 0x024, 0x050, 0x054 };
constexpr uint16_t kTx[] = {
  0x07c, 0x030, 0x034 };
constexpr uint16_t kRx[] = {
  0x0d4, 0x0dc, 0x0f0, 0x1cc, 0x0f4, 0x1d4, 0x054, 0x010, 0x024, 0x178, 0x1b4, 0x218, 0x21c, 0x220, 0x224, 0x228, 0x230, 0x234,
  0x248, 0x254, 0x258, 0x260, 0x264, 0x268, 0x26c, 0x270, 0x274, 0x27c, 0x280, 0x284, 0x288, 0x28c, 0x290, 0x294, 0x298, 0x29c,
  0x2a0, 0x2a8, 0x2ac, 0x2b0, 0x2b4, 0x2b8, 0x2bc, 0x2c0, 0x2c4, 0x028, 0x058, 0x0c4, 0x348, 0x380 };
constexpr uint16_t kPcs[] = {
  0x1fc, 0x1f4, 0x020, 0x02c, 0x030, 0x18c, 0x240, 0x244, 0x248, 0x24c, 0x074, 0x0bc, 0x12c, 0x220 };
struct Run { uint16_t base; const uint16_t *at; unsigned count; };
template <unsigned N> constexpr unsigned countOf (const uint16_t (&)[N]) { return N; }
constexpr Run kPhyRuns[] = {
  { 0x0000, kSerdes, countOf (kSerdes) }, { 0x1000, kTx, countOf (kTx) }, { 0x1200, kRx, countOf (kRx) },
  { 0x1800, kTx, countOf (kTx) }, { 0x1a00, kRx, countOf (kRx) }, { 0x0400, kPcs, countOf (kPcs) } };
constexpr unsigned kPhyRegisters = countOf (kSerdes) + 2 * (countOf (kTx) + countOf (kRx)) + countOf (kPcs);
// phy-qcom-qmp-pcs-ufs-v6.h, at the pcs block's 0x400; each one's bit 0 (phy-qcom-qmp.h).
constexpr uint32_t kPhyStart = 0x400, kPhyPower = 0x404, kPhySwReset = 0x408, kPhyReady = 0x5a8, kPhyBit = 1U << 0;
constexpr uint32_t kPhyPollUs = 200, kPhyReadyUs = 10000;

struct Io {
  bool mapped = false;
  uint32_t (*read) (Block, uint32_t) = nullptr;
  void (*write) (Block, uint32_t, uint32_t) = nullptr;
  void (*delayUs) (uint32_t) = nullptr;
};
struct PhySnapshot { bool ok = false; uint8_t value[kPhyRegisters] = {}; };

// A write that has arrived when this returns.
inline void update (const Io &io, Block block, uint32_t offset, uint32_t bit, bool set)
{
  const uint32_t value = io.read (block, offset);
  io.write (block, offset, set ? value | bit : value & ~bit);
  (void) io.read (block, offset);
}

// The boot firmware's configuration, with the PHY powered. False: not mapped, off, or not the byte registers this PHY has.
inline bool phySnapshot (const Io &io, PhySnapshot &snapshot)
{
  snapshot.ok = false;
  if (!io.mapped || !(io.read (Block::Phy, kPhyPower) & kPhyBit)) return false;
  unsigned n = 0;
  for (const Run &run : kPhyRuns)
    for (unsigned i = 0; i < run.count; ++i) {
      const uint32_t value = io.read (Block::Phy, run.base + run.at[i]);
      if (value > 0xff) return false;
      snapshot.value[n++] = static_cast<uint8_t> (value);
    }
  return snapshot.ok = true;
}

inline void devicePulse (const Io &io)
{
  update (io, Block::Tlmm, kDevicePin, kDevicePinHigh, false);
  io.delayUs (kDevicePinUs);
  update (io, Block::Tlmm, kDevicePin, kDevicePinHigh, true);
  io.delayUs (kDevicePinUs);
}

// The controller stopped (HCE 0) and nobody at its registers until this returns.
inline void corePulse (const Io &io)
{
  update (io, Block::Gcc, kCoreBcr, kCoreReset, true);
  io.delayUs (kCoreHeldUs);
  update (io, Block::Gcc, kCoreBcr, kCoreReset, false);
  io.delayUs (kCoreSettleUs);
}

// After the core reset: powered down and up, the configuration, out of its soft reset, started. False: not ready in 10 ms. The soft reset
// is asserted here as well (Linux finds it asserted after the core reset): the configuration is never written to a running PHY.
inline bool phyStart (const Io &io, const PhySnapshot &snapshot)
{
  update (io, Block::Phy, kPhyPower, kPhyBit, false);
  update (io, Block::Phy, kPhyPower, kPhyBit, true);
  update (io, Block::Phy, kPhySwReset, kPhyBit, true);
  unsigned n = 0;
  for (const Run &run : kPhyRuns)
    for (unsigned i = 0; i < run.count; ++i) io.write (Block::Phy, run.base + run.at[i], snapshot.value[n++]);
  update (io, Block::Phy, kPhySwReset, kPhyBit, false);
  update (io, Block::Phy, kPhyStart, kPhyBit, true);
  for (uint32_t us = 0;; us += kPhyPollUs) {
    if (io.read (Block::Phy, kPhyReady) & kPhyBit) return true;
    if (us >= kPhyReadyUs) return false;
    io.delayUs (kPhyPollUs);
  }
}

}  // namespace ufs_core_reset

#endif  // NATIVE_UFS_CORE_RESET_H
