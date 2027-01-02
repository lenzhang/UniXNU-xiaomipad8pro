// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
// The charger's offers since the plug (ChargeOffer.h), with the lists of the owner's charge on 2027-01-02.
#include "ChargeOffer.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace pianopower;
static unsigned failed, checks;
#define CHECK(x) do {++checks; if (!(x)) {++failed; printf("FAIL line %d: %s\n", __LINE__, #x);}} while (0)

static const uint32_t kPlug[2][3] = {{5000, 5000, 3000}, {9000, 9000, 3000}};
static const uint32_t kFull[4][3] = {{3600, 10000, 4950}, {3600, 11000, 4850}, {5000, 5000, 3000}, {9000, 9000, 3000}};
static const uint32_t kLow[4][3] = {{3600, 10000, 3950}, {3600, 11000, 3900}, {5000, 5000, 3000}, {9000, 9000, 3000}};

static uint16_t gExits[ChargeOffers::kReasons];
static const char *exitName(int i) {return i == 27 ? "source-lost" : i == 2 ? "sleep" : "?";}
static OfferPump pumps(bool running, const char *gate = "running", uint32_t mv = 0, uint32_t ma = 0)
{
  return {running, gExits, exitName, gate, mv, ma};
}

struct Run {
  ChargeOffers o;
  OfferPump pump = pumps(false, "auth");
  uint64_t now = 1000, attach = 0;
  std::vector<std::string> lines;
  template<unsigned N> void go(const uint32_t (&list)[N][3], uint64_t ms) {step(list, N, ms);}
  void step(const uint32_t (*list)[3], uint32_t n, uint64_t ms)
  {
    for (const uint64_t end = now + ms; now < end; now += 500)
      o.step(now, attach, list, n, 41234, pump, [&](const ChargeOffers::Change &c) {
        char text[460];
        ChargeOffers::text(c, text, sizeof text);
        lines.push_back(text);
      });
  }
  void plug() {attach = now;}
};

int main()
{
  {
    OfferList l;
    char text[168];
    l.set(kFull, 4); l.text(text, sizeof text);
    CHECK(!strcmp(text, "3.6-10V/4.95A/49.5W,3.6-11V/4.85A/53.3W,5V/3A/15W,9V/3A/27W") && l.mw() == 53350);
    const uint32_t odd[1][3] = {{3300, 21050, 2250}};
    l.set(odd, 1); l.text(text, sizeof text);
    CHECK(!strcmp(text, "3.3-21.05V/2.25A/47.3W"));
    l = {}; l.text(text, sizeof text);
    CHECK(!strcmp(text, "-"));
    uint32_t most[7][3];
    for (auto &p : most) {p[0] = 3300; p[1] = 21050; p[2] = 4950;}
    l.set(most, 7); l.text(text, sizeof text);
    CHECK(strlen(text) == 7 * 24 - 1);                      // seven of the longest fit
  }
  Run r;
  r.plug();
  r.go(kPlug, 2000);
  CHECK(!r.o.count && r.o.known());                         // the first list is no change
  r.go(kFull, 1000);                                        // the exchange added its ranges
  r.pump = pumps(true, "running", 8900, 4950);
  r.go(kFull, 600000);
  CHECK(r.lines.size() == 1 && r.lines[0].find("pump: started after 1.0s, asks 8900mV/4950mA") != std::string::npos);
  // as measured: the pump stops with the change and is back after 4 s
  ++gExits[27];
  r.pump = pumps(false, "settle");
  r.go(kLow, 4000);
  CHECK(r.lines.size() == 1 && r.o.last(0)->answer == ChargeOffers::Waiting);
  r.pump = pumps(true, "running", 9340, 3950);
  r.go(kLow, 600000);
  CHECK(r.lines.size() == 2);
  CHECK(r.lines.back() == "603s after the plug 3.6-10V/4.95A/49.5W,3.6-11V/4.85A/53.3W,5V/3A/15W,9V/3A/27W -> "
                          "3.6-10V/3.95A/39.5W,3.6-11V/3.9A/42.9W,5V/3A/15W,9V/3A/27W in_before=41234mW pump: ended (source-lost), "
                          "back after 4.0s, asks 9340mV/3950mA");
  CHECK(r.o.best.pdo[0][2] == 4950 && r.o.current.pdo[0][2] == 3950);
  r.step(nullptr, 0, 5000);                                 // passes without a read list
  r.go(kLow, 5000);
  CHECK(r.o.count == 2);
  // the pump goes on
  r.go(kFull, 10000);
  CHECK(r.lines.size() == 3 && r.lines.back().find("pump: went on, asks 9340mV/3950mA") != std::string::npos);
  // two changes in turn, and it does not come back
  ++gExits[27];
  r.pump = pumps(false, "retry");
  r.go(kLow, 2000); r.go(kPlug, 60000);
  CHECK(r.lines.size() == 5 && r.lines[3].find("pump: another offer after 2.0s") != std::string::npos &&
        r.lines[4].find("pump: ended (source-lost), not back in 15s") != std::string::npos);
  CHECK(r.o.last(3) && !r.o.last(4) && r.o.last(0)->now.n == 2 && r.o.last(3)->atMs < r.o.last(2)->atMs);
  // another plug: nothing of the earlier one's lists is its best, and a change is open when it is pulled
  r.attach = 0; r.step(nullptr, 0, 1000);
  CHECK(!r.o.known());
  r.plug(); r.go(kPlug, 2000);
  CHECK(r.o.count == 5 && r.o.best.mw() == 27000);
  r.pump.gate = "soc";
  r.go(kFull, 20000);
  CHECK(r.lines.size() == 6 && r.lines.back().find("pump: stays off (soc)") != std::string::npos);
  r.go(kLow, 2000); r.attach = 0; r.step(nullptr, 0, 500);
  CHECK(r.lines.size() == 7 && r.lines.back().find("pump: unplugged after 2.0s") != std::string::npos);
  printf("charge_offer_host: %u checks, %u failed\n", checks, failed);
  return failed != 0;
}
