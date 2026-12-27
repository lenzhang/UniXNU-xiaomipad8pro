// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. inject_move_host.cpp -o /tmp/inject_move_host && /tmp/inject_move_host
// The time piano-bench touchlat starts from (InjectMove.h), over scripts as playInject plays them: a frame every 8 ms.
#include "InjectMove.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace pianotouch;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static uint64_t played(const char *text)
{
  static InjectScript script;
  CHECK(!injectParse(text, unsigned(std::strlen(text)), script));
  InjectMove move;
  for (uint32_t t = 0; t <= script.totalMs; t += 8) {
    MatrixPoint pts[kInjectMaxContacts];
    InjectPen pen;
    const unsigned n = injectAt(script, t, 200, pts, pen);
    move.frame(pts, n, pen.there ? &pen : nullptr, [&] {return 1000 + t;});
  }
  return move.at;
}

int main()
{
  CHECK(played("60:1600,1068 90:1700,1068") == 1064);             // the segment to 1700 starts at 60 ms
  CHECK(played("60:1600,1068 90:1600,1068") == 0);                // held
  CHECK(played("60:1400,1068;1800,1068 400:1400,1068;2200,1068") == 1064);
  CHECK(played("60:1400,1068 60:1400,1068;1800,1068 60:") == 0);  // a second finger is not a move
  CHECK(played("60:1600,1068 90:1700,1068 90:1600,1068") == played("60:1600,1068 90:1700,1068"));

  CHECK(played("60:p1600,1068 90:p1700,1068") == 1064);           // the scripted pen, hovering
  CHECK(played("60:p1600,1068,900 90:p1600,1068,900") == 0);

  InjectMove hover;                                               // a pen alone, above the glass
  InjectPen pen{true, 100, 200, 0};
  uint64_t now = 5;
  const auto clock = [&] {return now;};
  hover.frame(nullptr, 0, &pen, clock);
  hover.frame(nullptr, 0, &pen, clock);
  CHECK(!hover.at);
  ++pen.x;
  ++now;
  hover.frame(nullptr, 0, &pen, clock);
  ++now;
  hover.frame(nullptr, 0, &pen, clock);
  CHECK(hover.at == 6);
  std::puts("PianoTouch inject move: fingers, a second finger, a held one and a hovering pen passed");
}
