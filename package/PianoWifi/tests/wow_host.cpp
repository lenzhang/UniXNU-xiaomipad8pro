// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <array>
#include <cassert>
#include <cstdio>
#include <memory>
#include "WifiDp.h"
#include "WifiLink.h"
#include "WifiMhi.h"
#include "WifiNet.h"
#include "WifiRxPool.h"

using namespace pianowifi;

namespace {

template <size_t N>
void expectWords(const uint8_t *message, uint32_t bytes, const uint32_t (&words)[N])
{
  assert(bytes == N * sizeof(uint32_t));
  for (uint32_t i = 0; i < N; ++i) assert(wmiGet(message, i) == words[i]);
}

void testWire()
{
  uint8_t message[48] = {};
  auto bytes = wowEnable(message, sizeof message);
  expectWords(message, bytes, {0x13004, 0x007b000c, 1, 0, 0});
  bytes = wowHostWake(message, sizeof message);
  expectWords(message, bytes, {0x13005, 0x007c0004, 0});
  bytes = wowWakeEvent(message, sizeof message, 3, 8, true);
  expectWords(message, bytes, {0x13003, 0x008d000c, 3, 1, 0x100});
  bytes = wowWakeEvent(message, sizeof message, 3, 8, false);
  expectWords(message, bytes, {0x13003, 0x008d000c, 3, 0, 0x100});
  bytes = wowKeepalive(message, sizeof message, 3, true);
  expectWords(message, bytes, {0x1c005, 0x00830010, 3, 1, 1, 30, 0x00840010, 0, 0, 0, 0});
  bytes = wowKeepalive(message, sizeof message, 3, false);
  expectWords(message, bytes, {0x1c005, 0x00830010, 3, 1, 1, 0, 0x00840010, 0, 0, 0, 0});
  assert(!wowWakeEvent(message, sizeof message, 3, 32, true));
  assert(!wowEnable(message, 19));
  assert(!wowKeepalive(message, 43, 3, true));
  assert(!wowHostWake(message, 11));

  WmiWriter w;
  // Build the base service-ready bitmap independently of the kext's parser.
  uint8_t ready[512];
  wmiBegin(w, ready, sizeof ready, kWmiEvtServiceReady);
  wmiStruct(w, kWmiTagServiceReadyEvent, 30);
  auto *bitmap = wmiStruct(w, kWmiTagArrayUint32, 32);
  wmiPut(bitmap, 3, 2); // service 13 = raw word 3, bit 1
  wmiPut(bitmap, 7, 2); // service 29 = raw word 7, bit 1
  WmiServiceReady caps;
  assert(wmiParseServiceReady(caps, ready + 4, wmiEnd(w) - 4));
  assert(wmiServiceBit(caps, {}, kWowService) && wmiServiceBit(caps, {}, kWowKeepaliveService));
}

void control(Link &link, uint16_t id)
{
  uint8_t frame[12];
  htcHeader(frame, 0, 4, 0, 0);
  wmiPut(frame + 8, 0, id);
  linkReceive(link, frame, sizeof frame, 0);
}

void wakeEvent(Link &link, uint32_t reason, bool truncated = false)
{
  uint8_t frame[48];
  WmiWriter w;
  wmiBegin(w, frame + 8, sizeof frame - 8, 0x13001);
  wmiPut(wmiStruct(w, 999, 1), 0, 123);  // an optional TLV unknown to this host
  wmiPut(wmiStruct(w, 49, 5), 2, reason); // one extension word
  const uint32_t bytes = wmiEnd(w) - (truncated ? 4 : 0);
  htcHeader(frame, 1, bytes, 0, 0);
  linkReceive(link, frame, bytes + 8, 0);
}

void testReply()
{
  auto link = std::make_unique<Link>();
  link->step = kLinkHandOff;
  link->endpoint = 1;
  htcBegin(link->htc);
  link->htc.ep[1].used = true;
  control(*link, 6);
  assert(link->wow.suspend == WowReply::None);
  link->wow.suspend = WowReply::Waiting;
  control(*link, 7);
  assert(link->wow.suspend == WowReply::Nack);
  control(*link, 6); // delayed answer from outside the retry window
  assert(link->wow.suspend == WowReply::Nack);
  link->wow.suspend = WowReply::Waiting;
  control(*link, 6);
  assert(link->wow.suspend == WowReply::Complete);
  wakeEvent(*link, 4);
  assert(!link->wow.woke);
  link->wow.waitingForWake = true;
  wakeEvent(*link, 4, true);
  assert(!link->wow.woke && link->badMessages == 1);
  wakeEvent(*link, 3);
  assert(link->wow.woke && wowWakeLostLink(link->wow.reason));
  assert(wowWakeLostLink(24));
  assert(wowWakeNeedsKeys(5) && !wowWakeNeedsKeys(999) && !wowWakeLostLink(999));
}

struct Packet {
  uint32_t releases = 0;
  static void release(void *packet) { assert(++static_cast<Packet *>(packet)->releases == 1); }
};

struct RadioModel {
  Link link;
  Dp dp;
  NetQueue queued;
  RxPacketPool rx;
  Packet pendingTx, parkedTx, loanToStack, loanToRetire, rxPosted, previousRx, rxSpare;
  bool stackOwnsLoan = false;
  std::array<WowStep, 20> ran = {};
  unsigned stages = 0;
  bool firmwareBusy = false, nackOnce = false, apLost = false, staleKeys = false, joining = false, fenced = false;
  bool releaseDdrRefused = false;
  bool masked = false, rail = true, ddr = true, associated = true, keys = true, apReceipt = false;
  uint32_t mhiState = kStateM0, writes = 0, naps = 0, retained = 0, cold = 0;
  uint32_t generation = 13, sequence = 0xfefe;
  MhiIo mhi{this, [](void *ctx, uint32_t reg) {
    const auto &m = *static_cast<RadioModel *>(ctx);
    return reg == kMhiStatus ? m.mhiState << kMhiStateShift : 0;
  }, [](void *ctx, uint32_t reg, uint32_t value) {
    auto &m = *static_cast<RadioModel *>(ctx);
    assert(reg == kMhiCtrl && m.masked);
    const uint32_t next = value >> kMhiStateShift;
    assert((m.mhiState == kStateM0 && next == kStateM3) || (m.mhiState == kStateM3 && next == kStateM0 && m.ddr));
    m.mhiState = next;
    ++m.writes;
  }};

