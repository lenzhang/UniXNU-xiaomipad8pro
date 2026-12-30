// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of package/include/PianoContactBoost.h: when a touch surface asks for the GPU's touch floor. Run by
// run-hid-activity-host.sh (ASan/UBSan). The two drivers' own paths: PianoTouch pen_delivery_host.cpp, PianoKeyboard continuity_host.cpp.
#include "PianoContactBoost.h"
#include <stdio.h>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

using pianohid::ActivityContact;
constexpr uint64_t kHoldMs = 120;   // Adreno830Start.cpp stageDcvs touchHoldMs

struct Surface {
  pianogpuboost::ContactBoost<10> boost;
  uint64_t now = 0;
  std::vector<uint64_t> asked;
  bool frame(std::vector<ActivityContact> c, unsigned ms = 8, bool button = false)
  {
    now += ms;
    const bool ask = boost.frame(c.data(), unsigned(c.size()), 4, 4, now, button);
    if (ask) asked.push_back(now);
    return ask;
  }
  bool floor() const { return !asked.empty() && now - asked.back() < kHoldMs; }
};

int main()
{
  static_assert(pianogpuboost::ContactBoost<10>::kRefreshMs + 2 * 16 < kHoldMs);   // two 60 Hz frames late, the floor still holds
  {
    Surface s;   // the first contact asks at once, whatever the time and however soon after the last one
    CHECK(!s.frame({}) && s.frame({{1, 100, 100}}));
    s.frame({});
    CHECK(s.frame({{1, 100, 100}}) && s.now - s.asked.front() < 64);
  }
  {
    Surface s;   // a finger down, 150 ms still, then a drag: the floor is back within the frame that shows the movement
    s.frame({{1, 100, 100}});
    for (int i = 0; i < 19; ++i) CHECK(!s.frame({{1, 100 + i % 3, 100 - i % 2}}));   // the sensor's wobble
    CHECK(!s.floor());
    CHECK(s.frame({{1, 106, 100}}) && s.floor());
  }
  {
    Surface s;   // 2 s of a slow scroll (1 px a frame at 120 Hz): the floor never drops, at most one request per 64 ms
    s.frame({{1, 100, 100}});
    for (int i = 1; i <= 250; ++i) { s.frame({{1, 100, 100 + i}}); CHECK(s.floor()); }
    for (size_t i = 1; i < s.asked.size(); ++i) CHECK(s.asked[i] - s.asked[i - 1] >= 64);
    CHECK(s.asked.size() >= 30 && s.asked.size() <= 33);
    // The finger stops and rests ten seconds: at most the movement still owed, then nothing.
    const size_t moving = s.asked.size();
    for (int i = 0; i < 1250; ++i) s.frame({{1, 100 + i % 2, 350}});
    CHECK(s.asked.size() <= moving + 1 && !s.floor());
    CHECK(s.frame({}));   // the lift: the UI's answer to a tap starts here
    CHECK(!s.frame({}, 1000));
  }
  {
    Surface s;   // any one of several fingers; joining and leaving inside the gap ask for nothing more
    s.frame({{1, 100, 100}});
    CHECK(!s.frame({{1, 100, 100}, {2, 500, 500}}));
    for (int i = 0; i < 20; ++i) CHECK(!s.frame({{2, 500, 500}, {1, 100, 100}}));   // another order is no movement
    CHECK(s.frame({{1, 100, 100}, {2, 500, 510}}));
  }
  {
    Surface s;   // a cancel is nobody's doing, and the next contact is a first one even inside the gap
    s.frame({{1, 100, 100}});
    s.boost.ended();
    CHECK(!s.frame({}) && !s.frame({}, 200));
    CHECK(s.frame({{1, 100, 100}}));
    s.boost.ended();
    CHECK(s.frame({{1, 100, 100}}));
  }
  {
    Surface s;   // a button under a resting finger asks, at the same rate
    s.frame({{1, 100, 100}});
    CHECK(!s.frame({{1, 100, 100}}, 8, true));
    CHECK(s.frame({{1, 100, 100}}, 200, true) && !s.frame({{1, 100, 100}}, 8, true));
    CHECK(s.frame({}, 200, true) && s.asked.size() == 3);
  }
  printf("contact_boost_host: %s\n", failures ? "FAILED" : "ok");
  return failures != 0;
}
