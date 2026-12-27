// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GPU's work drives its clock inside the chosen Energy Mode (PianoGpuCeiling.h): PianoThermal's real power states go through the
// "piano-gpu-power-state" handler, ceiling slots, knob reader and board setting of PianoA830.cpp / PianoA830Board.cpp (cut out below
// with sed) into the production governor, which votes for a GPU that runs its frames at the voted clock.
//   scenevote                  the scenes
//   scenevote --w141 < trace   the W-141 flips (adreno830/tests/replay_w141.py writes the trace)
// cc -std=c11 -O1 -c ../../adreno830/platform/sm8750/Sm8750Tsens.c -o "$(dirname /tmp/scenevote)/sv_tsens.o" && D="$(dirname /tmp/scenevote)" && sed -n '/^knobs::Table gGpuKnobs/,/^\/\/ The GPU.s idle policy/p' ../PianoA830.cpp > "$D/sv_knobs.inc" && sed -n '/^IOReturn ceilingSet(uintptr_t client, uintptr_t khz)$/,/^}/p' ../PianoA830.cpp > "$D/sv_ceiling.inc" && sed -n '/^volatile uint32_t gLowCapMhz/,/^}/p' ../PianoA830.cpp > "$D/sv_policy.inc" && sed -n '/^bool selectGpuKnobs/,/^}/p' ../PianoA830.cpp > "$D/sv_select.inc" && sed -n '/^    uint32_t lowCap = bootArg/,/^    registerGpuPowerPolicy/p' ../PianoA830.cpp > "$D/sv_start.inc" && sed -n '/isEqualTo("piano-gpu-power-state")/,/^  }$/p' ../PianoA830.cpp > "$D/sv_report.inc" && sed -n '/^  board.input_floor_mhz = /p' ../PianoA830Board.cpp > "$D/sv_board.inc" && c++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -DADRENO830_HOST_TEST -DADRENO830_MACOS -I"$D" -I.. -Ihost-include -I../../adreno830 -I../../adreno830/tests -I../../adreno830/platform/sm8750 -I../../../include scenevote.cpp ../../adreno830/A830Dcvs.cpp ../../adreno830/A830PowerState.cpp ../../adreno830/A830Recovery.cpp "$D/sv_tsens.o" -o /tmp/scenevote && /tmp/scenevote
#include "A830PowerFakes.h"
#include "A830QualificationTop.h"
#include "PianoGpuDisplayActivity.h"
#include "PianoGpuCeiling.h"
#include "PianoGpuInputs.h"
#include "PianoGpuKnobs.h"
#include "../../../NativeGopDisplay/GopLateBoost.h"
#include "../../../PianoThermal/Envelope.h"
#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <iterator>

// ---- the kernel the cut-out glue sees ---------------------------------------------------------------------------------------------
namespace {
struct Lock { int held = 0; } ceilingLock, knobLock;
using IOLock = Lock;
void IOLockLock(IOLock *l) { CHECK(!l->held++); }
void IOLockUnlock(IOLock *l) { CHECK(!--l->held); }
unsigned lines;
__attribute__((format(printf, 1, 2))) void gpuLine(const char *, ...) { ++lines; }
__attribute__((format(printf, 1, 2))) void piano_a830_note(const char *, ...) {}
uint32_t bootArg(const char *, uint32_t value) { return value; }
bool PE_parse_boot_argn(const char *, void *, size_t) { return false; }
void registerGpuPowerPolicy() {}
struct Name {
  const char *text;
  bool isEqualTo(const char *other) const { return !std::strcmp(text, other); }
};
}  // namespace
namespace pianoknobctl {
struct Lock {
  explicit Lock(IOLock *l) : lock(l) { IOLockLock(lock); }
  ~Lock() { IOLockUnlock(lock); }
  IOLock *lock;
};
template <class Table> bool readBootRow(Table &, unsigned, const char *) { return true; }
}  // namespace pianoknobctl
unsigned ceilingHolder;
extern "C" void adreno830_note_ceiling_holder(uint32_t client) { ceilingHolder = client; }
A830IdleVotesState idleVotes{};
void adreno830_idle_votes_state(A830IdleVotesState *state) { *state = idleVotes; }
int adreno830_idle_votes_set(uint32_t mask) { idleVotes.mask = mask; return 0; }

