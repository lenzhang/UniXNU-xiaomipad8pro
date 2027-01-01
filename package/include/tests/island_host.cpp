// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoIsland.h: piano-island=1 puts the two values of the Dynamic Island into the device tree, both or none, and
// nothing else does anything.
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
  std::string refused{};   // the key that the registry does not take
  static bool set(void *context, const char *key, uint32_t value)
  {
    Node &n = *static_cast<Node *>(context);
    if (n.refused == key) return false;
    n.values[key] = value;
    return true;
  }
  Product product() { return Product{this, set}; }
};

int main()
{
  const std::map<std::string, uint32_t> release{{"artwork-device-subtype", 0}, {"artwork-scale-factor", 2}};
  const std::map<std::string, uint32_t> island{{"artwork-device-subtype", 1986}, {"partially-occluded-display", 1}, {"artwork-scale-factor", 2}};

  CHECK(!std::strcmp(kArgument, "piano-island") && !std::strcmp(kNode, "/product"));
  CHECK(wanted(true, 1));
  CHECK(!wanted(false, 1));    // no such word on the line
  CHECK(!wanted(true, 0));     // the "off" of before W-584
  CHECK(!wanted(true, 2));
  CHECK(!wanted(true, -1));    // the word without a number

  Node off{release};
  Product p = off.product();
  CHECK(apply(false, &p) == Verdict::kOff && off.values == release);

  Node on{release};
  p = on.product();
  CHECK(apply(true, &p) == Verdict::kOn && on.values == island);
  CHECK(apply(true, &p) == Verdict::kOn && on.values == island);    // and on a device tree that has them already

  for (const char *key : {kSubtype, kOccluded}) {    // both or none, whichever is refused
    Node stubborn{release, key};
    p = stubborn.product();
    CHECK(apply(true, &p) == Verdict::kRefused && stubborn.values == release);
  }

  CHECK(apply(true, nullptr) == Verdict::kNoNode);
  CHECK(!std::strcmp(verdictWord(Verdict::kOn), "on") && !std::strcmp(verdictWord(Verdict::kOff), "off"));
  CHECK(!std::strcmp(verdictWord(Verdict::kRefused), "refused") && !std::strcmp(verdictWord(Verdict::kNoNode), "no-product-node"));

  if (failures) return 1;
  std::printf("island_host: all checks passed (piano-island=1 gives the real Mac's two values, both or none; anything else changes nothing)\n");
  return 0;
}
