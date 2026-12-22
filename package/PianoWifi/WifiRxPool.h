// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiHw.h"

namespace pianowifi {

constexpr uint32_t kRxSpareHigh = 128, kRxSpareLow = 64, kRxLoanBatch = 64;

struct RxPacketPage {
  void *packet = nullptr;
  uint8_t *data = nullptr;
  uint64_t pa = 0;
};

struct RxPacketLoan {
  void *packet = nullptr;
  uint64_t attachment = 0;
  uint32_t length = 0;
};

// Pages already transferred to the stack are ordinary native mbufs. Neither
// the DMA map nor the pool has a reference once a loan is handed up.
struct RxPacketPool {
  RxPacketPage posted[kRxRefillEntries - 1];
  bool bank[kRxRefillEntries - 1] = {};
  RxPacketPage spare[kRxSpareHigh];
  RxPacketLoan retired[kRxLoanBatch];
  uint32_t spareCount = 0, retiredCount = 0;

  RxPacketPage takeSpare()
  {
    if (!spareCount) return {};
    const RxPacketPage page = spare[--spareCount];
    spare[spareCount] = {};
    return page;
  }

  bool needsRefill() const { return spareCount <= kRxSpareLow; }

  template <class Allocate>
  bool refill(Allocate allocate)
  {
    if (!needsRefill()) return false;
    while (spareCount < kRxSpareHigh) {
      const RxPacketPage page = allocate();
      if (!page.packet) break;
      spare[spareCount++] = page;
    }
    return true;
  }

  template <class Return>
  void drainRetired(Return returnPacket)
  {
    for (uint32_t i = 0; i < retiredCount; ++i) {
      const RxPacketLoan loan = retired[i];
      retired[i] = {};
      returnPacket(loan);
    }
    retiredCount = 0;
  }

  // Install takes ownership of a spare. The old page becomes retired until
  // the caller synchronizes the unmap. An arena slot has no mbuf to retire.
  template <class Prepare, class Install, class Unmap>
  bool replaceForLoan(uint32_t buffer, uint32_t length, uint64_t attachment,
                      Prepare prepare, Install install, Unmap unmap)
  {
    if (!spareCount || retiredCount == kRxLoanBatch) return false;
    const RxPacketPage old = posted[buffer];
    if (old.packet && !prepare(old)) return false;
    const bool oldBank = bank[buffer];
    install(takeSpare());
    if (!old.packet) return false;
    unmap(oldBank);
    retired[retiredCount++] = {old.packet, attachment, length};
    return true;
  }

  template <class Release>
  void releaseAfterFence(Release release)
  {
    for (auto &page : posted) {
      if (page.packet) release(page.packet);
      page = {};
    }
    while (spareCount) release(takeSpare().packet);
    drainRetired([&](const RxPacketLoan &loan) { release(loan.packet); });
  }
};

}  // namespace pianowifi