namespace {
namespace knobs = pianothermal::knobs;
namespace perf = pianothermal::perf;
#include "sv_knobs.inc"   // closes this namespace itself
namespace {
IOLock *gCeilingLock;
pianogpu::CeilingSlots gCeiling;
uint32_t gCeilingChanges;
#include "sv_ceiling.inc"
#include "sv_policy.inc"
#include "sv_select.inc"

void startPolicy()
{
#include "sv_start.inc"
}
IOReturn powerReport(void *param1, void *param2, void *param3, void *param4)
{
  const Name name{"piano-gpu-power-state"}, *functionName = &name;
#include "sv_report.inc"
  return kIOReturnUnsupported;
}
uint32_t boardFloor()
{
  struct { uint32_t input_floor_mhz = 607; } board;   // Adreno830Board.h's default
#include "sv_board.inc"
  return board.input_floor_mhz;
}

// ---- the scene --------------------------------------------------------------------------------------------------------------------
constexpr Adreno830Level bin2[] = PIANO_GPU_BIN2_LEVELS;
constexpr uint32_t ddr[] = PIANO_GPU_DDR_KBPS;
constexpr A830DcvsTable table{bin2, std::size(bin2), ddr, std::size(ddr)};
constexpr uint64_t ms = 1'000'000, vsync = 8'333'333;
A830PowerState power;
A830Recovery recovery;
A830Dcvs dcvs;
unsigned failures;

#define EXPECT(x, ...) do { ++gChecks; if (!(x)) { ++failures; std::printf("FAIL line %d: %s: ", __LINE__, #x); \
  std::printf(__VA_ARGS__); std::puts(""); } } while (0)

// What the owner chose and what the tablet measures; report() sends what PianoThermal::gpuPowerStateReport sends for it.
struct Scene {
  bool external = false, strong = false, low = false, high = false;
  int soc = 80;
  perf::BatteryHeat heat = perf::BatteryHeat::normal;
  unsigned rung = 0;
  IOReturn report() const
  {
    const auto mode = perf::powerState(external, !external, strong, low, high, false);
    const auto knob = perf::powerState(external, !external, strong, low, high, !external && soc < 30);
    const unsigned state = unsigned(perf::gpuPowerStateGuarded(mode, heat, high));
    const auto word = [](unsigned v) { return reinterpret_cast<void *>(uintptr_t(v)); };
    return powerReport(word(state), word(unsigned(soc + 1)), word(!external),
                       word(pianogpu::powerReport(pianogpu::packReport(unsigned(heat), rung), unsigned(knob))));
  }
};

