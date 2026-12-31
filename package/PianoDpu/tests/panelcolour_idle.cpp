// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuSliceArgs.h"
#include "DpuPanel.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

using namespace pianodpu;
using namespace pianodpu::slices;
namespace {
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)
SliceArgs startup(const std::map<std::string, uint32_t> &args)
{
  return readStartupArgs([&](const char *key, uint32_t *out, size_t) {
    const auto i = args.find(key);
    if (i == args.end()) return false;
    *out = i->second;
    return true;
  }, [](const char *, char *, size_t) { return false; });
}
}

int main()
{
  const auto a = startup({});
  CHECK(a.panel && !a.panelEngines && !a.panelTrace && a.panelMode == 1);
  CHECK(a.profileLevel == 1 && !a.pcc && a.nightShift);
  for (unsigned given : {0u, 1u, 2u})   // level 2 read macOS's unsized gamma table: it is 1 now
    for (unsigned night : {0u, 1u}) {
      const unsigned level = given ? 1 : 0;
      const auto c = startup({{"piano-dpu-pcc", given}, {"native-gop-display-night-shift", night}});
      CHECK(c.profileLevel == level && c.pcc == (night ? 0 : level) && c.nightShift == bool(night));
    }
  CHECK(a.nativeRefresh && a.presentationRefresh && !a.idleRefusal() && a.idleRefusal(true));
  CHECK(a.idle.bits == idle::kBitDark);
  CHECK(!panel::panelSleepDecline(a.panelMode, 1, 30));
  CHECK(panel::panelSleepDecline(a.panelMode, 1, 20) && panel::panelSleepDecline(a.panelMode, 0, 120));
  for (unsigned bits = 0; bits <= idle::kBitsAll; ++bits) {
    const auto args = startup({{"piano-dpu-idle-refresh", bits}, {"piano-dpu-panel", 1}, {"piano-dpu-panel-mode", 17}});
    CHECK(args.allowsIdleBits(bits) && args.idle.bits == bits);
    CHECK(args.panelMode == 17 && args.panelEngines && args.panelTrace);
    CHECK(!args.idleRefusal() && args.idleRefusal(true));
  }
  CHECK(!startup({{"piano-dpu-panel", 0}}).panel);
  {
    const auto fixedPanel = startup({{"native-gop-display-builtin", 0}, {"piano-dpu-direct-scanout", 1}});
    CHECK(fixedPanel.panel && !fixedPanel.panelEngines && !fixedPanel.presentationRefresh && !fixedPanel.idleRefusal());
    CHECK(fixedPanel.idle.darkIdleUsesConfiguredRate);
    idle::Controller c;
    c.configure(fixedPanel.idle);
    c.arm(100);
    c.display(false, 200);
    c.setDarkIdle(true);
    const unsigned darkHz = c.decide(201).hz;
    CHECK(darkHz == 30 && !panel::panelSleepDecline(fixedPanel.panelMode, 1, darkHz));
  }
  {
    const auto noPanel = startup({{"piano-dpu-panel", 0}, {"native-gop-display-builtin", 0}});
    CHECK(!noPanel.panel && !noPanel.presentationRefresh && !noPanel.idle.darkIdleUsesConfiguredRate);
    idle::Controller c;
    c.configure(noPanel.idle);
    c.arm(100);
    c.display(false, 200);
    c.setDarkIdle(true);
    CHECK(c.decide(201).hz == idle::kDarkIdleHz);
  }
  CHECK(!startup({{"native-gop-display-builtin", 0}, {"piano-dpu-dyn-refresh", 1}}).idleRefusal());
  CHECK(startup({{"piano-dpu-refresh-db", 0}}).idleRefusal());
  for (unsigned hz : {30u, 48u, 50u, 60u, 90u, 144u}) {
    const auto fixed = startup({{"piano-dpu-modes", hz}});
    CHECK(fixed.modeHz == hz && fixed.idleRefusal());
    idle::Controller c;
    c.configure(a.idle);
    c.arm(100);
    CHECK(c.decide(1200).hz == 120 && !c.decide(1200).nextMs);
    CHECK(!c.cursor(1201) && c.decide(1201).hz == 120);
    c.applied(120);
    c.display(false, 1300);
    c.setDarkIdle(true);
    CHECK(c.decide(1301).hz == 30);
    c.applied(30);
    c.input(1302);
    CHECK(c.decide(1302).hz == 30);
    c.setDarkIdle(false);
    CHECK(c.display(true, 1400) && c.decide(1400).hz == 120);
    c.holdFixed(hz);
    CHECK(!c.armed() && c.decide(4000).hz == hz);
    c.arm(4001);
    c.applied(120);
    CHECK(c.decide(4001).hz == 120);
  }
  std::printf("panelcolour idle: %u checks passed\n", checks);
}
