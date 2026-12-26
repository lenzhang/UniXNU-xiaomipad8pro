// SPDX-License-Identifier: GPL-2.0-or-later
// test-armcpu-idle.py: one core under ArmCpu::interrupt, as measured on the tablet on 2026-12-26. After an end of interrupt the
// acknowledge register reads 1023: a level line that is still up is sampled again only after that, so it is pending when the
// exception returns, and the interrupted thread gets no instruction in.
#pragma once
static uint64_t entryTicks = kHz / 229000;   // one entry, from exception to exception
static bool taken;                           // this exception has had its end of interrupt
static unsigned drain;
static int pendingLine()
{
  if (level[27]) return 27;
  for (uint32_t slot = 0; slot < gSpiUsed; ++slot) {
    const uint32_t id = gSpi[slot].id;
    if (level[id] && (enabled(id) || deafController)) return int(id);
  }
  return -1;
}
static uint64_t acknowledge()
{
  assert(!gInterrupts);
  const int id = taken ? -1 : pendingLine();
  if (id < 0) return 1023;
  ++drain;
  return uint64_t(id);
}
static void endOfInterrupt(uint32_t id) { assert(id < 1020); taken = true; }

static void stuck(void *) {}                 // a gated handler: returns, the line stays up
static uint32_t backlog[1024];
static void served(void *)                   // a working one: takes one completion, the line drops with the last
{
  const uint32_t id = armcpu_irq_id;
  if (backlog[id]) --backlog[id];
  level[id] = backlog[id] != 0;
}
static void attach(uint32_t id, void (*handler)(void *))
{
  assert(armcpu_spi_attach(id, false, handler, nullptr, nullptr, nullptr) == kIOReturnSuccess && enabled(id));
}
struct World {
  struct Source { uint32_t id; uint64_t period, next; unsigned burst; };
  std::vector<Source> sources;
  uint64_t entries = 0, progress = 0, held = 0;
  unsigned longestDrain = 0;
  void source(uint32_t id, unsigned perSecond, unsigned burst) { sources.push_back({id, kHz / perSecond, now, burst}); }
  void step()
  {
    for (Source &s : sources)
      if (now >= s.next) { backlog[s.id] += s.burst; level[s.id] = true; s.next += s.period; }
    if (gCall.queued && now >= gCall.due) {   // on any core
      gCall.queued = false;
      gCall.work(nullptr, nullptr);
    }
    if (pendingLine() < 0) { now += kHz / 1000000; progress += kHz / 1000000; return; }
    gInterrupts = false;
    taken = false;
    drain = 0;
    ArmCpu().interrupt();
    gInterrupts = true;
    if (drain > longestDrain) longestDrain = drain;
    ++entries;
    now += entryTicks;
    held += entryTicks;
  }
  void run(uint64_t until) { while (now < until) step(); }
};
static void reset()   // a new boot
{
  for (auto &word : gEnable) word = 0;
  for (bool &up : level) up = false;
  for (uint32_t &n : backlog) n = 0;
  for (auto &routes : gSpiRoutes) routes = 0;
  gSpiUsed = 0;
  logged = 0;
  gCall.queued = false;
#ifdef ARMCPU_STORM_GUARD
  for (auto &line : gSpiGuard) line = {};
  armcpu_spi_storm_count = 0;
#endif
}
