// SPDX-License-Identifier: MIT
// Prints a capture (collect.zsh's format) of a scene whose numbers are known, through the kernel's own export code: the flip ring,
// the frame ledger and the flip trace are the shipped headers. A change of their text or layout therefore fails test-join.py.
//
// The scene, 3 s at 120 Hz: a latch every second refresh, a pointer-only present between two latches. Per latch the app draws one
// picture that WindowServer reads; every fifth latch it draws one more that nobody reads before the next one replaces it.
// The frame counter and the fences pass 2^32 on the way, and at every seventh latch the frame counter has already stepped.
#include "../../../../package/NativeGopDisplay/GopFlipTrace.h"
#include "../../../../package/PianoA830/adreno830/NativeAdrenoFrameLedger.h"
#include "../../../../package/PianoDpu/DpuFlipRing.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr uint64_t Start = 700'000'000, Wall = 1'798'000'000'000'000;       // microseconds on the ring's clock, and wall minus ring
constexpr unsigned Latches = 180, Between = 20;                             // latches between two reads
constexpr unsigned AppUs = 3000, ServerUs = 2000, ExtraUs = 1000;
using namespace gopcompose::fliptrace;

NativeAdrenoFrameLedger ledger, copied;
pianodpu::flipring::Entry slots[256];
pianodpu::flipring::Ring flips{slots, 256, 0, 2340};
Ring trace;
uint64_t busyUs = 474'994'995, submits = 239'029;
uint32_t fence = 0xffffff80u;

std::string base64(const std::string &in)
{
  static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  for (size_t i = 0; i < in.size(); i += 3) {
    uint32_t v = 0;
    for (size_t k = 0; k < 3; ++k) v = v << 8 | (i + k < in.size() ? uint8_t(in[i + k]) : 0);
    for (size_t k = 0; k < 4; ++k) out += k <= in.size() - i ? set[v >> (18 - 6 * k) & 63] : '=';
  }
  return out;
}

void source(const char *name, uint64_t now, const std::string &body)
{
  const uint64_t wall = now + Wall;
  std::printf("@@ src %s t=%llu.%06llu ms=0 rc=0 bytes=%zu\n%s\n", name, wall / 1000000, wall % 1000000, body.size(), body.c_str());
}

std::string ringText(uint64_t now)
{
  std::vector<pianodpu::flipring::Entry> out(256);
  uint64_t first = 0, seen = 0;
  const uint32_t n = flips.snapshot(out.data(), 256, &first, &seen);
  const auto head = pianodpu::flipring::header(256, n, first, seen, now, flips.lines, 0);
  return base64(std::string(reinterpret_cast<const char *>(&head), sizeof head) +
                std::string(reinterpret_cast<const char *>(out.data()), n * sizeof out[0]));
}

std::string ledgerText(uint64_t now)
{
  std::string text;
  char line[NativeAdrenoFrameLineBytes];
  while (!ledger.snapshot(copied)) {}
  copied.print(line, now, fence, fence, [](uint64_t ticks) { return ticks; }, [&](const char *s, size_t n) { text.append(s, n); return 0; });
  return text;
}

std::string traceText(uint64_t now)
{
  static char text[kTextBytes];
  uint64_t counts[unsigned(Count::count)];
  trace.peek(counts);
  const uint64_t total = trace.total;
  const uint32_t n = uint32_t(total < 200 ? total : 200);
  std::vector<Entry> out(n);
  for (uint32_t i = 0; i < n; ++i) out[i] = trace.slots[(total - n + i) & (kCapacity - 1)];
  return std::string(text, formatAll(text, sizeof text, out.data(), n, total - n, total, now * 1000, counts));
}

void process(const char *seconds, const char *app, uint64_t now)
{
  source("ps", now, std::string("    1     0   0:19.61  26612 /sbin/launchd\n  300     1   ") + seconds +
                        " 429604 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer\n  500     1   " + app +
                        " 104857 /System/Applications/Weather.app/Contents/MacOS/Weather");
}

