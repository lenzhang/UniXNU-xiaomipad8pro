// SPDX-License-Identifier: GPL-2.0-or-later
// The made-up pen's text through the touch driver's own parser, and the verdict on drawn pictures.
#include <cassert>
#include <cstring>
#include <vector>
#include "../strokes.h"
#include "../../../../package/PianoTouch/TouchInject.h"

using namespace pianotouch;
using Pixels = std::vector<uint8_t>;

static Pixels page(int gray) { Pixels p(AREA_W * AREA_H * 4, uint8_t(gray)); return p; }
static void stroke(Pixels &p, int left, int gray, int upto = LEGS)
{
  for (int leg = 0; leg < upto; ++leg)
    for (int i = 0; i <= 280; ++i) {
      const int x = leg_x(left, leg) + i * LEG_W / 280, y = leg_y(0, leg) + (leg_y(0, leg + 1) - leg_y(0, leg)) * i / 280;
      for (int w = -3; w <= 3; ++w) memset(&p[size_t((y * AREA_W + x + w) * 4)], gray, 4);
    }
}
static Picture at(const Pixels &p, double from) { Picture r = look_at(p.data()); r.from = from, r.to = from + 15; return r; }

int main()
{
  // The script: accepted, as long as the header says, pen only, down where and when the header says.
  char text[2048];
  const int length = strokes_script(text, sizeof text, 850, 800);
  assert(length > 0 && length < int(kInjectMaxText));
  assert(strokes_script(text, 100, 850, 800) == -1);
  assert(strokes_script(text, sizeof text, 850, 800) == length);
  static InjectScript script;
  const unsigned why = injectParse(text, unsigned(length), script);
  assert(!why);
  assert(script.totalMs == uint32_t(SCRIPT_MS) && script.count <= kInjectMaxSegments);
  int downs = 0, still = 0;
  bool was = false;
  InjectPen last{};
  for (uint32_t t = 0; t < script.totalMs; ++t) {
    MatrixPoint points[8];
    InjectPen pen;
    assert(injectAt(script, t, 100, points, pen) == 0 && pen.there);
    const bool down = pen.force != 0;
    if (down && !was) { ++downs; if (downs == 2) assert(int(t) >= B_DOWN_MS - TIP_MS - 1 && int(t) <= B_DOWN_MS + 1); }
    if (!down && was && downs == 2) assert(int(t) >= B_UP_MS - 1 && int(t) <= B_UP_MS + 1);
    if (down && downs == 2) { assert(pen.x >= 850 + B_X && pen.x < 850 + AREA_W); still += pen.x == last.x && pen.y == last.y; }
    if (down && downs == 1) assert(pen.x >= 850 && pen.x < 850 + BOX_W);
    was = down, last = pen;
  }
  assert(downs == 2 && !was && still >= (LEGS - 1) * (STILL_MS - 2));

  // The pictures.
  const Pixels empty = page(255);
  Pixels a = empty, ab = empty, b = empty, both_dark = page(0), night = page(28), night_ab = page(28);
  stroke(a, 0, 0); stroke(ab, 0, 0); stroke(ab, B_X, 0); stroke(b, B_X, 0, 3);
  stroke(night_ab, 0, 255); stroke(night_ab, B_X, 255);
  const double mid = (B_DOWN_MS + B_UP_MS) / 2;
  const Picture before = at(empty, -100), after = at(ab, SCRIPT_MS + 3000);
  assert(before.ink_a == 0 && before.paper > 250 && after.ink_a > 1500 && after.ink_b > 1500);
  const auto word = [&](std::vector<Picture> all, Picture x, Picture y) { return judge("host", x, all.data(), int(all.size()), y); };
  assert(word({at(ab, mid)}, before, after) == A_STAYS);
  assert(word({at(ab, mid), at(b, mid + 50)}, before, after) == A_VANISHES);      // one picture is enough
  assert(word({at(both_dark, mid)}, before, after) == A_VANISHES);                // black paper hides both
  assert(word({at(night_ab, mid)}, at(night, -100), at(night_ab, 9999)) == A_STAYS);
  assert(word({at(ab, 300), at(ab, B_UP_MS + 5)}, before, after) == NO_WORD);     // none while B was written
  assert(word({at(a, mid)}, before, after) == NO_WORD);                           // B is not in it: not the live picture
  assert(word({at(empty, mid)}, before, at(empty, 9999)) == NO_WORD);             // nothing was drawn
  assert(word({at(ab, mid)}, at(a, -100), after) == NO_WORD);                     // not empty before
  assert(word({at(ab, mid)}, Picture{}, after) == NO_WORD);
  puts("PASS pen strokes: the script and the verdict");
}
