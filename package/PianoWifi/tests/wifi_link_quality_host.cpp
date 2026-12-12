/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WifiLinkQuality.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

using namespace pianowifi;

static void testLinkQuality()
{
  assert(linkQuality(false, -45) == -2);
  assert(linkQuality(true, 0) == -1);
  assert(linkQuality(true, -128) == -1);
  assert(linkQuality(true, -60) == 100);
  assert(linkQuality(true, -61) == 50);
  assert(linkQuality(true, -75) == 50);
  assert(linkQuality(true, -76) == 20);
  int weakest = 20;
  for (int rssi = -127; rssi < 0; ++rssi) {
    const int quality = linkQuality(true, rssi);
    assert(quality >= weakest && quality <= 100);
    weakest = quality;
  }
}

static void testBatchHistogram()
{
  RxBatchStats stats;
  assert(stats.finish(0) == 0 && stats.batches == 0);
  for (unsigned count = 1; count <= 64; ++count) {
    for (unsigned i = 1; i <= count; ++i)
      assert(stats.add(true) == (i == 64));
    assert(stats.finish(count) == 0);
    assert(stats.pending == 0 && stats.queued == 0);
  }
  assert(stats.batches == 64 && stats.largest == 64 && stats.drops == 0);
  const unsigned expected[] = {1, 2, 4, 8, 16, 32, 1};
  for (unsigned i = 0; i < 7; ++i) assert(stats.sizes[i] == expected[i]);
}

static void testBatchDrops()
{
  RxBatchStats stats;
  assert(!stats.add(true));
  assert(!stats.add(false));
  assert(!stats.add(true));
  assert(stats.finish(1) == 2);  // one allocation failure and one short submission
  assert(stats.drops == 2 && stats.largest == 3 && stats.sizes[1] == 1);
  assert(!stats.add(false));
  assert(stats.finish(0) == 1);  // entire batch refused
  assert(stats.drops == 3 && stats.pending == 0 && stats.queued == 0);
  assert(!stats.add(true));
  assert(stats.finish(1) == 0);  // subsequent successful batch
  assert(stats.drops == 3 && stats.batches == 3);
}

// Skywalk's interface counters (skywalkAccount; PianoWifiEthernet.cpp skywalkIn/skywalkOut): with IFCAP_SKYWALK the driver
// counts every packet and byte it handed up and every packet it sent; without it nothing (the input thread's sync counts).
struct IfCounters {
  uint64_t ipackets = 0, ibytes = 0, opackets = 0, calls = 0;
};

// The controller's three paths over the model: one frame in, a batch in (the family submitted `submitted` of its queued
// frames), one frame out.
static void frameIn(IfCounters &c, uint32_t caps, uint32_t bytes)
{
  skywalkAccount(caps, 1, bytes, [&c](uint32_t p, uint64_t b) { c.ipackets += p; c.ibytes += b; ++c.calls; });
}
static void batchIn(IfCounters &c, uint32_t caps, RxBatchStats &stats, unsigned submitted)
{
  skywalkAccount(caps, submitted, stats.submittedBytes(submitted), [&c](uint32_t p, uint64_t b) {
    c.ipackets += p;
    c.ibytes += b;
    ++c.calls;
  });
  stats.finish(submitted);
}
static void frameOut(IfCounters &c, uint32_t caps)
{
  skywalkAccount(caps, 1, 0, [&c](uint32_t p, uint64_t) { c.opackets += p; ++c.calls; });   // (the bytes out: the dequeue's)
}

static void testSkywalkCounters()
{
  assert(kIfcapSkywalk == 0x400 && skywalkOwesStats(kIfcapSkywalk) && skywalkOwesStats(kIfcapSkywalk | 0x3) &&
         !skywalkOwesStats(0) && !skywalkOwesStats(~kIfcapSkywalk));
  for (const uint32_t caps : {0u, kIfcapSkywalk | 0x1u}) {
    const bool owed = caps != 0;
    IfCounters c;
    frameIn(c, caps, 1514);
    frameIn(c, caps, 60);
    frameOut(c, caps);
    RxBatchStats stats;
    // a batch of three, the middle one refused before it was queued (no mbuf): two queued, both submitted
    stats.add(true, 1500);
    stats.add(false, 900);
    stats.add(true, 98);
    assert(stats.queuedBytes == 1598 && stats.submittedBytes(2) == 1598 && stats.submittedBytes(5) == 1598);
    batchIn(c, caps, stats, 2);
    assert(stats.queuedBytes == 0 && stats.pending == 0);
    // a batch of four queued of which the family submitted two: their share of the bytes
    for (int i = 0; i < 4; ++i) stats.add(true, 1000);
    assert(stats.submittedBytes(2) == 2000 && stats.submittedBytes(0) == 0);
    batchIn(c, caps, stats, 2);
    // nothing submitted: nothing counted, no call
    stats.add(true, 700);
    const uint64_t calls = c.calls;
    batchIn(c, caps, stats, 0);
    assert(c.calls == calls);
    frameOut(c, caps);
    if (owed) {
      assert(c.ipackets == 2 + 2 + 2 && c.ibytes == 1514 + 60 + 1598 + 2000 && c.opackets == 2 && c.calls == 6);
    } else {
      assert(c.ipackets == 0 && c.ibytes == 0 && c.opackets == 0 && c.calls == 0);
    }
  }
  // a whole batch of 64 full frames fits the KPI's 32-bit byte count
  RxBatchStats stats;
  for (unsigned i = 0; i < RxBatchStats::limit; ++i) stats.add(true, 1600);
  assert(stats.submittedBytes(RxBatchStats::limit) == 64ull * 1600 && stats.submittedBytes(RxBatchStats::limit) < UINT32_MAX);
}

int main()
{
  testLinkQuality();
  testBatchHistogram();
  testBatchDrops();
  testSkywalkCounters();
  std::puts("wifi_link_quality_host: 4 scenarios passed (signal tiers, histogram, batch drops and Skywalk counters)");
}