void read(uint64_t now, bool ends)
{
  source("machdep.piano_gpu_state", now, "at_us=" + std::to_string(now - 900) + " lvl=14 mhz=1100 cap=14 cap_mhz=1100 why=top");
  source("machdep.piano_gpu_busy", now + 1000, "busy_us " + std::to_string(busyUs) + " low_busy_us 0 submits " + std::to_string(submits) + " bursts 3143");
  source("machdep.piano_gpu_frames", now + 2000, ledgerText(now + 2000));
  source("machdep.native_gop_flip_trace", now + 3000, traceText(now + 3000));
  if (ends) source("ring", now + 4000, ringText(now + 4000));
}

void present(uint64_t us, Kind kind, uint32_t frame)
{
  Present p;
  p.kind = kind;
  p.baseID = kind == Kind::both ? 7 : 0;
  p.flushMask = kind == Kind::both ? 3 : 1;
  p.latchFrame = frame;
  p.latched = true;
  p.cursorOp = kOpMove;
  p.cursorResult = 0;
  trace.record(p, JobInfo{}, us * 1000);
}

}  // namespace

int main()
{
  const uint64_t server = ledger.open(300, "WindowServer", true, fence), app = ledger.open(500, "Weather", false, fence);
  NativeAdrenoFrameSurface surfaces[4]{};
  for (unsigned i = 0; i < 4; ++i) {
    surfaces[i].id = 71 + i;
    surfaces[i].pages = 3000;
    ledger.wrote(surfaces[i], app, ++fence);        // the first read makes a surface a shared one
    ledger.read(surfaces[i], ++fence);
  }
  ledger.wrote(surfaces[3], app, ++fence);
  std::printf("@@ direct-perf 1 scene=weather t=%llu.0\n", (Start + Wall) / 1000000);
  const auto at = [](unsigned refresh) { return Start + refresh * 25000ull / 3; };
  const uint32_t frame0 = 0xffffffffu - 64;
  // Two latches come before the first read and two after the last one: neither may count.
  for (unsigned i = 0; i < Latches + 4; ++i) {
    const uint64_t us = at(2 * i);
    if (i == 2) {
      source("ring", us - 9000, ringText(us - 9000));
      process("15:00.00", "1:00.00", us - 8000);
    }
    if (i >= 2 && (i - 2) % Between == 0) read(us - 6000, false);
    if (i == Latches + 2) process("15:01.80", "1:00.90", us - 1500);
    if (i % 5 == 0) {
      ledger.wrote(surfaces[3], app, ++fence);      // replaces its unread predecessor
      ledger.tally(uint32_t(app & 0xff), NativeAdrenoFrameJobs);
      ledger.tally(uint32_t(app & 0xff), NativeAdrenoFrameTicks, ExtraUs);
      busyUs += ExtraUs, ++submits;
    }
    ledger.wrote(surfaces[i % 3], app, ++fence);
    ledger.read(surfaces[i % 3], ++fence);
    ledger.tally(uint32_t(app & 0xff), NativeAdrenoFrameJobs);
    ledger.tally(uint32_t(app & 0xff), NativeAdrenoFrameTicks, AppUs);
    ledger.tally(uint32_t(server & 0xff), NativeAdrenoFrameJobs);
    ledger.tally(uint32_t(server & 0xff), NativeAdrenoFrameTicks, ServerUs);
    busyUs += AppUs + ServerUs, submits += 2;
    const uint32_t frame = frame0 + 2 * i;
    flips.record({us, frame, frame + (i % 7 == 3), 2066, 2262, 633, 10, 1});
    present(us + 20, Kind::both, frame);
    present(at(2 * i + 1), Kind::cursorOnly, frame + 1);
  }
  source("ring", at(2 * (Latches + 4)), ringText(at(2 * (Latches + 4))));
  source("machdep.native_gop_flip_trace", at(2 * (Latches + 4)) + 2000, traceText(at(2 * (Latches + 4)) + 2000));
  std::printf("@@ end t=%llu.0 cpu_ms=0\n", (Start + Wall) / 1000000 + 4);
}
