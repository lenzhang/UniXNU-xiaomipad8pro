// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_frame_trace_host.cpp -o /tmp/gop_frame_trace_host && /tmp/gop_frame_trace_host
// What counts as shown (GopFrameTrace.h): one count per content whatever the copy loop does with its job, and the pointer apart.
#include "GopFrameTrace.h"
#include <cstdio>
#include <cstdlib>

using goptrace::Shown;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
constexpr uint32_t L = Shown::kLatched, F = Shown::kNewFrame, P = Shown::kPointer, U = Shown::kFlushed;

int main()
{
  Shown s;
  s.begin(1, false);
  CHECK(s.settled(true, false, false, true, true) == (L | F) && s.content() == 1);

  s.begin(2, false);                                              // the GPU was late: nothing drawn, and it is tried again
  CHECK(s.settled(true, false, false, false, false) == 0);
  s.begin(2, false);
  CHECK(s.settled(true, false, false, false, false) == 0);
  s.begin(3, true);                                               // a refresh draws it: content 2, counted now and only now
  CHECK(s.settled(true, true, false, true, false) == F && s.content() == 2);
  s.begin(4, true);
  CHECK(s.settled(true, true, false, true, true) == 0);
  CHECK(s.frames == 2 && s.flipped == 1 && s.copied == 1 && !s.pointers);

  s.begin(5, false);                                              // no pointer plane: the pointer is composed with the desktop
  CHECK(s.settled(false, false, true, true, false) == P);
  s.begin(6, false);                                              // the plane took it alone, before its job ended
  CHECK(s.plane(false, true) == (P | L) && s.settled(false, false, true, true, true) == 0);
  s.begin(7, false);                                              // a position is on the glass at the next vsync
  CHECK(s.plane(false, false) == (P | U) && s.settled(false, false, true, false, false) == 0);
  CHECK(s.frames == 2 && s.pointers == 3);

  s.begin(8, false);                                              // the plane and the frame latch together
  CHECK(s.plane(true, true) == 0 && s.settled(true, false, true, true, true) == (L | F | P));
  s.begin(9, false);                                              // a frame whose glyph went ahead of it: told once
  CHECK(s.plane(false, true) == (P | L) && s.settled(true, false, true, true, true) == (L | F));
  CHECK(s.frames == 4 && s.flipped == 3 && s.copied == 1 && s.pointers == 5);

  s.begin((1ull << 32) + 5, false);
  CHECK(s.content() == 5);                                        // the timeline names a content by its low half
  std::puts("GOP frame trace: 9 contents, retries and refreshes counted once each, the pointer apart");
}