  RadioModel()
  {
    htcBegin(link.htc);
    link.step = kLinkHandOff;
    link.endpoint = 1;
    link.htc.ep[1].used = true;
    dp.programmed = dp.txReady = true;
    dp.txFreeCount = kDpTxBuffers - 1;
    dp.txFreeHead = 1;
    dp.txFree[0] = 0;
    dp.txUnpublished = 1;
    dp.tx[0].busy = true;
    dp.tx[0].mapped = true;
    dp.tx[0].owner = &pendingTx;
    dp.txFreePacket = Packet::release;
    assert(netQueuePut(queued, &parkedTx, 60, false));
    assert(netQueueReserve(queued, 7));
    rx.posted[1] = {&loanToStack, nullptr, 1};
    rx.spare[0] = {&previousRx, nullptr, 2};
    rx.spareCount = 1;
    assert(rx.replaceForLoan(1, 60, 1, [](const auto &) { return true; },
                             [&](const auto &p) { rx.posted[1] = p; }, [](bool) {}));
    rx.drainRetired([&](const auto &loan) { stackOwnsLoan = loan.packet == &loanToStack; });
    assert(stackOwnsLoan && !loanToStack.releases);
    rx.posted[0] = {&loanToRetire, nullptr, 1};
    rx.spare[0] = {&rxPosted, nullptr, 2};
    rx.spareCount = 1;
    assert(rx.replaceForLoan(0, 60, 1, [](const auto &) { return true; },
                             [&](const auto &p) { rx.posted[0] = p; }, [](bool) {}));
    rx.spare[0] = {&rxSpare, nullptr, 3};
    rx.spareCount = 1;
  }

  WowStep step(WowStep s, WowStep fail)
  {
    ran[stages++] = s;
    if (s == fail) {
      ++naps;  // the model has withheld this stage's completion through its deadline
      return s;
    }
    switch (s) {
    case WowStep::Drain:
      netQueueRelease(queued, queued.reservation);
      dp.txUnpublished = 0;        // producer doorbell is visible before TX returns
      if (dp.tx[0].busy) dpReturnTx(dp, 0);
      assert(dpTxIdle(dp));
      rx.drainRetired([](const auto &loan) { Packet::release(loan.packet); });
      break;
    case WowStep::SuspendAck:
      link.wow.suspend = WowReply::Waiting;
      if (firmwareBusy || nackOnce) {
        control(link, 7);
        ++naps;
        assert(link.wow.suspend == WowReply::Nack);
        if (firmwareBusy) return WowStep::FirmwareRefused;
        link.wow.suspend = WowReply::Waiting;
      }
      control(link, 6);
      assert(link.wow.suspend == WowReply::Complete);
      break;
    case WowStep::InterruptMask:
      assert(dpTxIdle(dp) && rx.retiredCount == 0 && !queued.reservation);
      masked = true;
      break;
    case WowStep::M3:
      assert(mhiPowerTransition(mhi, 0, kStateM0, kStateM3, true));
      assert(!mhiPowerTransition(mhi, 0, kStateM0, kStateM3));
      break;
    case WowStep::DdrDrop:
      assert(mhiState == kStateM3 && rail);
      ddr = releaseDdrRefused;
      break;
    case WowStep::DdrRestore:
      assert(mhiState == kStateM3 && rail && masked);
      ddr = true;
      break;
    case WowStep::M0:
      assert(mhiPowerTransition(mhi, 0, kStateM3, kStateM0));
      break;
    case WowStep::InterruptRestore:
      assert(mhiState == kStateM0 && ddr);
      masked = false;
      break;
    case WowStep::HostWake:
      assert(!masked && mhiState == kStateM0);
      link.wow.waitingForWake = true;
      wakeEvent(link, apLost ? 1u : staleKeys ? 5u : kWowWakeUnspecified);
      assert(link.wow.woke);
      if (wowWakeLostLink(link.wow.reason)) return WowStep::AccessPoint;
      if (wowWakeNeedsKeys(link.wow.reason)) return WowStep::Keys;
      break;
    case WowStep::Validate:
      assert(associated && keys);
      apReceipt = true;
      break;
    default:
      break;
    }
    return WowStep::Count;
  }

