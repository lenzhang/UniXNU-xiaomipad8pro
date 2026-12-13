/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WifiLinkQuality.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

using namespace pianowifi;

// The tiers are the stack's (net/if_private.h); the boundaries are the received signal's: good from -67 dBm, minimally viable
// from -80 dBm down, poor between. The abort tier is never published: at it the stack drops the routes and TCP the connections.
static void testLinkQuality()
{
  // no association: off, whatever the signal says
  assert(linkQuality(false, -45) == kLqmOff);
  assert(linkQuality(false, 0) == kLqmOff && linkQuality(false, kLqmGoodDbm) == kLqmOff);
  // associated, no signal known: unknown, never a tier
  assert(linkQuality(true, 0) == kLqmUnknown);
  assert(linkQuality(true, -128) == kLqmUnknown);
  assert(linkQuality(true, 1) == kLqmUnknown && linkQuality(true, -1000) == kLqmUnknown);
  // each side of each boundary
  assert(linkQuality(true, -1) == kLqmGood);
  assert(linkQuality(true, kLqmGoodDbm) == kLqmGood);              // -67
  assert(linkQuality(true, kLqmGoodDbm - 1) == kLqmPoor);          // -68
  assert(linkQuality(true, kLqmPoorDbm + 1) == kLqmPoor);          // -79
  assert(linkQuality(true, kLqmPoorDbm) == kLqmMinimallyViable);   // -80
  assert(linkQuality(true, -127) == kLqmMinimallyViable);
  assert(kLqmGoodDbm == -67 && kLqmPoorDbm == -80);
  // numbered as the stack numbers them (PianoWifiEthernet.cpp holds its header to the same values)
  assert(kLqmOff == -2 && kLqmUnknown == -1 && kLqmAbort == 10);
  assert(kLqmMinimallyViable == 20 && kLqmPoor == 50 && kLqmGood == 100);
  // a stronger signal is never a worse tier, and every known signal has one of the three
  int weakest = kLqmMinimallyViable;
  for (int rssi = -127; rssi < 0; ++rssi) {
    const int quality = linkQuality(true, rssi);
    assert(quality == kLqmGood || quality == kLqmPoor || quality == kLqmMinimallyViable);
    assert(quality >= weakest);
    weakest = quality;
  }
}

// The publish gate: another tier at once, the same one again at the period's end only, a refused one again no sooner than the
// retry time.
static void testPublishGate()
{
  constexpr uint64_t period = kLinkQualityPeriodMs, retry = LqmPublishGate::kRetryMs;
  assert(period == 10000 && retry == 1000);
  LqmPublishGate gate;
  // nothing published yet: the first metric goes out at once, whenever it is asked for
  assert(!gate.held && !gate.tried && gate.due(0, kLqmOff) && gate.due(5, kLqmGood));
  gate.taken(1000, kLqmGood);
  assert(gate.held && gate.tried && gate.metric == kLqmGood && gate.at == 1000);
  // the same tier: not again before the period, again at its end and whenever after
  for (uint64_t now = 1000; now < 1000 + period; now += 137) assert(!gate.due(now, kLqmGood));
  assert(gate.due(1000 + period, kLqmGood) && gate.due(999999, kLqmGood));
  gate.taken(1000 + 2 * period, kLqmGood);
  assert(!gate.due(1000 + 3 * period - 1, kLqmGood) && gate.due(1000 + 3 * period, kLqmGood));
  // another tier: at once, a millisecond later, weaker, weakest or none
  gate.taken(1000 + 3 * period, kLqmGood);
  assert(gate.due(31001, kLqmPoor) && gate.due(31002, kLqmMinimallyViable));
  gate.taken(31003, kLqmMinimallyViable);
  assert(gate.due(31004, kLqmGood));
  gate.taken(31005, kLqmGood);
  assert(gate.due(31006, kLqmOff) && gate.due(31007, kLqmUnknown));
  gate.taken(31008, kLqmOff);
  assert(!gate.due(31009, kLqmOff) && !gate.due(31008 + period - 1, kLqmOff) && gate.due(31008 + period, kLqmOff));
  // the stack refused one: asked for again no sooner than the retry time, whatever the tier is by then
  gate.refused(50000);
  assert(!gate.held && gate.tried && gate.at == 50000);
  for (uint64_t now = 50000; now < 50000 + retry; now += 31) assert(!gate.due(now, kLqmOff) && !gate.due(now, kLqmGood));
  assert(gate.due(50000 + retry, kLqmOff) && gate.due(50000 + retry, kLqmGood));
  gate.taken(50000 + retry, kLqmGood);
  assert(gate.held && !gate.due(50000 + retry + 1, kLqmGood));
}

// The rate the gate lets through, as the driver's two paths see it. The signal is read from the firmware once a period (a
// sample, up to 0.7 s late); between samples the radio thread's polls ask every few milliseconds and get the same answer.
// Ten minutes of a signal swinging from -90 to -50 dBm and back: about one publish a sample, each tier crossing published with
// the sample that reported it.
static void testPublishRate()
{
  constexpr uint64_t period = kLinkQualityPeriodMs, end = 10 * 60 * 1000;
  LqmPublishGate gate;
  unsigned publishes = 0, samples = 0, publishedChanges = 0;
  int metric = kLqmOff, lastPublished = kLqmOff;
  uint64_t nextSample = 0;
  for (uint64_t now = 0; now < end; now += 3) {   // a poll every 3 ms
    if (now >= nextSample) {
      const uint64_t half = end / 2, tri = now < half ? now : end - now;
      metric = linkQuality(true, int(-90 + int64_t(tri) * 40 / int64_t(half)));
      nextSample = now + period + now % 700;
      ++samples;
    }
    if (!gate.due(now, metric)) continue;
    ++publishes;
    if (metric != lastPublished) ++publishedChanges;
    lastPublished = metric;
    gate.taken(now, metric);
  }
  // a sample a period: 56 to 60 in ten minutes; in one sample interval at most its refresh and its own change go out
  assert(samples >= 56 && samples <= 60);
  assert(publishes <= 2 * samples && publishes <= 120);
  // off, minimally viable, poor, good, poor, minimally viable: the first publish and each crossing, none else
  assert(publishedChanges == 5 && lastPublished == kLqmMinimallyViable);
}

// The same polls while the stack refuses every publish (the interface not fully attached): one ask a second, never a poll.
static void testRefusedRate()
{
  LqmPublishGate gate;
  unsigned asks = 0;
  for (uint64_t now = 0; now < 10000; now += 3) {
    if (!gate.due(now, kLqmGood)) continue;
    ++asks;
    gate.refused(now);
  }
  assert(asks == 10);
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
  testPublishGate();
  testPublishRate();
  testRefusedRate();
  testBatchHistogram();
  testBatchDrops();
  testSkywalkCounters();
  std::puts("wifi_link_quality_host: 7 scenarios passed (signal tiers, publish gate, publish rate, refused rate, histogram, "
            "batch drops and Skywalk counters)");
}
