// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the wake's front-porch wait (DpuPanel.h sendPacket, DpuSlices.h waitLines) on the timed register model, the timing engines
// running all the time (piano-dpu-panel-engines=0) and no DMA block in the hardware, as on piano:
//   - the porch window of every rate, in lines and in time;
//   - at every rate, from every phase of the frame and with sleeps that end late, both wake commands go out in the porch, at the first try;
//   - one and two missed windows: the same wake tries again and lights the panel;
//   - no window at all: nothing was sent, the scan-out never stopped, and a later wake works.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. -I../gen dpu_panel_wake_host.cpp -o /tmp/dpu_panel_wake_host && /tmp/dpu_panel_wake_host
#include "DpuModeSwitch.h"
#include "dpu_model.h"
#include <algorithm>
#include <cstdio>

using namespace pianodpu;
using namespace pianodpu::slices;
static int failures;
#define CHECK(c) do { if (!(c)) { if (++failures <= 20) std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

constexpr unsigned kRates[] = {30, 60, 90, 120, 144};

static panel::Options options()
{
  panel::Options o;
  o.engines = false;
  return o;
}

// The panel asleep at hz with both engines running.
static model::Dpu asleep(unsigned hz)
{
  model::Dpu io = model::modeSwitchFixture();
  if (hz != 120) CHECK(!modes::switchTiming(io, hz, {.fixedHz = hz}).why);
  LivePath p = readPath(io);
  CHECK(countersOn(io, p) && modes::matchesScanout(io, p, hz));
  CHECK(panel::panelOff(io, p, options()).ok && io.half[0].sleeping && io.half[1].sleeping);
  return io;
}

static void testEveryPhase()
{
  constexpr uint32_t kLate[] = {0, 250, 400, 600, 900, 1000, 1300, 3000, 10000};
  constexpr unsigned kPhases = 101;
  for (const unsigned hz : kRates) {
    const model::Dpu dark = asleep(hz);
    const LivePath p = [&] { model::Dpu io = dark; return readPath(io); }();
    const unsigned vt = p.link[0].vtotal, ht = p.link[0].htotal;
    const unsigned lineNs = unsigned(1000000000ull * ht / modes::kPixelClockHz), window = vt - 8 - (kVActiveEnd + 2) + 1;
    std::printf("%3u Hz: htotal %u, vtotal %u, line %u ns, frame %u us, porch window lines %u..%u: %u lines, %u us\n", hz, ht, vt, lineNs,
                unsigned(uint64_t(vt) * lineNs / 1000), kVActiveEnd + 2, vt - 8, window, unsigned(uint64_t(window) * lineNs / 1000));
    const uint64_t frame = dark.frameNs(1);
    for (const uint32_t late : kLate) {
      unsigned lost = 0;
      uint64_t longest = 0;
      for (unsigned k = 0; k < kPhases; ++k) {
        model::Dpu io = dark;
        io.tick(frame * k / kPhases);
        io.oversleepUs = late;
        const panel::Result r = panel::panelOn(io, p, options(), false, {});
        const uint64_t wait = r.ok ? r.tUs[2] - r.tUs[1] - 1000 * options().sleepOutMs - late : 50000;
        longest = std::max(longest, wait);
        // At the most: a sleep that ends late, the next window, and the 1 ms poll of the transfer (a sleep too).
        const bool good = r.ok && !io.commandsInFrame && !io.half[0].sleeping && !io.half[1].sleeping && io.lit() &&
                          wait * 1000 <= 2 * frame + 2 * uint64_t(late) * 1000 + 1000000;
        lost += !good;
      }
      if (lost) std::printf("  sleeps end %5u us late: %u of %u phases without a window in time, longest wait %u us\n", late, lost, kPhases,
                            unsigned(longest));
      CHECK(!lost);
    }
  }
}

static void testMissedWindows()
{
  for (const unsigned hz : kRates)
    for (unsigned missed = 1; missed < panel::kWakeTries; ++missed) {
      model::Dpu io = asleep(hz);
      const LivePath p = readPath(io);
      const uint32_t frames = io.intf[1].frames;
      const size_t sent = io.dcs.size();
      io.porchHiddenUntil = io.ns + (uint64_t(missed) * panel::kDmaDoneTimeoutUs + 200) * 1000;
      const panel::Result r = panel::panelOn(io, p, options(), false, {});
      CHECK(r.ok && r.tries[0] == missed + 1 && r.tries[1] == 1 && !r.notSent);
      CHECK(io.dcs.size() == sent + 4 && !io.commandsInFrame && io.lit() && io.intf[1].frames > frames);
    }
}

static void testNoWindow()
{
  for (const unsigned hz : kRates)
    for (const bool second : {false, true}) {   // 0x11 not sent, or sent and 0x29 not
      model::Dpu io = asleep(hz);
      const LivePath p = readPath(io);
      const size_t sent = io.dcs.size();
      const uint64_t start = io.nowUs();
      if (second) {
        // the porch goes away once 0x11 went out
        struct Late : model::Dpu {
          void sleepMs(uint32_t ms)
          {
            if (ms >= 100) porchHiddenUntil = UINT64_MAX;
            model::Dpu::sleepMs(ms);
          }
        } late;
        static_cast<model::Dpu &>(late) = io;
        const panel::Result r = panel::panelOn(late, p, options(), false, {});
        CHECK(!r.ok && r.notSent && r.step == 3 && r.tries[1] == panel::kWakeTries && late.dcs.size() == sent + 2);
        io = late;
      } else {
        io.porchHiddenUntil = UINT64_MAX;
        const panel::Result r = panel::panelOn(io, p, options(), false, {});
        CHECK(!r.ok && r.notSent && r.step == 2 && r.tries[0] == panel::kWakeTries && io.dcs.size() == sent);
        CHECK(io.half[0].sleeping && io.half[1].sleeping);
        CHECK(io.nowUs() - start < panel::kWakeTries * (panel::kDmaDoneTimeoutUs + 2000));
      }
      CHECK(!io.lit() && !io.commandsInFrame && modes::matchesScanout(io, readPath(io), hz));
      for (unsigned l = 0; l < 2; ++l) CHECK(io.rd(dsiReg(l, kDsiTpgCtrl)) == 0 && io.dsi[l].fifo.empty());
      io.porchHiddenUntil = 0;
      const panel::Result again = panel::panelOn(io, p, options(), false, {});
      CHECK(again.ok && !again.notSent && io.lit());
    }
  // A command that was triggered is no longer "not sent", whatever became of it.
  model::Dpu io = asleep(144);
  io.dmaHang[1] = true;
  const panel::Result r = panel::panelOn(io, readPath(io), options(), false, {});
  CHECK(!r.ok && !r.notSent && r.tries[0] == 1);
}

int main()
{
  testEveryPhase();
  testMissedWindows();
  testNoWindow();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("PianoDpu panel wake host tests: all passed\n");
  return 0;
}
