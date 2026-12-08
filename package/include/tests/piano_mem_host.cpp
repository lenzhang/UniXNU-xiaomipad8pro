// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Host test of PianoMem.h (the system memory policy's lease contract, pure half).
#include "PianoMem.h"

#include <cstdio>
#include <cstring>

using namespace pianomem;
static int failed, checks;
#define CHECK(c) do { ++checks; if (!(c)) { ++failed; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

int main()
{
  // Rule M2: the alignment trap (the video session arena's 16384 on a 4 KiB kernel) is refused, not silently contiguous.
  CHECK(alignmentOk(Kind::Scattered, 4096) && alignmentOk(Kind::Scattered, 1));
  CHECK(!alignmentOk(Kind::Scattered, 16384) && alignmentOk(Kind::Contiguous, 16384) && !alignmentOk(Kind::Scattered, 3000));
  const uint64_t arena = 684ull << 20;
  CHECK(refusal(Kind::Scattered, Hold::Pageable, arena, 4096, false, nullptr) == nullptr);
  CHECK(refusal(Kind::Scattered, Hold::Wired, arena, 16384, false, nullptr) != nullptr);
  CHECK(refusal(Kind::Scattered, Hold::Wired, 4097, 4096, false, nullptr) != nullptr);
  // Rule M9: contiguous needs a reason, is wired, and above 2 MiB only at start.
  CHECK(refusal(Kind::Contiguous, Hold::Wired, 3ull << 20, 4096, true, "SMMU tables are read by PA") == nullptr);
  CHECK(refusal(Kind::Contiguous, Hold::Wired, 3ull << 20, 4096, false, "SMMU tables are read by PA") != nullptr);
  CHECK(refusal(Kind::Contiguous, Hold::Wired, 2ull << 20, 4096, false, "a GPU table chunk") == nullptr);
  CHECK(refusal(Kind::Contiguous, Hold::Wired, 4096, 4096, true, "") != nullptr);
  CHECK(refusal(Kind::Contiguous, Hold::Pageable, 4096, 4096, true, "x") != nullptr);
  CHECK(refusal(Kind::FirmwareFixed, Hold::Pageable, 4096, 4096, true, nullptr) != nullptr);
  CHECK(refusal(Kind::Low4G, Hold::Wired, 1 << 20, 4096, false, nullptr) == nullptr);

  // The shared quiet time and cache decay (section 2.6).
  CHECK(quietMicros(0, false) == 10000000 && quietMicros(1, false) == 1000000 && quietMicros(2, false) == 0 && quietMicros(3, false) == 0);
  CHECK(quietMicros(0, true) == 0 && decayMicros(0, false) == 5000000 && decayMicros(1, false) == 0 && decayMicros(0, true) == 0);

  // The lifecycle: a GPU client's BO set through use, quiet, pressure and resume.
  Row gpu;
  gpu.client = "gpu";
  gpu.reserve(4ull << 30);
  CHECK(gpu.resident() == 0);                               // address space is not memory
  CHECK(gpu.move(State::Reserved, State::Active, 1ull << 30));
  CHECK(gpu.resident() == 1ull << 30 && gpu.reclaimable() == 0 && gpu.peakActive == 1ull << 30);
  CHECK(gpu.move(State::Active, State::Parked, 768ull << 20));
  CHECK(gpu.reclaimable() == 768ull << 20);
  CHECK(gpu.move(State::Parked, State::Volatile, 256ull << 20));
  CHECK(gpu.move(State::Volatile, State::Reserved, 256ull << 20));   // XNU purged it: Empty
  CHECK(gpu.move(State::Parked, State::Active, 512ull << 20));
  CHECK(gpu.resident() == 768ull << 20 && gpu.peakActive == 1ull << 30);
  CHECK(!gpu.move(State::Reserved, State::Parked, 4096));    // no such transition
  CHECK(!gpu.move(State::Parked, State::Active, 4096));      // nothing parked: an underflow is refused
  CHECK(!gpu.move(State::Active, State::Active, 4096));

  // Video: a quarantined arena is Held, visible, and leaves only by release.
  Row video;
  video.client = "video";
  video.reserve(2978ull << 20);
  CHECK(video.move(State::Reserved, State::Active, arena));
  CHECK(!idleOk(video, 0));
  CHECK(video.move(State::Active, State::Held, arena));
  CHECK(!idleOk(video, 0) && video.reclaimable() == 0 && video.resident() == arena);
  CHECK(!video.move(State::Held, State::Active, arena) && !video.move(State::Held, State::Parked, arena));
  CHECK(video.move(State::Held, State::Reserved, arena));
  CHECK(idleOk(video, 0) && video.resident() == 0);
  video.contiguous = 6ull << 20;
  CHECK(!idleOk(video, 3ull << 20) && idleOk(video, 6ull << 20));

  // The row's text: the same columns for every driver.
  char text[512];
  const int n = gpu.line(text, sizeof text);
  CHECK(n > 0 && size_t(n) < sizeof text);
  CHECK(std::strstr(text, "client=gpu reserved-va=3489660928 backed=0 active=805306368 parked=0 volatile=0 held=0") == text);
  CHECK(std::strstr(text, "peak-active=1073741824") && std::strstr(text, "refused-memory=0") && std::strstr(text, "top=0:0"));
  for (size_t i = 0; i < size_t(State::Count); ++i) CHECK(std::strstr(text, kStateNames[i]));

  std::printf("piano_mem_host: %d checks, %d failed\n", checks, failed);
  return failed ? 1 : 0;
}