void boot(const Scene &scene, bool recovers = false, uint8_t slumber = A830SlumberOff)
{
  adreno830_dcvs_set_ceiling(0);
  resetAll();
  power = {}; recovery = {}; dcvs = {};
  adreno830_profile_value = A830ProfileAnnibale;
  gQueuePower = &power;
  A830PowerConfig p;
  p.slumber = slumber;
  CHECK(!power.init(p, gIo, gPowerEnv, gPowerOps));
  CHECK(!recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &power));
  power.start(2, 2);
  if (recovers) {
    power.qualificationGuard([](void *, uint64_t, A830ExitContext) {}, nullptr);
    power.setQualificationCeiling(14, 11);
    power.setQualificationLease(UINT64_MAX);
    recovery.qualification(nullptr, nullptr);
    recovery.qualificationR3b();
    recovery.qualificationDaily();
  }
  gCeiling = {};
  gGpuKnobs.clearOverrides();
  gGpuKnobs.select(perf::PowerState::acStrong);
  gPowerState = 0;
  gPowerApplied = ~0u;
  gCeilingLock = &ceilingLock;
  gGpuKnobLock = &knobLock;
  readGpuKnobs();
  startPolicy();
  // The daily policy's governor (Adreno830Start.cpp): KGSL's 10 ms windows, the whole bin-2 table, 222 MHz under demand.
  A830DcvsConfig c;
  c.qualificationR3b = c.kgsl = c.acd = c.maxGiven = true;
  c.qualification607 = recovers;
  c.maxLevel = 14; c.maxMhz = 1100; c.minMhz = 222; c.initialLevel = 2;
  c.windowMs = 10; c.idleMs = 80; c.sustainKhz = 0; c.wakeBoostKhz = 0;
  c.inputFloorKhz = boardFloor() * 1000;
  A830DcvsOps ops = gDcvsOps;
  ops.qualificationThermal = [](void *) -> uint64_t { return 1ull << 40 | 14; };
  CHECK(!dcvs.init(c, table, gIo, gPowerEnv, ops, &power, &recovery, nullptr) && !dcvs.start());
  adreno830_dcvs_set_display_bound(gEnv.now);   // a830-dcvs-display-bound, on by default
  applyGpuLiveKnobs();
  CHECK(scene.report() == kIOReturnSuccess);
}

struct Frame { uint64_t at, due; double kcycles; uint32_t fence = 0; };
struct Run {
  unsigned frames = 0, late = 0;
  double mhzNs = 0, ns = 0;
  uint64_t at607 = 0;
  uint32_t lowest = 9999, highest = 0;
  double mhz() const { return mhzNs / ns; }
  double share607() const { return 100. * double(at607) / ns; }
};
uint32_t mhzNow() { return power.votedLevel() ? table.levels[power.votedLevel() - 1].khz / 1000 : 0; }

// The GPU executes `plan` in order at the voted clock; the display's late-fence request (GopLateBoost.h) and `at` act on it.
template <class At> Run play(std::vector<Frame> plan, uint64_t span, At at)
{
  Run r;
  const uint64_t start = gEnv.now, dt = 50'000;
  std::deque<Frame> queue;
  goplateboost::State lateBoost;
  uint64_t next = start;
  unsigned wakes = gEnv.wakes;
  size_t n = 0;
  double busy = 0;
  for (uint64_t t = 0; t < span; t += dt) {
    gEnv.now = std::max(gEnv.now, start + t);
    at(t);
    while (n < plan.size() && plan[n].at <= t) {
      Frame f = plan[n++];
      CHECK(!power.acquire());
      f.fence = ++gOps.lastSubmitted;
      dcvs.noteSubmit();
      power.release();
      dcvs.noteFenceDeadline(f.fence, start + f.due);
      queue.push_back(f);
    }
    if (gEnv.wakes != wakes || gEnv.now >= next) next = dcvs.serviceTick(gEnv.now);
    wakes = gEnv.wakes;
    const uint32_t mhz = mhzNow();
    r.mhzNs += double(mhz) * dt; r.ns += dt;
    if (mhz >= 607) r.at607 += dt;
    r.lowest = std::min(r.lowest, mhz); r.highest = std::max(r.highest, mhz);
    for (double left = mhz ? dt : 0; left > 0 && !queue.empty();) {
      Frame &f = queue.front();
      const double need = f.kcycles * 1e6 / mhz;
      if (need > left) { f.kcycles -= left * mhz / 1e6; busy += left; break; }
      busy += need; left -= need;
      const uint64_t done = t + dt - uint64_t(left);
      ++r.frames; r.late += done > f.due;
      if (goplateboost::decide(lateBoost, 607, done - f.at, true, start + done)) adreno830_dcvs_boost(607, goplateboost::kHoldMs);
      gOps.retired = f.fence;
      queue.pop_front();
    }
    const uint64_t ticks = uint64_t(busy * 19.2 / 1000);
    gHw.busyTicks += ticks; busy -= double(ticks) * 1000 / 19.2;
  }
  return r;
}
Run play(std::vector<Frame> plan, uint64_t span) { return play(std::move(plan), span, [](uint64_t) {}); }

