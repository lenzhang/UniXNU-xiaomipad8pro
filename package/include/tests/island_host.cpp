// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoIsland.h: piano-island=0 takes the two values of the Dynamic Island out of the device tree, exactly to what it
// said before them, and nothing else does anything.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. island_host.cpp -o /tmp/island_host && /tmp/island_host
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "PianoIsland.h"

using namespace pianoisland;

static int failures;
#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

struct Node {
  std::map<std::string, uint32_t> values;
  bool take = true;
  static bool set(void *context, uint32_t value)
  {
    Node &n = *static_cast<Node *>(context);
    if (n.take) n.values[kSubtype] = value;
    return n.take;
  }
  static void remove(void *context) { static_cast<Node *>(context)->values.erase(kOccluded); }
  Product product() { return Product{this, set, remove}; }
};

int main()
{
  const std::map<std::string, uint32_t> release{{kSubtype, 1986}, {kOccluded, 1}, {"artwork-scale-factor", 2}};
  const std::map<std::string, uint32_t> before{{kSubtype, 0}, {"artwork-scale-factor", 2}};

  CHECK(wantedOff(true, 0));
  CHECK(!wantedOff(false, 0));    // no such word on the line
  CHECK(!wantedOff(true, 1));
  CHECK(!wantedOff(true, -1));    // the word without a number

  Node on{release};
  Product p = on.product();
  CHECK(apply(false, &p) == Verdict::kOn && on.values == release);

  Node off{release};
  p = off.product();
  CHECK(apply(true, &p) == Verdict::kOff && off.values == before);
  CHECK(apply(true, &p) == Verdict::kOff && off.values == before);    // and on a device tree that never had them

  Node stubborn{release, false};
  p = stubborn.product();
  CHECK(apply(true, &p) == Verdict::kRefused && stubborn.values == release);

  CHECK(apply(true, nullptr) == Verdict::kNoNode);
  CHECK(!std::strcmp(verdictWord(Verdict::kOn), "on") && !std::strcmp(verdictWord(Verdict::kOff), "off"));
  CHECK(!std::strcmp(verdictWord(Verdict::kRefused), "refused") && !std::strcmp(verdictWord(Verdict::kNoNode), "no-product-node"));

  if (failures) return 1;
  std::printf("island_host: all checks passed (piano-island=0 gives the device tree of before; anything else changes nothing)\n");
  return 0;
}
