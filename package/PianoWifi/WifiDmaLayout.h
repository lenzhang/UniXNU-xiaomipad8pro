// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiBa.h"
#include "WifiChannels.h"
#include "WifiConnMonitor.h"
#include "WifiDp.h"
#include "WifiRddm.h"
#include "WifiSmmuWindow.h"
#include "WifiSta.h"

namespace pianowifi {

constexpr uint32_t kTxIovaPages = 2 * kDpTxBuffers;
constexpr uint32_t kRxIovaPages = 2 * (kRxRefillEntries - 1);

constexpr uint32_t packetIovaBytes(uint32_t level, uint32_t l8)
{
  return level >= 8 && (l8 & kL8Rings) ? (kTxIovaPages + kRxIovaPages) * iova::kPageBytes : 0;
}

struct DmaConfig {
  uint32_t level = 0;
  uint32_t imageSegments = 0, phyBytes = 0, auxBytes = 0;
  bool crashDump = false, msiSink = false, mode = false, rx = false, dp = false, reoPool = false, awdl = false;
};

// AWDL TX DMA slot pools (only allocated when piano-wifi-awdl=1):
//   M1 management/action: 4 * 2 KiB = 8 KiB
//   M2 off-channel / multicast data: 16 * 2 KiB = 32 KiB
constexpr uint32_t kAwdlMgmtTxSlots = 4u, kAwdlMgmtTxSlotBytes = 2048u;
constexpr uint32_t kAwdlDataTxSlots = 16u, kAwdlDataTxSlotBytes = 2048u;

// Captured WLFW requests for WCN7860 (docs/drivers/wifi.md, seventh round).
// Firmware chooses its regions after MHI starts. If they don't fit, WLFW can ask for smaller pieces or refuse startup.
constexpr uint32_t kDmaHostDdrBytes = 7232u << 10;
constexpr uint32_t kDmaCalDbBytes = 4048u << 10;
constexpr uint32_t kDmaLpassBytes = 4u << 10;

inline uint32_t dmaWindowBytes(const DmaConfig &c)
{
  if (c.level < 4 || !c.imageSegments || c.imageSegments > kMhiMaxSegments) return 0;
  // These allocations occur first, in order, with a 2 MiB-aligned base and no allocation larger than 512 KiB.
  uint64_t bytes = 0;
  auto place = [&](uint32_t size, uint32_t count = 1) {
    const uint64_t alignment = arenaAlign(size);
    for (uint32_t i = 0; i < count; ++i) bytes = ((bytes + alignment - 1) & ~(alignment - 1)) + size;
  };
  place(kMhiSblBytes);
  place(kMhiSegBytes, c.imageSegments);
  place(4096);   // BHIe vector table
  place(kMhiContextBytes);
  if (c.crashDump) {
    place(kRddmSegBytes, (kRddmBytes + kRddmSegBytes - 1) / kRddmSegBytes);
    place(kRddmTableBytes);
  }
  if (c.msiSink) place(4096);
  if (c.level >= 5) {
    place(kIpcrElements * kMhiElement, 2);
    place(kIpcrBufferBytes, kIpcrRxBuffers + kIpcrOutBuffers);
  }

  // WLFW regions may arrive in a different order and the calibration DB can be carved at the tail.
  // HTT, DP and station allocations also have several relative orders. Charge each for worst-case alignment.
  auto charge = [&](uint32_t size, uint32_t count = 1) {
    if (size) bytes += (uint64_t(size) + arenaAlign(size) - 1) * count;
  };
  if (c.level >= 5) {
    charge(kDmaHostDdrBytes);
    charge(kDmaCalDbBytes);
    charge(kDmaLpassBytes);
    charge(kWlfwChunkLimit);   // allow an extra region of the size WLFW can ask for on retry
    charge(c.phyBytes);
    charge(c.auxBytes);
  }
  if (c.level >= 6 && c.mode) {
    const uint32_t mask = c.rx ? kCePipeMaskWithHtt : kCePipeMaskLevel6;
    uint32_t rings = 0;
    for (const CeHostPipe &p : kCeHostPipes) {
      if (!(mask & (1u << p.pipe))) continue;
      if (p.srcEntries) {
        ++rings;
        charge(p.srcEntries * kCeSrcDescWords * 4);
      }
      if (p.dstEntries) {
        rings += 2;
        charge(p.dstEntries * kCeDstDescWords * 4);
        charge(p.dstEntries * kCeStatusDescWords * 4);
        charge(p.bufferBytes, p.dstEntries - kCeDstKeepFree);
      }
    }
    charge(rings * 4);
    charge(kCeSendBufferBytes, kCeSendBuffers);
    if (c.rx) {
      charge(4 * 2 * kHttRings);
      charge(kRxRefillEntries * kRxBufEntryWords * 4);
      charge(kRxMacBufEntries * kRxBufEntryWords * 4, kRxRadios);
      charge(kRxErrDstEntries * kRxDmaDstEntryWords * 4);
      charge(kRxMonStatusEntries * kRxBufEntryWords * 4, kRxRadios);
      charge(kRxBufferBytes, kRxRefillEntries - 1 + kRxRadios * (kRxMonStatusEntries - 1));
    }
    if (c.level >= 7) {
      charge(kAssocFrameBytes, kAssocFrameBuffers);
      charge(stadetail::kStaReoqBytes, 2);
      if (c.reoPool) charge(kReoPoolBytes);
    }
    if (c.level >= 8) {
      charge(kConnProbeTries * kConnApProbeBytes);
      charge(kSaQuerySlotBytes);   // wifi-sa-query: the SA Query response's frame
      if (c.awdl) {
        charge(kAwdlMgmtTxSlotBytes, kAwdlMgmtTxSlots);   // piano-wifi-awdl=1: PSF/MIF/Action WMI_MGMT_TX pool
        charge(kAwdlDataTxSlotBytes, kAwdlDataTxSlots);   // piano-wifi-awdl=1: M2 off-channel Data TX pool (32 KiB)
      }
      if (c.rx && c.dp) {
        charge(9 * 4);
        charge(kDpTclEntries * kDpTclEntryWords * 4);
        charge(kDpTxCompEntries * kDpWbmEntryWords * 4);
        charge(kDpReoEntries * kDpReoEntryWords * 4);
        charge(kDpReoExcEntries * kDpReoEntryWords * 4);
        charge(kDpRelEntries * kDpWbmEntryWords * 4);
        charge(kDpIdleEntries * kDpIdleEntryWords * 4);
        charge(kDpReoCmdEntries * kDpReoCmdEntryWords * 4);
        charge(kDpReoStatusEntries * kDpReoStatusEntryWords * 4);
        charge(kDpLinkReturnEntries * kDpWbmEntryWords * 4);
        charge((kDpIdleEntries - 1) * kDpLinkDescBytes);
        charge(kDpTxBufferBytes, kDpTxBuffers);
      }
    }
  }
  bytes = (bytes + kIovaBlockBytes - 1) & ~uint64_t(kIovaBlockBytes - 1);
  return bytes <= (1u << 30) - kIovaWindowBase ? uint32_t(bytes) : 0;
}

}  // namespace pianowifi