// `seconds` of frames of `kcycles`, one every `every` panel periods, `on` of each `on + off` periods; due at the next latch.
std::vector<Frame> frames(double kcycles, unsigned seconds, unsigned every = 1, unsigned on = 1, unsigned off = 0)
{
  std::vector<Frame> plan;
  for (unsigned v = 0; v < seconds * 120; v += every)
    if (v % (on + off) < on) plan.push_back({v * vsync + ms, (v + 1) * vsync, kcycles});
  return plan;
}
// Work that never ends: every OPP the mode allows is asked for.
std::vector<Frame> flood() { return {{ms, 400 * ms, 1e9}}; }

const char *name(const Scene &s)
{
  return perf::powerStateName(perf::powerState(s.external, !s.external, s.strong, s.low, s.high));
}

// Each mode on each supply, charge and pack heat: idle goes to the demand floor, saturation to the mode's own end of the table.
void testModes()
{
  for (const bool external : {false, true})
    for (const bool strong : {false, true})
      for (const int mode : {0, 1, 2})
        for (const int soc : {5, 29, 30, 80})
          for (const auto heat : {perf::BatteryHeat::normal, perf::BatteryHeat::warm}) {
            const Scene s{external, external && strong, mode == 1, mode == 2, soc, heat};
            boot(s);
            const uint32_t top = mode == 1 ? 342 : 1100;
            EXPECT(gCeiling.effective == (mode == 1 ? 342'000u : 0u), "%s at %d %%: ceiling %u kHz", name(s), soc, gCeiling.effective);
            EXPECT(!dcvs.inputFloor() && !dcvs.acFloor(), "%s at %d %%: floors %u/%u kHz", name(s), soc, dcvs.inputFloor(), dcvs.acFloor());
            const Run load = play(flood(), 400 * ms);
            EXPECT(load.highest == top, "%s at %d %%: a saturated GPU reached %u MHz", name(s), soc, load.highest);
            const auto levels = [&] { for (const auto &l : bin2) if (l.khz / 1000 == top) return true; return false; };
            EXPECT(levels(), "%u MHz is no stock OPP", top);
          }
}

// Sparse work (a blinking caret, 1.5 Mcycles twice a second): no late frame and no floor between the frames.
void testSparse()
{
  for (const Scene s : {Scene{true, true}, Scene{}, Scene{.high = true}}) {
    boot(s);
    const Run r = play(frames(1500, 20, 60), 20'000 * ms);
    std::printf("sparse %-12s %4u frames, %u late, %4.0f MHz on average, %4.1f %% of the time at 607 MHz or more\n", name(s), r.frames, r.late,
                r.mhz(), r.share607());
    EXPECT(r.frames == 40 && !r.late, "%s: %u late of %u", name(s), r.late, r.frames);
    EXPECT(r.share607() < 40 && r.lowest <= 222, "%s: %.1f %% at 607 MHz or more, lowest %u MHz", name(s), r.share607(), r.lowest);
  }
}

// A gesture's frames (2.7 Mcycles at 120 Hz) need 324 MHz at the least and 342 MHz cannot keep them in time: a low battery in Automatic
// keeps the governor's whole range, Low Power is the owner's choice of the ceiling.
void testLowBattery()
{
  for (const int soc : {80, 29, 5}) {
    boot(Scene{.soc = soc});
    const Run r = play(frames(2700, 5, 1, 120, 120), 5'000 * ms);
    std::printf("gesture at %2d %%         %4u frames, %u late, %4.0f MHz on average\n", soc, r.frames, r.late, r.mhz());
    EXPECT(r.late <= 1, "Automatic at %d %%: %u late of %u", soc, r.late, r.frames);   // the first frame after a quiet second
  }
}

// The owner switches Low Power on and off and moves the plug under one continuous load.
void testSwitch()
{
  Scene s{.soc = 29};
  boot(s);
  const auto phase = [&](uint32_t top, const char *what) {
    CHECK(s.report() == kIOReturnSuccess);
    play(flood(), 400 * ms);
    EXPECT(mhzNow() == top, "%s: %u MHz", what, mhzNow());
    gOps.retired = gOps.lastSubmitted;
  };
  phase(1100, "Automatic");
  s.low = true;                  phase(342, "Low Power on");
  s.external = s.strong = true;  phase(342, "Low Power, plugged in");
  s.low = false;                 phase(1100, "Low Power off");
  s.external = false;            phase(1100, "unplugged");
  // The other slots keep winning, whatever the mode says.
  CHECK(ceilingSet(pianogpu::kCeilingThermal, 222'000) == kIOReturnSuccess);
  s.low = true;                  phase(222, "thermal trip under Low Power");
  EXPECT(ceilingHolder == pianogpu::kCeilingThermal, "holder %u", ceilingHolder);
  s.low = false;                 phase(222, "thermal trip in Automatic");
  CHECK(ceilingSet(pianogpu::kCeilingThermal, 0) == kIOReturnSuccess);
  s.rung = 5;                    phase(342, "pack at 58 C");
  EXPECT(ceilingHolder == pianogpu::kCeilingPack, "holder %u", ceilingHolder);
  s.rung = 0;                    phase(1100, "pack cool");
  // A report before the ceiling's lock exists changes nothing and is reported as such; the next one applies.
  s.low = true;
  gCeilingLock = nullptr;
  EXPECT(s.report() == kIOReturnNotReady && !gCeiling.effective, "%u kHz", gCeiling.effective);
  gCeilingLock = &ceilingLock;
  phase(342, "Low Power after the lock");
}

// Two frames in flight, their fences overlapping, and Low Power chosen between them: the vote stays under the ceiling at once and the
// deadline request of the later frame ends with its fence.
void testOverlap()
{
  Scene s;
  boot(s);
  std::vector<Frame> plan;
  for (unsigned v = 0; v < 120; ++v) plan.push_back({v * vsync + ms, (v + 2) * vsync, 3000});
  uint32_t above = 0;
  const Run r = play(plan, 1'200 * ms, [&](uint64_t t) {
    if (t == 500 * ms) { s.low = true; CHECK(s.report() == kIOReturnSuccess); }
    if (t > 501 * ms) above = std::max(above, mhzNow());
  });
  EXPECT(r.frames == 120 && r.highest >= 389 && above <= 342, "%u frames, %u MHz before, %u MHz after Low Power", r.frames, r.highest, above);
  // Overlapping one-shot fences: the display OPP is held for the pending ones and is gone once both have retired.
  s.low = false;
  boot(s);
  const Run idle = play({}, 200 * ms);
  EXPECT(idle.highest == 222, "%u MHz without work", idle.highest);
  play({{ms, 9 * ms, 1000}, {2 * ms, 12 * ms, 1000}}, 13 * ms);
  EXPECT(dcvs.stats().deadlineBoosts, "no onset request");
  const Run after = play({}, 1'000 * ms);
  EXPECT(mhzNow() == 222 && after.share607() < 60, "%u MHz, %.1f %% at 607 MHz or more after both fences", mhzNow(), after.share607());
}

// The GMU does not acknowledge a vote: one recovery, no floor or higher clock out of it, and the mode's ceiling still holds.
void testFailedVote()
{
  for (const bool low : {false, true}) {
    const Scene s{.low = low, .soc = 29};
    boot(s, true);
    const uint32_t top = low ? 342 : 1100;
    gOps.fail["perfVote"] = kIOReturnTimeout;
    const Run r = play(frames(3000, 2), 2'000 * ms);
    EXPECT(dcvs.stats().voteFailures == 1 && recovery.stats().recoveries == 1 && !recovery.lost(), "%u failures, %u recoveries",
           dcvs.stats().voteFailures, recovery.stats().recoveries);
    EXPECT(r.highest <= top && r.frames >= 200, "%u MHz, %u frames", r.highest, r.frames);
    EXPECT(!dcvs.inputFloor() && !dcvs.acFloor(), "floors %u/%u kHz after the recovery", dcvs.inputFloor(), dcvs.acFloor());
    CHECK(s.report() == kIOReturnSuccess);   // PianoThermal's next report, 10 s apart at the most
    EXPECT(gCeiling.effective == (low ? 342'000u : 0u), "%u kHz", gCeiling.effective);
  }
}

// Slumber: a wake votes the demand floor, not a mode's floor; a mode chosen while the GPU sleeps is in the wake's own vote.
void testSlumber()
{
  Scene s{true, true};
  boot(s);
  play(frames(1500, 1, 12), 1'000 * ms);
  play({}, 500 * ms);
  CHECK(power.enterSlumber(A830SlumberCxKeep) == kIOReturnSuccess && power.phase() == A830PowerSlumber);
  const size_t votes = gOps.votes.size();
  s.low = true;
  CHECK(s.report() == kIOReturnSuccess);
  dcvs.serviceTick(gEnv.now);
  EXPECT(power.phase() == A830PowerSlumber && gOps.votes.size() == votes, "a report woke the GPU or voted");
  CHECK(!power.acquire());
  power.release();
  EXPECT(mhzNow() <= 342, "woke at %u MHz in Low Power", mhzNow());
  s.low = false;
  CHECK(s.report() == kIOReturnSuccess);
  play({}, 500 * ms);
  CHECK(power.enterSlumber(A830SlumberCxKeep) == kIOReturnSuccess);
  CHECK(!power.acquire());
  power.release();
  EXPECT(mhzNow() == 222, "woke at %u MHz", mhzNow());
}

// `interval panel-tick busy-permille` rows in 12 runs, each ended by 0 0 0. The trace has no per-frame GPU time: a frame's work is the
// measured busy share of its interval at `traceMhz`, the traces' mean clock (piano_gpu_state in the same series).
int replayW141()
{
  constexpr double traceMhz = 900;
  unsigned total = 0, late = 0;
  double mhz = 0;
  for (unsigned run = 0; run < 12; ++run) {
    std::vector<Frame> plan;
    uint64_t at = 0;
    for (unsigned us, tick, busy;;) {
      CHECK(std::scanf("%u%u%u", &us, &tick, &busy) == 3);
      if (!us) break;
      CHECK(busy <= 1000);
      plan.push_back({at, at + us * 1000ull, us * traceMhz * busy / 1e6});
      at += us * 1000ull;
    }
    CHECK(!plan.empty());
    boot(Scene{true, true});
    const Run r = play(plan, at + 50 * ms);
    const Run quiet = play({}, 1'000 * ms);
    std::printf("%c%u %4u frames, %3u late, %4.0f MHz on average, top %u\n", run % 2 ? 'B' : 'A', 1 + run / 2, r.frames, r.late, r.mhz(), r.highest);
    EXPECT(mhzNow() == 222 && quiet.lowest <= 222, "%u MHz after the run", mhzNow());
    total += r.frames; late += r.late; mhz += r.mhz() / 12;
  }
  std::printf("W-141: %u frames, %u late, %.0f MHz on average\n", total, late, mhz);
  return failures != 0;
}
}  // namespace

int main(int argc, char **argv)
{
  if (argc == 2 && !std::strcmp(argv[1], "--w141")) return replayW141();
  testModes();
  testSparse();
  testLowBattery();
  testSwitch();
  testOverlap();
  testFailedVote();
  testSlumber();
  std::printf("%s: %u checks, %u failed\n", failures ? "FAIL" : "PASS", gChecks, failures);
  return failures != 0;
}