  void reset()
  {
    assert(rail && !loanToStack.releases);
    // Repeated cleanup before a confirmed hardware fence frees no DMA owner.
    if (dp.tx[0].busy) assert(!pendingTx.releases);
    assert(!rxPosted.releases && !rxSpare.releases);
    rail = associated = keys = false;
    fenced = true;
    dpReleaseTxAfterFence(dp);
    dpReleaseTxAfterFence(dp);
    rx.releaseAfterFence(Packet::release);
    rx.releaseAfterFence(Packet::release);
    netQueueRelease(queued, queued.reservation);
    while (netQueueCount(queued)) Packet::release(netQueueTake(queued).packet);
    assert(pendingTx.releases == 1 && parkedTx.releases == 1);
    assert(loanToRetire.releases == 1 && rxPosted.releases == 1 && previousRx.releases == 1 && rxSpare.releases == 1);
    assert(stackOwnsLoan && !loanToStack.releases);
  }

  WowStep cycle(WowStep fail = WowStep::Count)
  {
    stages = 0;
    apReceipt = false;
    link.wow = {};
    const auto run = [&](WowStep s) { return step(s, fail); };
    auto result = joining ? WowStep::Admission : wowRun(kWowSuspendSteps, run);
    if (result == WowStep::Count) result = wowRun(kWowResumeSteps, run);
    if (result == WowStep::Count) ++retained;
    else {
      ++cold;
      reset();
    }
    return result;
  }
};

void testCycles()
{
  auto retained = std::make_unique<RadioModel>();
  retained->nackOnce = true;
  assert(retained->cycle() == WowStep::Count);
  assert(retained->naps == 1 && retained->writes == 2);
  assert(retained->cycle() == WowStep::Count);
  assert(retained->writes == 4 && retained->retained == 2 && !retained->cold && !retained->fenced);
  assert(retained->apReceipt && retained->associated && retained->keys && retained->rail);
  assert(retained->generation == 13 && retained->sequence == 0xfefe && netQueueCount(retained->queued) == 1);
  auto voteHeld = std::make_unique<RadioModel>();
  voteHeld->releaseDdrRefused = true;
  assert(voteHeld->cycle() == WowStep::Count && voteHeld->retained == 1);
  for (auto fail : kWowSuspendSteps) {
    if (fail == WowStep::DdrDrop) continue; // a failed optional drop keeps the floor
    auto model = std::make_unique<RadioModel>();
    assert(model->cycle(fail) == fail && model->naps == 1 && model->cold == 1 && model->fenced);
    assert(model->ran[model->stages - 1] == fail);
  }
  for (auto fail : kWowResumeSteps) {
    auto model = std::make_unique<RadioModel>();
    assert(model->cycle(fail) == fail && model->naps == 1 && model->cold == 1 && model->fenced);
    assert(model->ran[model->stages - 1] == fail);
  }
  auto joining = std::make_unique<RadioModel>();
  joining->joining = true;
  assert(joining->cycle() == WowStep::Admission && !joining->stages && joining->cold == 1);
  auto refused = std::make_unique<RadioModel>();
  refused->firmwareBusy = true;
  assert(refused->cycle() == WowStep::FirmwareRefused && !refused->writes);
  auto lost = std::make_unique<RadioModel>();
  lost->apLost = true;
  assert(lost->cycle() == WowStep::AccessPoint && !lost->apReceipt);
  auto rekey = std::make_unique<RadioModel>();
  rekey->staleKeys = true;
  assert(rekey->cycle() == WowStep::Keys && !rekey->apReceipt);
}

}  // namespace

int main()
{
  testWire();
  testReply();
  testCycles();
  std::puts("wow_host: wire, handshake, repeated retention and every stage's cold-fence checks passed");
}
