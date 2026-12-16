// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline board integration test for docs/drivers/gpu-dvfs-thermal.md.
// cc -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -c ../../adreno830/platform/sm8750/Sm8750Tsens.c -o "$(dirname /tmp/test_gpu_dvfs_thermal)/test_gpu_dvfs_tsens.o" && c++ -std=c++20 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -DADRENO830_HOST_TEST -DADRENO830_MACOS -I.. -Ihost-include -I../../adreno830 -I../../adreno830/tests -I../../adreno830/platform/sm8750 -I../../../include test_gpu_dvfs_thermal.cpp ../../adreno830/A830Dcvs.cpp ../../adreno830/A830PowerState.cpp ../../adreno830/A830Recovery.cpp "$(dirname /tmp/test_gpu_dvfs_thermal)/test_gpu_dvfs_tsens.o" -o /tmp/test_gpu_dvfs_thermal && /tmp/test_gpu_dvfs_thermal
#include "A830PowerFakes.h"
#include "A830Qualification.h"
#include "A830QualificationTop.h"
#include "PianoGpuCeiling.h"
#include "../../../include/PianoGpuBattery.h"
#include "PianoGpuInputs.h"
#include "../../../PianoPolicy/Policy.h"
#include "../../../PianoThermal/BoardTemps.h"
#include "../../../PianoThermal/Envelope.h"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <thread>
#include <vector>

namespace {

using pianothermal::adc::channelIndex;
using pianothermal::adc::Snapshot;

constexpr Adreno830Level bin2[] = PIANO_GPU_BIN2_LEVELS;
constexpr uint32_t ddr[] = PIANO_GPU_DDR_KBPS;
constexpr A830DcvsTable table{bin2, std::size(bin2), ddr, std::size(ddr)};
constexpr uint32_t expectedMhz[] = {160, 222, 342, 389, 443, 525, 607, 660, 734, 832, 900, 967, 1050, 1100};
static_assert(std::size(bin2) == std::size(expectedMhz));
constexpr uint64_t ms = 1'000'000;
constexpr int adcChannels[] = {channelIndex("batt"), channelIndex("quiet"), channelIndex("charger"),
                               channelIndex("wifi"), channelIndex("msm"), channelIndex("xo")};
static_assert(std::size(adcChannels) == PIANO_SKIN_COUNT);

A830PowerState power;
A830Recovery recovery;
A830Dcvs dcvs;
A830Qualification guard;
pianogpu::CeilingSlots slots;
unsigned unsafeExits;
unsigned lowVotes;

void boot(uint32_t maxMhz = 1100, uint8_t skinTable = 1)
{
  adreno830_dcvs_set_ceiling(0);
  resetAll();
  power = {};
  recovery = {};
  dcvs = {};
  guard = {};
  slots = {};
  unsafeExits = lowVotes = 0;
  adreno830_profile_value = A830ProfileAnnibale;
  gQueuePower = &power;
  CHECK(power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
  A830RecoveryOps recoveryOps = gRecoveryOps;
  recoveryOps.qualificationLowVote = [](void *, bool) {
    CHECK(gEnv.locked && power.qualificationBlocked() && power.qualificationEffectiveCap() == 1);
    ++lowVotes;
    return kIOReturnSuccess;
  };
  CHECK(recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, recoveryOps, &power) == kIOReturnSuccess);
  power.start(1, 2);
  guard.init(&power, &recovery, true, [](void *, A830ExitOrigin origin) {
    CHECK(origin == A830ExitOrigin::Raw105);
    ++unsafeExits;
  });
  guard.fullopp();
  guard.daily();
  CHECK(guard.setTop(14));
  // gpu-gmu13 (2026-12-16): the default no-band top is 13; these cases were written for the 1100 MHz top.
  CHECK(guard.noBandTop() == 13);
  guard.setNoBandTop(14);
  guard.thermal().skinTable = skinTable;

  A830DcvsConfig config;
  config.qualificationR3b = config.qualification607 = config.kgsl = config.acd = true;
  config.maxGiven = true;
  config.maxLevel = 14;
  config.maxMhz = maxMhz;
  config.minMhz = 222;
  config.initialLevel = 1;
  config.windowMs = 10;
  config.idleMs = 80;
  config.sustainKhz = 0;
  A830DcvsOps ops = gDcvsOps;
  ops.qualificationService = [](void *, uint64_t now) { guard.checkLease(now); };
  ops.qualificationThermal = [](void *) { return guard.thermalSnapshot(); };
  CHECK(dcvs.init(config, table, gIo, gPowerEnv, ops, &power, &recovery, nullptr) == kIOReturnSuccess);
  CHECK(dcvs.start() == kIOReturnSuccess);
}

struct Sensors {
  Snapshot adc;
  piano_skin_temps skin{};
  uint32_t gpuValid = 0xff;
  int16_t die = 706;
  // combined8: >= 0 = PianoThermal's skin policy in the version-2 reading, and the qualification thread's table choice
  // (A830R3bThermal::selectTable with the board's machdep.piano_gpu_skin_table and the machdep.piano_gpu_skin_profile value) before
  // each guard round; -1 = the table set by boot(). No keyboard property anywhere in this chain (owner 2026-12-08: the automatic
  // profile is the docked envelope; 1 = root's handheld override, 2 = docked).
  int policy = -1;
  uint32_t boardTable = 1, overrideMode = 0;

  void refreshAdc(int32_t skinMilli, int32_t xoMilli = 40000)
  {
    adc.state = PIANO_BOARD_TEMPS_RUNNING;
    adc.periodMs = 5000;
    ++adc.rounds;
    // Equal synthetic thermistors reproduce the stock blend. Policy 1 reads the calibrated quiet channel.
    const int32_t ntc = ((skinMilli - 1600) * 1000 + 942) / 943;
    for (const int channel : adcChannels) {
      adc.validMask |= 1u << channel;
      adc.atUs[channel] = gEnv.now / 1000;
      adc.milliC[channel] = ntc;
    }
    if (policy == 1) adc.milliC[channelIndex("quiet")] = skinMilli - pianothermal::perf::kExteriorSkinBiasMilli;
    adc.milliC[channelIndex("xo")] = xoMilli;
  }

  void refreshSkin()
  {
    skin.version = PIANO_SKIN_TEMPS_VERSION;
    CHECK(pianothermal::adc::fillSkinTemps(adc, gEnv.now / 1000, &skin, 2, policy >= 0 ? uint32_t(policy) : 0u));
  }

  void heartbeat()
  {
    const Sm8750TsensIo tsens{this, [](void *context, uint32_t offset) -> uint32_t {
      const auto &s = *static_cast<Sensors *>(context);
      const unsigned zone = (offset - Sm8750TsensStatusBase) / Sm8750TsensStatusStride - Sm8750TsensGpuFirst;
      CHECK(zone < Sm8750TsensGpuSensors);
      const int16_t deci = zone == 7 ? s.die : s.die - 20;
      return (s.gpuValid & (1u << zone) ? uint32_t(Sm8750TsensValidBit) : 0u) |
             (uint32_t(deci) & Sm8750TsensTempMask);
    }};
    Sm8750TsensSample gpu{};
    Sm8750TsensReadGpu(&tsens, &gpu);
    piano_gpu_temps board{};
    board.version = PIANO_GPU_TEMPS_VERSION;
    const bool ok = pianothermal::adc::fillGpuTemps(adc, gEnv.now / 1000, &board);
    refreshSkin();
    if (policy >= 0) guard.thermal().selectTable(&skin, boardTable, overrideMode);
    guard.tick(gEnv.now, gpu, board, ok, false, &skin);
  }

  void tick(unsigned elapsedMs = 100)
  {
    gEnv.now += elapsedMs * ms;
    heartbeat();
    service(elapsedMs);
  }

  void setSkin(int32_t skinMilli, int32_t xoMilli = 40000)
  {
    refreshAdc(skinMilli, xoMilli);
    refreshSkin();
    CHECK(skin.virtual_valid && skin.virtual_milli_c == skinMilli);
    tick();
  }

  static void service(unsigned elapsedMs)
  {
    gHw.busyTicks += uint64_t(A830_XO_HZ) * elapsedMs / 1000;
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
  }

  // Wait for the two auto-arm rounds, then let the cool die ladder climb from level 3 to 14.
  void warmup(int32_t skinMilli)
  {
    const uint64_t start = gEnv.now;
    for (unsigned i = 0; i <= 280; ++i) {
      gEnv.now = start + i * 100 * ms;
      if (i % 50 == 0) refreshAdc(skinMilli);
      heartbeat();
      service(100);
      if (i < 50) CHECK(!guard.high() && dcvs.ceiling() <= 3);
      if (i == 50) CHECK(guard.high());
    }
    CHECK(guard.high() && guard.thermal().step == 14 && !guard.reason());
  }
};

void setCeiling(uintptr_t client, uint32_t khz)
{
  bool changed;
  CHECK(slots.set(client, khz, &changed));
  if (changed) adreno830_dcvs_set_ceiling(slots.effective);
}

void expectVote(uint8_t level, uint32_t khz)
{
  if (dcvs.ceiling() != level || dcvs.level() != level || power.votedLevel() != level)
    std::fprintf(stderr, "expected %u, ceiling %u voted %u, table %u skin %d band %u inherited %u pack kHz %u\n",
                 level, dcvs.ceiling(), power.votedLevel(), guard.thermal().skinTable, guard.thermal().skinMilli,
                 guard.thermal().activeBand(), guard.thermal().previousBand, slots.packKhz);
  CHECK(dcvs.ceiling() == level && dcvs.level() == level && power.votedLevel() == level);
  CHECK(dcvs.khz(level) == khz && !gOps.votes.empty() && gOps.votes.back().first == level);
}

void testLadder()
{
  boot();
  for (uint8_t level = 1; level <= table.count; ++level) {
    const uint32_t khz = expectedMhz[level - 1] * 1000;
    CHECK(dcvs.khz(level) == khz && Adreno830FulloppMhz[level] == expectedMhz[level - 1]);
    CHECK(dcvs.levelAtLeast(khz) == level && dcvs.levelAtMost(khz) == level);
    CHECK(dcvs.levelAtMost(khz - 1) == (level == 1 ? 1 : level - 1));
    CHECK(dcvs.levelAtLeast(khz + 1) == (level == table.count ? level : level + 1));
    if (level > 1) CHECK(dcvs.khz(level - 1) < khz);
  }
  CHECK(dcvs.levelAtLeast(0) == 1 && dcvs.levelAtMost(UINT32_MAX) == 14);
  for (uint8_t invalid : {0, 15, 16, 255}) {
    CHECK(!dcvs.khz(invalid) && !dcvs.busOf(invalid));
    CHECK(!guard.setTop(invalid) && guard.top() == 14);
  }
  Adreno830Board board{};
  board.flags = 1u << Adreno830KnobDcvsMax;
  board.qualification_r3b = board.qualification_fullopp = 1;
  board.knobs.dcvs_max_mhz = 1100;
  board.knobs.maxlevel = 14;
  CHECK(adreno830_qualification_top(&board) == 14);
  for (uint32_t invalid : {0u, 15u, 256u + 14, UINT32_MAX}) {
    board.knobs.maxlevel = invalid;
    CHECK(adreno830_qualification_top(&board) == 0);
  }
  A830DcvsConfig config;
  for (uint8_t invalid : {0, 15, 255}) {
    config.initialLevel = invalid;
    A830Dcvs rejected;
    CHECK(rejected.init(config, table, gIo, gPowerEnv, gDcvsOps, &power, nullptr, nullptr) == kIOReturnBadArgument);
  }

  // An unrestricted, cool guard lets DCVS visit every OPP via consecutive cap requests.
  Sensors sensors;
  sensors.warmup(22000);
  expectVote(14, 1100000);
  for (uint8_t level = 13; level >= 1; --level) {
    setCeiling(2, expectedMhz[level - 1] * 1000);
    sensors.tick();
    expectVote(level, expectedMhz[level - 1] * 1000);
  }
  for (uint8_t level = 2; level <= 14; ++level) {
    setCeiling(2, expectedMhz[level - 1] * 1000);
    sensors.tick();
    expectVote(level, expectedMhz[level - 1] * 1000);
  }

  // Exercise the 1050 MHz devfreq limit as an explicit frequency cap. The board table still has level 14.
  boot(1050);
  sensors = {};
  sensors.warmup(22000);
  expectVote(13, 1050000);
}

void expectThermalVote(uint8_t level)
{
  CHECK(uint8_t(guard.thermalSnapshot()) == level);
  expectVote(level, expectedMhz[level - 1] * 1000);
}

void testSkinBands()
{
  struct Band {int32_t enter, release; uint8_t level;};
  const Band docked[] = {{35000, 33000, 13}, {45000, 43000, 12}, {47000, 45000, 11}, {49000, 47000, 10},
                         {51000, 49000, 9}, {53000, 51000, 7}, {55000, 53000, 6}};
  const Band handheld[] = {{25000, 23000, 13}, {45000, 42000, 9}};
  // the handheld envelope (skin table 2, 2026-12-08): the docked envelope's battery-driven rows 2 C lower; no longer the CPU curve's points
  const Band envelope[] = {{44000, 42000, 13}, {46000, 44000, 11}, {48000, 46000, 9}, {51000, 49000, 7}, {54000, 52000, 3}};
  const Band cover[] = {{46000, 44000, 13}, {48000, 46000, 11}, {50000, 48000, 9}, {53000, 51000, 7}, {56000, 54000, 3}};
  for (uint8_t selector : {0, 1, 2, 3}) {
    boot(1100, selector);
    Sensors sensors;
    sensors.warmup(22000);
    const Band *bands = selector == 3 ? cover : selector == 2 ? envelope : selector ? docked : handheld;
    const unsigned count = selector == 3 ? std::size(cover) : selector == 2 ? std::size(envelope) : selector ? std::size(docked) : std::size(handheld);
    for (unsigned i = 0; i < count; ++i) {
      const Band &band = bands[i];
      const uint8_t previous = i ? bands[i - 1].level : 14;
      sensors.setSkin(band.enter - 1);
      expectThermalVote(previous);
      sensors.setSkin(band.enter);
      expectThermalVote(band.level);
      if (selector == 1) CHECK(guard.thermal().band == i + 1);
      if (selector == 2) CHECK(guard.thermal().envBand == i + 1 && guard.thermal().activeBand() == i + 1);
      sensors.setSkin(band.enter - 1);
      expectThermalVote(band.level);
      sensors.setSkin(band.release);
      expectThermalVote(band.level);
      sensors.setSkin(band.release - 1);
      expectThermalVote(previous);
      sensors.setSkin(band.enter);
      expectThermalVote(band.level);
    }
    sensors.setSkin(22000);
    expectThermalVote(14);
    sensors.setSkin(22000, 77999);
    expectThermalVote(14);
    sensors.setSkin(22000, 78000);
    expectThermalVote(9);
    sensors.setSkin(22000, 70000);
    expectThermalVote(9);
    sensors.setSkin(22000, 69999);
    expectThermalVote(14);
  }
}

void testSkinFaults()
{
  boot();
  Sensors sensors;
  sensors.warmup(22000);
  expectThermalVote(14);
  const uint32_t wifi = 1u << channelIndex("wifi");
  const uint32_t charger = 1u << channelIndex("charger");

  // A stale skin thermistor expires after two ADC periods while the guard's msm/quiet input stays healthy.
  sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid);
  sensors.tick(1);
  sensors.refreshSkin();
  CHECK(!sensors.skin.virtual_valid);
  sensors.tick();
  expectThermalVote(9);
  CHECK(guard.high() && guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);

  // A partial snapshot and an out-of-range XO both prevent a return to full operation.
  sensors.refreshAdc(22000);
  sensors.adc.validMask &= ~wifi;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(9);
  sensors.setSkin(22000, 125001);
  CHECK(!guard.thermal().skinValid);
  expectThermalVote(9);
  sensors.refreshAdc(22000);
  sensors.adc.validMask &= ~charger;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(9);
  sensors.adc.pinHeldMask = charger;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid && !((sensors.skin.virtual_used >> PIANO_SKIN_CHARGER) & 1u));
  sensors.tick();
  expectThermalVote(14);

  // Unknown skin retains the previous lower ceiling across table changes until a fresh reading can release it.
  sensors.setSkin(55000);
  expectThermalVote(6);
  sensors.adc.disabledMask = wifi;
  guard.thermal().skinTable = 0;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(6);
  CHECK(guard.thermal().band == 7 && guard.thermal().skin45 && guard.high());
  guard.thermal().skinTable = 1;
  sensors.tick();
  expectThermalVote(6);
  sensors.adc.disabledMask = 0;
  sensors.setSkin(53000);
  expectThermalVote(6);
  sensors.setSkin(52999);
  expectThermalVote(7);
}

void testInconsistentSkinSnapshot()
{
  Sensors sensors;
  sensors.refreshAdc(22000);
  sensors.refreshSkin();
  A830R3bThermal thermal;
  thermal.useAndroid();
  thermal.skinTick(&sensors.skin);
  CHECK(thermal.skinValid && thermal.skinCap == 13);   // gpu-gmu13: the default no-band top
  // A producer can only omit the charger from the validity mask if its
  // virtual sensor also omitted it from the calculation.
  auto inconsistent = sensors.skin;
  inconsistent.valid &= ~(1u << PIANO_SKIN_CHARGER);
  thermal.skinTick(&inconsistent);
  CHECK(!thermal.skinValid && thermal.skinCap == 9);
  inconsistent = sensors.skin;
  inconsistent.disabled = 1u << PIANO_SKIN_XO;
  thermal.skinTick(&inconsistent);
  CHECK(!thermal.skinValid && thermal.skinCap == 9);
  thermal.skinTick(&sensors.skin);
  CHECK(thermal.skinValid && thermal.skinCap == 13);   // gpu-gmu13: the default no-band top
}

void testHotSkinWithInvalidXo()
{
  boot();
  Sensors sensors;
  sensors.warmup(34000);
  expectThermalVote(14);
  CHECK(guard.thermal().skinValid);

  const uint32_t xo = 1u << channelIndex("xo");
  sensors.refreshAdc(55000);
  sensors.adc.validMask &= ~xo;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid && sensors.skin.virtual_milli_c == 55000 &&
        !(sensors.skin.valid & (1u << PIANO_SKIN_XO)));
  const size_t votes = gOps.votes.size();
  sensors.tick();
  CHECK(!guard.thermal().skinValid && power.qualificationCap() == 6);
  CHECK(gOps.votes.size() == votes + 1 && dcvs.khz(gOps.votes.back().first) <= 525000);
  expectThermalVote(6);

  sensors.setSkin(53000);
  CHECK(guard.thermal().skinValid);
  expectThermalVote(6);
  // Cooling with XO still missing must hold the binding cap until both inputs are valid.
  sensors.refreshAdc(32000);
  sensors.adc.validMask &= ~xo;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(!guard.thermal().skinValid);
  expectThermalVote(6);

  sensors.setSkin(32000);
  CHECK(guard.thermal().skinValid && guard.thermal().skinCap == 14 && power.qualificationCap() == 14);
  CHECK(guard.high() && !guard.reason());
}

void testAdvancingAdcRounds()
{
  boot();
  Sensors sensors;
  sensors.setSkin(22000);
  const Snapshot first = sensors.adc;
  for (unsigned i = 0; i < 49; ++i) sensors.tick();
  CHECK(!guard.high() && guard.thermal().entryRounds == 1);

  sensors.refreshAdc(22000);
  const Snapshot second = sensors.adc;
  sensors.adc.rounds = first.rounds;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(guard.thermal().healthy && !guard.high() && dcvs.ceiling() == 3);

  for (const char *channel : {"msm", "quiet"}) {
    sensors.adc = second;
    const int i = channelIndex(channel);
    sensors.adc.atUs[i] = first.atUs[i];
    sensors.refreshSkin();
    sensors.tick();
    CHECK(guard.thermal().healthy && !guard.high() && dcvs.ceiling() == 3);
  }

  sensors.adc = second;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(guard.thermal().healthy && guard.ready() && guard.high());
}

void expectHardFallback(Sensors &sensors, A830QualReason reason, unsigned exits = 0)
{
  sensors.tick();
  CHECK(!guard.high() && power.qualificationLatched() && guard.reason() == reason);
  CHECK(unsafeExits == exits && lowVotes == 0 && !recovery.pending() && !power.qualificationBlocked());
  CHECK(power.votedLevel() == 1 && power.votedBus() == 2 && dcvs.level() == 1 && dcvs.ceiling() == 1);
  sensors.die = 706;
  sensors.gpuValid = 0xff;
  sensors.setSkin(22000);
  sensors.setSkin(22000);
  CHECK(!guard.high() && guard.ready() && !guard.arm() && guard.reason() == reason);
  CHECK(dcvs.level() == 1 && dcvs.ceiling() == 1 && lowVotes == 0 && unsafeExits == exits);
}

void testHardFaults()
{
  for (uint32_t valid : {0xfeu, 0u}) {
    boot();
    Sensors sensors;
    sensors.warmup(22000);
    sensors.gpuValid = valid;
    expectHardFallback(sensors, A830QualSensor);
  }

  boot();
  Sensors sensors;
  sensors.warmup(22000);
  sensors.die = -401;
  expectHardFallback(sensors, A830QualSensor);

  for (const char *channel : {"msm", "quiet"}) {
    boot();
    sensors = {};
    sensors.warmup(22000);
    const int sensor = channelIndex(channel);
    sensors.adc.atUs[sensor] = (gEnv.now + 100 * ms) / 1000 - 10'000'000;
    sensors.tick();
    CHECK(guard.high());
    expectHardFallback(sensors, A830QualSensor);

    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.adc.milliC[sensor] = 125001;
    expectHardFallback(sensors, A830QualSensor);

    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.adc.validMask &= ~(1u << sensor);
    expectHardFallback(sensors, A830QualSensor);
  }

  boot();
  sensors = {};
  sensors.warmup(22000);
  // A late heartbeat expires the permit even with otherwise fresh readings.
  gEnv.now += 151 * ms;
  expectHardFallback(sensors, A830QualSensor);

  for (int16_t die : {1000, 1049, 1050}) {
    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.die = die;
    if (die == 1050) {
      sensors.gpuValid = 0x80;  // a single VALID hotspot still invokes the independent unsafe exit
      sensors.adc.validMask = 0;
    }
    expectHardFallback(sensors, A830QualGpuHot, die == 1050 ? 1 : 0);
  }

  boot();
  sensors = {};
  sensors.warmup(22000);
  sensors.setSkin(22000, 89999);
  expectThermalVote(9);
  sensors.refreshAdc(22000, 90000);
  sensors.refreshSkin();
  expectHardFallback(sensors, A830QualBoardHot);
}

// The soft die ladder enters on the filtered value (gpu-soft-ladder, 2026-12-15): from a settled 706 the filter crosses 950*16 on
// the 7th tick of 999 and the first step lands on that tick, never on the first raw sample; the 500 ms cadence puts the next steps
// 5 ticks apart, on ticks whose raw is already 949 (the filter alone holds the ladder). 14 -> 13, and the stop level (gpu-soft-floor)
// holds it there (machdep.piano_gpu_soft_floor_level's own walk is covered by testSoftFloorStopLevel).
void testFilteredDieStep()
{
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  Sensors sensors;
  sensors.warmup(22000);
  expectThermalVote(14);
  sensors.die = 999;
  for (unsigned tick = 1; tick <= 6; ++tick) {
    sensors.tick();
    CHECK(guard.thermal().filter16 < 950 * 16 && guard.thermal().step == 14 && !guard.thermal().downs && guard.high());
  }
  sensors.tick();  // tick 7: the filter reaches 15360 and steps
  CHECK(guard.thermal().raw == 999 && guard.thermal().filter16 >= 950 * 16 && guard.thermal().downs == 1);
  CHECK(guard.thermal().step == 13 && guard.high());
  expectThermalVote(13);
  for (unsigned tick = 8; tick <= 10; ++tick) {
    sensors.tick();
    CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1);
  }
  sensors.die = 949;
  sensors.tick();  // tick 11: raw under the line, the filter still over it, 400 ms since the step
  CHECK(guard.thermal().raw < 950 && guard.thermal().filter16 >= 950 * 16 && guard.thermal().downs == 1);
  sensors.tick();  // tick 12: 500 ms since the step, the filtered value alone would step down; the stop holds 13
  CHECK(guard.thermal().raw < 950 && guard.thermal().filter16 >= 950 * 16);
  CHECK(guard.thermal().downs == 1 && guard.thermal().step == 13 && guard.high());
  expectThermalVote(13);
  for (unsigned tick = 13; tick <= 17; ++tick) {
    sensors.tick();
    CHECK(guard.thermal().step == 13 && guard.thermal().filter16 >= 950 * 16 && guard.high());
  }
  CHECK(guard.thermal().downs == 1 && guard.thermal().raw < 950);
  expectThermalVote(13);
}

// gpu-soft-ladder (2026-12-15, the GB 7.1 Metal clock-residency analysis, item #4): the fullopp soft die ladder enters on the
// filtered value alone and the filter rounds toward its target. Across the four runs' 904 GS samples the filter never reached
// 95.0 C (max 94.8 C), yet a 100-200 ms raw spike at 95-98 C dropped a level, and the 2 s filtered release then held it there.
//   - a 1-tick and a 2-tick spike of 97.2 C from a settled 92.0 C peak at 93.3 / 94.3 C in the filter: no step, no exit;
//   - 3 consecutive ticks (300 ms) cross 95.0 C in the filter, and the step lands on that tick;
//   - a sustained 95.0 C converges to 950*16 exactly (the truncating update froze at 15197) 8 ticks after a settled 94.9 C, the
//     step lands on that tick, then one level per 500 ms;
//   - a sustained 90.0 C converges to 900*16 exactly (the old update froze at 14403, above the release line) and the ladder
//     recovers after the 2 s dwell;
//   - the hard exits stay raw: one sample of 100.0 C is the guard exit, one of 105.0 C the halt.
void testSoftLadderFiltered()
{
  const auto settle = [](Sensors &s, int16_t die, unsigned ticks) {
    s.die = die;
    for (unsigned i = 0; i < ticks; ++i) {
      if (i % 50 == 0) s.refreshAdc(22000);  // the ADC round every 5 s as in warmup: the board inputs stay fresh
      s.tick();
    }
  };
  const auto coolAt14 = [&] {
    CHECK(guard.thermal().step == 14 && !guard.thermal().downs && !guard.reason() && guard.high());
    expectThermalVote(14);
  };
  // 1. a transient spike never steps the ladder
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  Sensors sensors;
  sensors.warmup(22000);
  coolAt14();
  settle(sensors, 920, 40);
  CHECK(guard.thermal().filter16 == 920 * 16);  // settled: the filter converges to 920*16
  coolAt14();
  settle(sensors, 972, 1);
  CHECK(guard.thermal().filter16 == 14928);  // 93.3 C in the filter
  coolAt14();
  settle(sensors, 920, 40);
  CHECK(guard.thermal().filter16 == 920 * 16);
  coolAt14();
  settle(sensors, 972, 2);
  CHECK(guard.thermal().filter16 == 15084);  // 94.3 C in the filter
  coolAt14();
  settle(sensors, 920, 40);
  CHECK(guard.thermal().filter16 == 920 * 16);
  coolAt14();
  settle(sensors, 972, 1);
  settle(sensors, 920, 1);
  settle(sensors, 972, 1);
  CHECK(guard.thermal().filter16 == 15045);  // 94.0 C: a spike, a cool tick, a spike
  coolAt14();
  settle(sensors, 920, 40);
  CHECK(guard.thermal().filter16 == 920 * 16);
  coolAt14();
  // 2. a sustained hotspot crosses the filter on its third tick and the step lands on it
  settle(sensors, 972, 2);
  CHECK(guard.thermal().filter16 == 15084 && guard.thermal().step == 14 && !guard.thermal().downs && !guard.reason());
  sensors.tick();
  CHECK(guard.thermal().filter16 >= 950 * 16 && guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  expectThermalVote(13);
  // separately, from a settled 94.9 C: a sustained 95.0 C reaches 950*16 exactly at tick 8, the step on that tick; the stop level
  // (gpu-soft-floor, set to 13 = 1050 MHz) then holds it there (the walk below 13 is testSoftFloorStopLevel's control arm)
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  coolAt14();
  settle(sensors, 949, 40);
  CHECK(guard.thermal().filter16 == 949 * 16 && guard.thermal().downs == 0);
  coolAt14();
  settle(sensors, 950, 7);
  CHECK(guard.thermal().filter16 == 15199 && guard.thermal().downs == 0);
  coolAt14();
  sensors.tick();  // tick 8: 950*16 exactly, the step on it
  CHECK(guard.thermal().filter16 == 950 * 16 && guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  expectThermalVote(13);
  settle(sensors, 950, 4);
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1);
  expectThermalVote(13);
  sensors.tick();  // tick 13: 500 ms after the step, the attempt runs and the stop holds
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  expectThermalVote(13);
  // 3. an exact 90.0 C converges to 900*16 exactly: the release line is reached (14403 never was), then the 2 s dwell
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  settle(sensors, 949, 40);
  settle(sensors, 950, 8);
  const unsigned ups = guard.thermal().ups;  // the climb's own steps: the recovery below is exactly one more
  CHECK(guard.thermal().filter16 == 950 * 16 && guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.thermal().ups == ups);
  settle(sensors, 900, 20);
  CHECK(guard.thermal().filter16 == 14401 && guard.thermal().step == 13 && !guard.thermal().coolSince && guard.thermal().ups == ups);
  expectThermalVote(13);
  sensors.tick();  // tick 21: 900*16 exactly, the cooling dwell starts
  CHECK(guard.thermal().filter16 == 900 * 16 && guard.thermal().step == 13 && guard.thermal().coolSince == gEnv.now);
  settle(sensors, 900, 19);
  CHECK(guard.thermal().filter16 == 900 * 16 && guard.thermal().step == 13 && guard.thermal().ups == ups);
  sensors.tick();  // tick 41: 2.0 s cool
  CHECK(guard.thermal().step == 14 && guard.thermal().ups == ups + 1 && guard.thermal().downs == 1 && guard.high() && !guard.reason());
  expectThermalVote(14);
  settle(sensors, 900, 4);  // 45 ticks of 90.0 C in all
  CHECK(guard.thermal().filter16 == 900 * 16 && guard.thermal().step == 14 && guard.thermal().ups == ups + 1);
  // 4. the hard exits stay raw: one sample of 100.0 C is the guard exit, one of 105.0 C the halt
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  settle(sensors, 920, 40);
  coolAt14();
  sensors.die = 1000;
  expectHardFallback(sensors, A830QualGpuHot);  // the single raw sample: the guard exit, no halt
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  settle(sensors, 920, 40);
  coolAt14();
  sensors.die = 1050;
  sensors.tick();
  CHECK(guard.thermal().halt && unsafeExits == 1 && !guard.high() && power.qualificationLatched());
  CHECK(guard.reason() == A830QualGpuHot && lowVotes == 0 && !recovery.pending());
  expectThermalVote(1);
}

void testGmu14Burst()
{
  PianoGpuGmu14Burst budget;
  constexpr uint64_t gap = 100 * ms;
  CHECK(!budget.admit(gap, 0, 720, 720 * 16, true));
  CHECK(!budget.admit(gap, 126 * ms, 720, 720 * 16, true));
  CHECK(!budget.admit(gap, gap, 721, 720 * 16, true));
  CHECK(!budget.admit(gap, gap, 720, 720 * 16 + 1, true));
  CHECK(!budget.admit(gap, gap, 720, 720 * 16, false));
  CHECK(budget.admit(gap, gap, 720, 720 * 16, true));
  CHECK(!budget.admit(gap + 4000 * ms - 1, gap, 720, 720 * 16, true));
  CHECK(budget.admit(gap + 4000 * ms, gap, 720, 720 * 16, true));

  boot(1100, 3);
  guard.thermal().enableGmu14Burst();
  Sensors sensors;
  sensors.die = 750;
  sensors.warmup(34000);
  expectThermalVote(13);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseBurst14);
  sensors.refreshAdc(34000);
  sensors.die = 720;
  for (unsigned i = 0; i < 28 && guard.thermal().filter16 > 720 * 16; ++i) {
    sensors.tick();
    if (guard.thermal().filter16 > 720 * 16) expectThermalVote(13);
  }
  expectThermalVote(14);
  for (unsigned i = 1; i < 40; ++i) {
    sensors.tick();
    expectThermalVote(13);
  }
  sensors.tick();
  expectThermalVote(14);
  CHECK(guard.thermal().step == 14 && !guard.thermal().downs);
  // The DCVS vote drops even if the next guard round is late. The thermal
  // lease is still live and the qualification has no incident.
  gEnv.now += PianoGpuGmu14Burst::MaxGapNs;
  Sensors::service(10);
  expectVote(13, 1050000);
  CHECK(power.qualificationCap() == 14 && uint8_t(guard.thermalSnapshot()) == 14);
  CHECK(guard.high() && !guard.reason());

  sensors.setSkin(48000);
  expectThermalVote(11);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseSkinBand);
  sensors.die = 920;
  sensors.setSkin(34000);
  for (unsigned i = 0; i < 30; ++i) sensors.tick();
  sensors.die = 972;
  sensors.tick();
  sensors.tick();
  CHECK(guard.thermal().filter16 == 15084 && guard.thermal().step == 14 && !guard.thermal().downs);
  expectThermalVote(13);
  sensors.die = 1000;
  expectHardFallback(sensors, A830QualGpuHot);

  boot(1100, 3);
  guard.thermal().enableGmu14Burst();
  sensors = {};
  sensors.warmup(34000);
  sensors.die = 1050;
  expectHardFallback(sensors, A830QualGpuHot, 1);
}

// gpu-soft-floor (2026-12-15, the kernel lane's GB 7.1 second-half clock ladder): on the android (fullopp) path the soft
// die ladder's down-step stops at the stop level (13 = 1050 MHz, Android's held level; default 3) instead of walking to 342.
//   - sustained filter >= 95 C: the ladder stops at 13 (one step down from 14, then no more);
//   - the stop level is the same-boot control arm: set to 3 (machdep.piano_gpu_soft_floor_level) and the ladder still
//     walks to 342, one level per 500 ms;
//   - the hard exits still cap to 1 while the floor is 13 (one raw sample of 100.0 C is the guard exit);
//   - the release still climbs from 13 to the top after the filter is at or below 90.0 C for 2 s;
//   - a top below the stop (boot top 9 = 734): no soft down-step at all (the ladder is not inert protection: skinCap,
//     boardCap and the hard exits still cap), and the release still climbs to that top;
//   - the non-android R3b-607 line keeps its floor of 3 whatever the stop level says.
void testSoftFloorStopLevel()
{
  const auto settle = [](Sensors &s, int16_t die, unsigned ticks) {
    s.die = die;
    for (unsigned i = 0; i < ticks; ++i) {
      if (i % 50 == 0) s.refreshAdc(22000);  // the ADC round every 5 s as in warmup: the board inputs stay fresh
      s.tick();
    }
  };
  // (a) under sustained filter >= 95 C the ladder stops at 13 (1050 MHz): the filter converges the way the
  // gpu-soft-ladder test pins it (settled 94.9 C, 950*16 exactly at tick 8), and the step lands on that tick.
  boot();
  CHECK(guard.softFloorLevel() == 3);   // the default (2026-12-16: stop 13 cost GB RAW -30 % on pad2)
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  Sensors sensors;
  sensors.warmup(22000);
  settle(sensors, 949, 40);
  settle(sensors, 950, 8);   // tick 8: 950*16 exactly, the step lands on it, then the stop holds
  CHECK(guard.thermal().filter16 == 950 * 16 && guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  expectThermalVote(13);
  settle(sensors, 950, 20);   // 2 s more of the sustained line: the 500 ms attempts run, step (13) is not above the stop
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high() && !guard.reason());
  expectThermalVote(13);
  // (b) the control arm: the stop level set to 3 (machdep.piano_gpu_soft_floor_level) walks the ladder to 342 again
  guard.setSoftFloorLevel(3);
  settle(sensors, 950, 5);   // 500 ms after the last attempt: the walk starts
  CHECK(guard.thermal().step == 12 && guard.thermal().downs == 2 && guard.high());
  expectThermalVote(12);
  settle(sensors, 950, 5);
  CHECK(guard.thermal().step == 11 && guard.thermal().downs == 3 && guard.high());
  expectThermalVote(11);
  settle(sensors, 950, 40);   // the walk continues to the old floor: eight more levels, one per 500 ms
  CHECK(guard.thermal().step == 3 && guard.thermal().downs == 11 && guard.high() && !guard.reason());
  expectThermalVote(3);
  // (c) the hard exits still cap to 1 while the floor is 13 (one raw sample of 100.0 C)
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  settle(sensors, 949, 40);
  settle(sensors, 950, 8);
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  sensors.die = 1000;
  expectHardFallback(sensors, A830QualGpuHot);   // the single raw sample: the guard exit, cap 1, no halt
  // (d) the release still climbs from 13 to the top after the filter is at or below 90.0 C for 2 s (the exact
  // 900*16 convergence the gpu-soft-ladder test pins: the dwell starts there, 2 s later the step up)
  boot();
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  sensors = {};
  sensors.warmup(22000);
  settle(sensors, 949, 40);
  settle(sensors, 950, 8);
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1 && guard.high());
  const unsigned ups = guard.thermal().ups;
  settle(sensors, 900, 20);
  CHECK(guard.thermal().filter16 == 14401 && guard.thermal().step == 13 && !guard.thermal().coolSince && guard.thermal().ups == ups);
  expectThermalVote(13);
  sensors.tick();   // 900*16 exactly: the cooling dwell starts
  CHECK(guard.thermal().filter16 == 900 * 16 && guard.thermal().step == 13 && guard.thermal().coolSince == gEnv.now);
  settle(sensors, 900, 19);
  CHECK(guard.thermal().step == 13 && guard.thermal().ups == ups);
  sensors.tick();   // the 2 s dwell completes
  CHECK(guard.thermal().step == 14 && guard.thermal().ups == ups + 1 && guard.thermal().downs == 1 && guard.high() && !guard.reason());
  expectThermalVote(14);
  // (e) the non-android R3b-607 line keeps its floor of 3 whatever the stop level says (a standalone guard object)
  {
    A830R3bThermal t;   // android=false: the R3b-607 rules
    t.top = 14;t.step = 5;
    Sm8750TsensSample raw{};
    raw.valid = 0xff;raw.deci[0] = 801;   // raw >= softDeci 800: the R3b entry takes it
    piano_gpu_temps b{};
    b.version = PIANO_GPU_TEMPS_VERSION;b.state = PIANO_BOARD_TEMPS_RUNNING;b.valid = 3;b.period_ms = 5000;b.rounds = 1;
    b.milli_c[0] = 45000;b.milli_c[1] = 30000;b.sample_us[0] = b.sample_us[1] = 5000000;
    for (unsigned i = 0; i < 13; ++i) {   // 13 ticks of 100 ms: the filter update opens at tick 1, the step at ticks 5 and 10
      gEnv.now += 100 * ms;
      raw.deci[0] = 801;
      b.rounds = i + 1;b.sample_us[0] = b.sample_us[1] = uint64_t(i + 1) * 5000000;
      t.tick(gEnv.now, raw, b, true, true);
    }
    CHECK(t.step == 3 && t.downs == 2);   // 5 -> 4 -> 3, the old floor (the stop level says nothing here)
  }
  // (f) a top below the stop: no soft down-step at all (the caps still come from skinCap/boardCap/hard), and a skin rung
  // under the top still caps (protection not removed by the stop)
  boot(1100, 1);
  guard.setSoftFloorLevel(13);   // the 1050 MHz stop under test (the default is 3 since 2026-12-16)
  guard.setTop(9);   // the qualified ceiling 734: below the default stop of 13
  sensors = {};
  {   // warmup's rounds (its own final check wants 14): the cool climb ends at this top
    const uint64_t start = gEnv.now;
    for (unsigned i = 0; i <= 280; ++i) {
      gEnv.now = start + i * 100 * ms;
      if (i % 50 == 0) sensors.refreshAdc(22000);
      sensors.heartbeat();
      sensors.service(100);
    }
  }
  // the stop is not clamped to the top (no sticky lower stop after a later higher top): step <= top < stop
  CHECK(guard.high() && guard.thermal().top == 9 && guard.thermal().step == 9 && guard.thermal().stopLevel == 13 && !guard.reason());
  settle(sensors, 950, 12);
  CHECK(guard.thermal().step == 9 && guard.thermal().downs == 0 && guard.high() && !guard.reason());   // no down-step: step <= top < stop
  expectThermalVote(9);
  const unsigned upsAtTop = guard.thermal().ups;   // the cool climb's own steps
  settle(sensors, 900, 40);
  CHECK(guard.thermal().step == 9 && guard.thermal().ups == upsAtTop && guard.high() && !guard.reason());   // already at the top
  sensors.setSkin(46000);   // the docked table's 46 C rung (level 12) is above the top of 9: the guard's cap stays the top
  expectThermalVote(9);
  CHECK(guard.thermal().skinCap == 12 && guard.thermal().skinTable == 1);
  sensors.setSkin(54000);   // a rung under the top (level 7) still caps: the stop level removes no protection
  expectThermalVote(7);
  CHECK(guard.thermal().skinCap == 7 && guard.thermal().step == 9 && guard.thermal().downs == 0);
}

pianopolicy::Config energyConfig()
{
  pianopolicy::Config config;
  config.act = config.lpmOnly = config.gpuNeeded = true;
  return config;
}

void applyEnergyMode(pianopolicy::Engine &engine, pianopolicy::Inputs inputs, uint32_t profile, uint32_t khz,
                     bool profileChanged = true)
{
  using namespace pianopolicy;
  inputs.gpuClients = pianogpu::kCeilingClients;
  bool profileAction = false;
  const bool slotChanged = engine.gpuWritten() != khz;
  const Actions actions = engine.step(inputs, gEnv.now / ms);
  CHECK(actions.n == unsigned(profileChanged) + unsigned(slotChanged));
  for (unsigned i = 0; i < actions.n; ++i) {
    const Action &action = actions.a[i];
    if (action.kind == Kind::thermalProfile) {
      CHECK(!profileAction && action.value == profile);
      profileAction = true;
      engine.profileDone(action.value, Result::taken);
    } else if (action.kind == Kind::gpuCeiling) {
      CHECK(action.client == pianogpu::kCeilingPolicy && action.value == khz);
      setCeiling(action.client, action.value);
      CHECK(engine.gpuDone(action.value, Result::taken, inputs.thermal, action.client).n == 0);
    } else {
      CHECK(false);
    }
  }
  CHECK(profileAction == profileChanged);
  CHECK(engine.gpuOwnSlot() && engine.gpuWritten() == khz && slots.khz[pianogpu::kCeilingPolicy] == khz);
}

void testEnergyModes()
{
  using namespace pianopolicy;
  for (const Power source : {Power::external, Power::battery}) {
    boot();
    Sensors sensors;
    sensors.warmup(45800);
    Engine engine(energyConfig());
    Inputs input;
    input.power = source;
    input.thermalProfiles = kThermalPerformance;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    expectThermalVote(12);
    input.lpm = true;
    applyEnergyMode(engine, input, kThermalSaver, 342000);
    sensors.tick();
    expectVote(3, 342000);
    CHECK(uint8_t(guard.thermalSnapshot()) == 12 && slots.holder() == pianogpu::kCeilingPolicy);

    // Thermal slot 0 can lower the cap even during Low Power. High Power and Balanced leave that slot in force.
    input.thermal = Thermal::passive;
    setCeiling(pianogpu::kCeilingThermal, 160000);
    sensors.tick();
    expectVote(1, 160000);
    input.hpm = true;
    applyEnergyMode(engine, input, kThermalSaver, 342000, false);
    sensors.tick();
    expectVote(1, 160000);
    input.lpm = false;
    applyEnergyMode(engine, input, kThermalPerformance, 0);
    if (source == Power::external) {
      using namespace pianothermal::perf;
      const PowerState weak = powerState(true, false, false, false, true);
      const uint32_t state = uint32_t(gpuPowerStateGuarded(weak, BatteryHeat::normal, true));
      const uint32_t floor = pianogpu::powerFloorMhz(state, pianogpu::kAcFloorDefaultMhz);
      CHECK(weak == PowerState::acWeak && floor == 607);
      dcvs.setAcFloor(floor * 1000u);
    }
    sensors.tick();
    expectVote(1, 160000);
    input.hpm = false;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    dcvs.setAcFloor(0);
    sensors.tick();
    expectVote(1, 160000);
    CHECK(slots.holder() == pianogpu::kCeilingThermal);
    setCeiling(pianogpu::kCeilingThermal, 0);
    sensors.tick();
    expectThermalVote(12);

    input.thermal = Thermal::normal;
    input.hpm = true;
    applyEnergyMode(engine, input, kThermalPerformance, 0);
    input.power = source == Power::external ? Power::battery : Power::external;
    applyEnergyMode(engine, input, kThermalPerformance, 0, false);
    sensors.tick();
    CHECK(guard.thermal().skinTable == 1);
    expectThermalVote(12);
    guard.thermal().skinTable = 0;
    sensors.tick();
    expectThermalVote(9);
    input.hpm = false;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    sensors.tick();
    expectThermalVote(9);
  }
}

void testEnergyModeSkinTransitions()
{
  using namespace pianopolicy;
  constexpr unsigned automatic = 0, low = 1, high = 2;
  constexpr uint32_t profiles[] = {kThermalBalanced, kThermalSaver, kThermalPerformance};
  constexpr unsigned transitions[] = {automatic, low, high, automatic, high, low, automatic};
  for (const Power source : {Power::external, Power::battery}) {
    for (const uint8_t docked : {0, 1}) {
      boot(1100, docked);
      Sensors sensors;
      sensors.warmup(22000);
      Engine engine(energyConfig());
      Inputs input;
      input.power = source;
      input.thermalProfiles = kThermalPerformance;
      unsigned previous = 3;
      const auto checkMode = [&](unsigned mode, uint8_t skinLevel, uint8_t passive = 0) {
        input.lpm = mode == low;
        input.hpm = mode == high;
        applyEnergyMode(engine, input, profiles[mode], input.lpm ? 342000 : 0, mode != previous);
        previous = mode;
        sensors.tick();
        CHECK(uint8_t(guard.thermalSnapshot()) == skinLevel);
        const uint8_t level = passive ? passive : input.lpm ? 3 : skinLevel;
        expectVote(level, expectedMhz[level - 1] * 1000);
      };
      const int32_t enter = docked ? 55000 : 45000;
      const int32_t release = docked ? 53000 : 42000;
      const uint8_t held = docked ? 6 : 9;
      for (const unsigned mode : transitions) checkMode(mode, 14);
      sensors.setSkin(enter);
      for (const unsigned mode : transitions) checkMode(mode, held);
      sensors.setSkin(release);
      for (const unsigned mode : transitions) checkMode(mode, held);

      sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
      sensors.refreshSkin();
      CHECK(sensors.skin.virtual_valid);
      sensors.tick(1);
      sensors.refreshSkin();
      CHECK(!sensors.skin.virtual_valid);
      for (const unsigned mode : transitions) checkMode(mode, held);

      input.thermal = Thermal::passive;
      setCeiling(pianogpu::kCeilingThermal, 160000);
      for (const unsigned mode : transitions) checkMode(mode, held, 1);
      checkMode(low, held, 1);
      input.thermal = Thermal::normal;
      setCeiling(pianogpu::kCeilingThermal, 0);
      checkMode(low, held);
      checkMode(high, held);
      CHECK(guard.high() && guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);
      sensors.setSkin(release - 1);
      checkMode(high, docked ? 7 : 13);
    }
  }
}

void testSimultaneousTripAndModeChange()
{
  using namespace pianopolicy;
  enum class Fault { none, staleSkin, disabledXo, staleBoard, partialTsens, implausibleTsens };
  struct Band {
    int32_t skinMilli;
    int16_t die;
    uint8_t docked, mobile;
    bool passive;
  };
  constexpr Band bands[] = {{22000, 706, 14, 14, false}, {40000, 950, 13, 13, false},
                            {55000, 999, 6, 9, false}, {55000, 1000, 1, 1, true}};
  constexpr uint32_t profiles[] = {kThermalBalanced, kThermalSaver, kThermalPerformance};
  constexpr unsigned low = 1, high = 2;
  for (const Power source : {Power::external, Power::battery}) {
    for (const bool docked : {false, true}) {
      for (const auto &band : bands) {
        for (const auto fault : {Fault::none, Fault::staleSkin, Fault::disabledXo,
                                 Fault::staleBoard, Fault::partialTsens, Fault::implausibleTsens}) {
          for (unsigned from = 0; from < std::size(profiles); ++from) {
            for (unsigned to = 0; to < std::size(profiles); ++to) {
              boot(1100, docked);
              Sensors sensors;
              sensors.warmup(band.skinMilli);
              Engine engine(energyConfig());
              Inputs input;
              input.power = source;
              input.thermalProfiles = kThermalPerformance;
              const auto apply = [&](unsigned mode, bool changed) {
                input.lpm = mode == low;
                input.hpm = mode == high;
                applyEnergyMode(engine, input, profiles[mode], input.lpm ? 342000 : 0, changed);
              };
              apply(from, true);
              sensors.tick();
              const auto before = gEnv.now;
              sensors.die = band.die;
              if (fault == Fault::staleSkin)
                sensors.adc.atUs[channelIndex("wifi")] = before / 1000 - 10'000'000;
              if (fault == Fault::disabledXo) sensors.adc.disabledMask = 1u << channelIndex("xo");
              if (fault == Fault::staleBoard)
                sensors.adc.atUs[channelIndex("msm")] = before / 1000 - 10'000'000;
              if (fault == Fault::partialTsens) sensors.gpuValid = 0x7f;
              if (fault == Fault::implausibleTsens) sensors.die = -401;
              if (band.passive) {
                input.thermal = Thermal::passive;
                setCeiling(pianogpu::kCeilingThermal, 160000);
              }
              gEnv.now += 100 * ms;
              sensors.heartbeat();
              // Simulate a vote caller that captured its timestamp just before the new heartbeat.
              guard.checkLease(before);
              apply(to, to != from);
              Sensors::service(100);

              const bool hard = band.passive || fault == Fault::partialTsens ||
                                fault == Fault::implausibleTsens || fault == Fault::staleBoard;
              uint8_t guardCap = docked ? band.docked : band.mobile;
              if (fault == Fault::staleSkin || fault == Fault::disabledXo)
                guardCap = std::min<uint8_t>(guardCap, A830R3bThermal::Skin45Level);
              const uint8_t expected = hard ? 1 : to == low ? 3 : guardCap;
              CHECK(dcvs.ceiling() == expected && dcvs.level() <= expected && power.votedLevel() <= expected);
              CHECK(guard.high() == !hard && power.qualificationLatched() == hard);
              if (hard) CHECK(lowVotes == 0 && !recovery.pending() && !power.qualificationBlocked());
            }
          }
        }
      }
    }
  }
}

void testAtomicCapHandoff()
{
  A830PowerState state;
  resetAll();
  CHECK(state.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
  state.setQualificationLease(UINT64_MAX);
  state.setQualificationCeiling(1, 2);
  std::atomic<bool> reading = false, done = false;
  bool escaped = false;
  std::thread reader([&] {
    reading.store(true);
    do {
      uint8_t level = 14, bus = 11;
      state.limitQualification(level, bus);
      escaped |= level > 3 || bus > 3;
    } while (!done.load());
  });
  while (!reading.load()) std::this_thread::yield();
  for (unsigned i = 0; i < 250'000; ++i) {
    state.setQualificationExternal(3, 3);
    state.setQualificationCeiling(14, 11);
    state.setQualificationCeiling(1, 2);
    state.setQualificationExternal(0, 0);
  }
  done.store(true);
  reader.join();
  // At every instant the guard or the external slot clamps the vote.
  CHECK(!escaped && !state.qualificationLatched());
}

void testParkBeforeDcvsStart()
{
  adreno830_dcvs_park();
  boot();
  Sensors sensors;
  // Fresh cool samples and moving both external slots cannot undo a boot-long park.
  for (unsigned i = 0; i <= 60; ++i) {
    if (i % 50 == 0) sensors.refreshAdc(22000);
    setCeiling(pianogpu::kCeilingPolicy, i % 2 ? 342000 : 0);
    setCeiling(pianogpu::kCeilingThermal, i % 2 ? 0 : 160000);
    sensors.tick();
    CHECK(dcvs.ceiling() == 1 && dcvs.level() == 1 && power.votedLevel() == 1);
    power.setWakeTargets(14, 11, 14, 11);
    CHECK(power.qualificationEffectiveCap(A830ExitContext::Power, 14) == 1);
  }
}

void testSustain()
{
  using namespace pianopolicy;
  boot();
  Sensors sensors;
  sensors.warmup(41200);
  Engine engine(energyConfig());
  Inputs input;
  input.hpm = true;
  input.thermalProfiles = kThermalPerformance;
  applyEnergyMode(engine, input, kThermalPerformance, 0);
  expectThermalVote(13);

  // Interpolate the documented endpoints over 600 s of sustained demand. ADC conversions arrive every 5 s,
  // the guard reads the skin API every 100 ms, and DCVS services 10 ms windows in between.
  constexpr unsigned durationMs = 600'000;
  const uint64_t start = gEnv.now;
  for (unsigned elapsedMs = 0; elapsedMs <= durationMs; elapsedMs += 10) {
    gEnv.now = start + elapsedMs * ms;
    if (elapsedMs % 5000 == 0) sensors.refreshAdc(41200 + int32_t(elapsedMs * 4600ull / durationMs));
    if (elapsedMs % 100 == 0) {
      sensors.die = 706 + int16_t(elapsedMs * 135 / durationMs);
      sensors.heartbeat();
    }
    if (elapsedMs) Sensors::service(10);
    // The linear proxy first reaches 45 C at the 500 s ADC round.
    const uint8_t expected = elapsedMs < 500'000 ? 13 : 12;
    expectThermalVote(expected);
    CHECK(guard.high() && guard.thermal().healthy && guard.thermal().skinValid && !guard.reason());
    CHECK(guard.thermal().step == 14 && guard.thermal().downs == 0 && guard.thermal().band == (expected == 13 ? 1 : 2));
    if (elapsedMs == 0) CHECK(guard.thermal().skinMilli == 41200 && guard.thermal().raw == 706);
  }
  CHECK(gEnv.now - start == durationMs * ms && guard.thermal().skinMilli == 45800 && guard.thermal().raw == 841);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseSkinBand);
  CHECK(!lowVotes && !unsafeExits && !dcvs.stats().voteFailures && !recovery.stats().recoveries);

  // Extend beyond the measured envelope. The skin crossing binds immediately and a return to 45.8 C retains it.
  sensors.setSkin(47000);
  expectThermalVote(11);
  sensors.setSkin(45800);
  expectThermalVote(11);
  sensors.setSkin(44999);
  expectThermalVote(12);

  sensors.die = 949;
  sensors.tick();
  CHECK(guard.thermal().step == 14 && !guard.thermal().downs);
  // Sustained 95.0 C (gpu-soft-ladder): the filter (84.1 C a moment ago, 13885 after the 949 tick) reaches 950*16 exactly on the
  // 23rd tick and the first step lands on that tick; the old update stalled at 15197 and never stepped at all.
  sensors.die = 950;
  for (unsigned tick = 1; tick <= 22; ++tick) {
    sensors.tick();
    CHECK(guard.thermal().filter16 < 950 * 16 && guard.thermal().step == 14 && !guard.thermal().downs && guard.high());
  }
  sensors.tick();  // tick 23: 950*16 exactly
  CHECK(guard.thermal().filter16 == 950 * 16 && guard.thermal().step == 13 && guard.thermal().downs == 1);
  expectThermalVote(12);
  // gpu-soft-floor: the default stop (13 = 1050 MHz) would hold the ladder here (testSoftFloorStopLevel); this test pins the
  // walk to the old floor and the recovery from it, so it runs the control arm (machdep.piano_gpu_soft_floor_level=3)
  guard.setSoftFloorLevel(3);
  for (uint8_t step = 13; step >= 3; --step) {
    for (unsigned tick = 1; tick <= 5; ++tick) {
      sensors.tick();
      const uint8_t expected = tick == 5 && step > 3 ? step - 1 : step;
      CHECK(guard.high() && guard.thermal().step == expected);
      const uint8_t cap = std::min<uint8_t>(12, expected);
      expectThermalVote(cap);
    }
  }
  CHECK(guard.thermal().downs == 11 && guard.thermal().cause == A830R3bThermal::CauseLadder);

  // The filtered entry took 22 ticks (2.2 s) more than the raw one: a fresh ADC round keeps the board inputs inside their window.
  sensors.refreshAdc(44999);
  sensors.refreshSkin();
  // Recovery needs filtered die at or below 90 C and two continuously cool seconds with valid skin.
  sensors.die = 901;
  for (unsigned i = 0; i < 30; ++i) {
    sensors.tick();
    expectThermalVote(3);
    CHECK(!guard.thermal().coolSince);
  }
  sensors.die = 899;
  sensors.refreshAdc(44999);
  sensors.adc.validMask &= ~(1u << channelIndex("wifi"));
  sensors.refreshSkin();
  for (unsigned i = 0; i < 30; ++i) {
    sensors.tick();
    expectThermalVote(3);
    CHECK(!guard.thermal().coolSince);
  }
  CHECK(guard.thermal().filter16 <= 900 * 16);
  sensors.setSkin(44999);
  CHECK(guard.thermal().coolSince == gEnv.now);
  expectThermalVote(3);
  const unsigned ups = guard.thermal().ups;
  for (unsigned i = 1; i <= 20; ++i) {
    sensors.tick();
    expectThermalVote(i == 20 ? 4 : 3);
  }
  CHECK(guard.high() && guard.thermal().ups == ups + 1 && !guard.reason());
}

// The handheld envelope (2026-12-08; the owner's 12-05 skin rule): the GPU's table 2 is no longer the CPU curve's rungs. It is the docked
// envelope's battery-driven rows 2 C lower (44 / 46 / 48 / 51 / 54 C -> 1050 / 900 / 734 / 607 / 342 MHz, each band clearing 2 C under its
// trigger, fault 734), so a held pad keeps a 2 C margin over the docked rows. Since the owner's decision of 2026-12-08 (the GPU skin
// policy does not consider handheld use) the guard reaches table 2 only through root's machdep.piano_gpu_skin_profile=1 (overrideMode 1
// here); the automatic profile is the docked envelope (testDockedEnvelope). The whole chain with PianoThermal's one skin switch: the ADC
// snapshot -> fillSkinTemps (version 2, skin_policy) -> the qualification thread's selectTable -> the guard -> DCVS -> the vote.
//   - the rows are exactly the specified ones, and PianoThermal's CPU curve (Envelope.h kEnvelope0/1) is unchanged at 42 / 43 / 44 /
//     44.5 / 45 / 47 C: the two kexts no longer share rungs;
//   - over a 0.1 C sweep up and down (30..60 C, hysteresis state by hysteresis state) the handheld cap is never above the docked
//     envelope's rung at the same skin, and never below the old handheld rows except for the specified 54 C -> 342 MHz rung (in hand
//     from 54 C until the skin falls under 52 C, where the old floor was 607: counted and printed);
//   - the ceiling rung holds against a floor and a boost at the top; a skin fault holds 734 MHz or a tighter hot rung;
//   - policy 0 is today exactly (the same votes as the docked / Android table set directly), the switch works both ways at run time;
//   - the battery lane stays under the skin rows: the pack ladder's rungs and the Low Power ceiling cap the vote whatever the skin row.
constexpr A830R3bThermal::SkinBand kOldHandheld[] = {{42000, 41000, 13}, {43000, 42000, 12}, {44000, 43000, 10}, {44500, 43500, 9},
                                                     {45000, 44000, 9}, {47000, 45000, 7}};   // table 2 until 2026-12-08
constexpr int32_t kCpuTriggers[] = {42000, 43000, 44000, 44500, 45000, 47000}, kCpuClears[] = {41000, 42000, 43000, 43500, 44000, 45000};

// PianoThermal's CPU curve, cluster by cluster: the same triggers and clear points as before.
template <size_t N>
constexpr bool cpuRowsMatch(const pianothermal::perf::Step (&rows)[N])
{
  for (size_t i = 0; i < N; ++i)
    if (rows[i].trigMilli != kCpuTriggers[i] || rows[i].clrMilli != kCpuClears[i]) return false;
  return true;
}
static_assert(std::size(kCpuTriggers) == 6 && std::size(kCpuClears) == 6 && pianothermal::perf::kEnvelopeSteps == 6);
static_assert(cpuRowsMatch(pianothermal::perf::kEnvelope0) && cpuRowsMatch(pianothermal::perf::kEnvelope1));
static_assert(pianothermal::perf::kEnvelope0[pianothermal::perf::kEnvelopeCeiling].khz == 748800 &&
              pianothermal::perf::kEnvelope1[pianothermal::perf::kEnvelopeCeiling].khz == 1017600 &&   // the 45 C rung
              pianothermal::perf::kEnvelope0[5].khz == 384000 && pianothermal::perf::kEnvelope1[5].khz == 1017600);  // the 47 C rung
// The GPU's rows: the handheld envelope (table 2) and, unchanged, the docked envelope (table 3).
static_assert(A830R3bThermal::EnvelopeBands == 5 && A830R3bThermal::Envelope[0].on == 44000 && A830R3bThermal::Envelope[1].on == 46000 &&
              A830R3bThermal::Envelope[2].on == 48000 && A830R3bThermal::Envelope[3].on == 51000 && A830R3bThermal::Envelope[4].on == 54000 &&
              A830R3bThermal::Envelope[0].off == 42000 && A830R3bThermal::Envelope[1].off == 44000 && A830R3bThermal::Envelope[2].off == 46000 &&
              A830R3bThermal::Envelope[3].off == 49000 && A830R3bThermal::Envelope[4].off == 52000 && A830R3bThermal::Envelope[0].level == 13 &&
              A830R3bThermal::Envelope[1].level == 11 && A830R3bThermal::Envelope[2].level == 9 && A830R3bThermal::Envelope[3].level == 7 &&
              A830R3bThermal::Envelope[4].level == 3 && A830R3bThermal::EnvelopeCeilingMilli == 48000 &&
              A830R3bThermal::EnvelopeCeilingLevel == 9 && A830R3bThermal::EnvelopeFaultLevel == 9 &&
              A830R3bThermal::DockedEnvelope[0].on == 46000 && A830R3bThermal::DockedEnvelope[1].on == 48000 &&
              A830R3bThermal::DockedEnvelope[2].on == 50000 && A830R3bThermal::DockedEnvelope[3].on == 53000 &&
              A830R3bThermal::DockedEnvelope[4].on == 56000 && A830R3bThermal::DockedEnvelope[0].level == 13 &&
              A830R3bThermal::DockedEnvelope[1].level == 11 && A830R3bThermal::DockedEnvelope[2].level == 9 &&
              A830R3bThermal::DockedEnvelope[3].level == 7 && A830R3bThermal::DockedEnvelope[4].level == 3);
static_assert(expectedMhz[14 - 1] == 1100 && expectedMhz[13 - 1] == 1050 && expectedMhz[11 - 1] == 900 && expectedMhz[9 - 1] == 734 &&
              expectedMhz[7 - 1] == 607 && expectedMhz[3 - 1] == 342);

// overrideMode is machdep.piano_gpu_skin_profile (0 automatic, 1 handheld, 2 docked), read with the policy.
std::vector<uint8_t> sweepVotes(int policy, uint32_t boardTable, uint8_t directTable, const std::vector<int32_t> &sweep,
                                uint32_t overrideMode = 0)
{
  boot(1100, directTable);
  Sensors sensors;
  sensors.policy = policy;
  sensors.boardTable = boardTable;
  sensors.overrideMode = overrideMode;
  sensors.warmup(22000);
  std::vector<uint8_t> votes;
  for (const int32_t m : sweep) {
    sensors.setSkin(m);
    votes.push_back(dcvs.level());
  }
  return votes;
}

void testEnvelope()
{
  // the two kexts' shared numbers: PianoThermal's GpuPowerState / BatteryHeat are PianoA830's kPower* / kBattery*
  static_assert(uint32_t(pianothermal::perf::GpuPowerState::governor) == pianogpu::kPowerGovernor &&
                uint32_t(pianothermal::perf::GpuPowerState::floor) == pianogpu::kPowerFloor &&
                uint32_t(pianothermal::perf::GpuPowerState::lowCap) == pianogpu::kPowerLowCap);
  static_assert(uint32_t(pianothermal::perf::BatteryHeat::normal) == pianogpu::kBatteryNormal &&
                uint32_t(pianothermal::perf::BatteryHeat::warm) == pianogpu::kBatteryWarm &&
                uint32_t(pianothermal::perf::BatteryHeat::hot) == pianogpu::kBatteryHot &&
                uint32_t(pianothermal::perf::BatteryHeat::critical) == pianogpu::kBatteryCritical);
  // (1) the rows at run time too: the row whose trigger is the ceiling's is the 48 C one and caps at 734 MHz; the fault is the ceiling
  CHECK(A830R3bThermal::EnvelopeCeilingLevel == 9 && A830R3bThermal::EnvelopeFaultLevel == A830R3bThermal::EnvelopeCeilingLevel);
  for (unsigned i = 0; i < A830R3bThermal::EnvelopeBands; ++i)
    if (A830R3bThermal::Envelope[i].on == A830R3bThermal::EnvelopeCeilingMilli)
      CHECK(A830R3bThermal::Envelope[i].level == A830R3bThermal::EnvelopeCeilingLevel && expectedMhz[A830R3bThermal::EnvelopeCeilingLevel - 1] == 734);

  std::vector<int32_t> sweep;
  for (int32_t m = 30000; m <= 60000; m += 100) sweep.push_back(m);
  for (int32_t m = 60000; m >= 30000; m -= 100) sweep.push_back(m);
  for (int32_t m = 30000; m <= 60000; m += 700) sweep.push_back(m);   // a coarser second pass: other phases of the hysteresis
  for (int32_t m = 60000; m >= 30000; m -= 700) sweep.push_back(m);

  // 1. policy 1 with root's override 1 (handheld): the handheld envelope row by row over the sweep; never above the docked envelope's
  //    rung at the same skin (the docked rows are walked on the same readings, hysteresis state by hysteresis state), never below the old
  //    handheld rows apart from the specified 54 C -> 342 rung. PianoThermal's CPU curve on the same readings keeps the old rungs.
  boot(1100, 1);
  Sensors sensors;
  sensors.policy = 1;
  sensors.overrideMode = 1;   // root's override: the handheld envelope; the automatic profile is the docked one (testDockedEnvelope)
  sensors.boardTable = 1;
  sensors.warmup(22000);
  CHECK(guard.thermal().skinTable == 2 && guard.thermal().envelopePolicy && guard.thermal().envBand == 0 && guard.thermal().dockedBand == 0);
  pianothermal::perf::EnvelopeCap cpu0, cpu1;
  A830R3bThermal dockedTable;   // today's docked table (table 1) on the same readings (skinTick only)
  dockedTable.android = true;
  dockedTable.skinTable = 1;
  uint8_t oldIndex = 0;
  unsigned higher = 0, equal = 0, lower = 0, ceilingRounds = 0, emergencyRounds = 0, floorRounds = 0, newFloor = 0;
  bool rising = true;
  int32_t last = 0;
  std::vector<int32_t> aboveDocked, belowOld;
  for (const int32_t m : sweep) {
    rising = m >= last;
    last = m;
    sensors.setSkin(m);
    const A830R3bThermal &t = guard.thermal();
    const uint8_t cap = t.skinCap;
    // the row in force by the table's own hysteresis, the docked envelope's, and the old handheld rows' (the guard's walk on the old table)
    const uint8_t row = t.envBand ? A830R3bThermal::Envelope[t.envBand - 1].level : 14;
    const uint8_t dockedLevel = t.dockedBand ? A830R3bThermal::DockedEnvelope[t.dockedBand - 1].level : 14;
    t.walk(kOldHandheld, oldIndex);
    const uint8_t oldLevel = oldIndex ? kOldHandheld[oldIndex - 1].level : 14;
    cpu0.update(0, true, m);
    cpu1.update(1, true, m);
    CHECK(cpu0.step() + 1 == oldIndex && cpu1.step() == cpu0.step());   // the CPU curve is the old rungs, on the same readings
    CHECK(cap == row && t.activeBand() == t.envBand);
    expectThermalVote(cap);
    CHECK((cap == 14 && t.cause == A830R3bThermal::CauseNone) || t.cause == A830R3bThermal::CauseSkinBand);
    // the hard ceilings of the table, whatever the hysteresis
    if (m >= 48000) { CHECK(cap <= 9); ++ceilingRounds; }
    if (m >= 51000) { CHECK(cap <= 7); ++emergencyRounds; }
    if (m >= 54000) { CHECK(cap == 3); ++floorRounds; }
    if (rising && m < 44000) CHECK(cap == 14);
    if (cap > dockedLevel) aboveDocked.push_back(m);
    // against the old handheld rows: never below them, with one specified exception. The 54 C -> 342 rung is in hand from 54 C until
    // the skin falls under 52 C, where the old table's floor was 607 (its 47 C rung): there the new rows are tighter, by design.
    if (cap < oldLevel) {
      if (cap == 3 && t.envBand == 5 && oldLevel == 7) ++newFloor;
      else belowOld.push_back(m);
    }
    // against today's docked table, rising: counted, not required
    dockedTable.skinTick(&sensors.skin);
    if (rising) { if (cap > dockedTable.skinCap) ++higher; else if (cap == dockedTable.skinCap) ++equal; else ++lower; }
  }
  CHECK(ceilingRounds > 0 && emergencyRounds > 0 && floorRounds > 0 && newFloor > 0);
  for (const int32_t m : aboveDocked) std::fprintf(stderr, "handheld envelope above the docked envelope at %.1f C\n", m / 1000.0);
  for (const int32_t m : belowOld) std::fprintf(stderr, "handheld envelope below the old rows at %.1f C (outside the 54 C -> 342 rung)\n", m / 1000.0);
  CHECK(aboveDocked.empty() && belowOld.empty());
  std::printf("handheld envelope, %zu sweep points 30.0-60.0 C up and down (0.1 C and 0.7 C passes): above the docked envelope at 0 points; "
              "below the old handheld rows at 0 points except the specified 54 C -> 342 MHz rung, in hand from 54 C down to 52 C, which is "
              "tighter than the old 607 MHz floor at %u points; against the docked table (table 1), rising: higher at %u points, equal at %u, lower at %u\n",
              sweep.size(), newFloor, higher, equal, lower);

  // 2. the ceiling holds against a floor and a boost at the top
  sensors.setSkin(30000);
  expectThermalVote(14);
  dcvs.setAcFloor(1100000);
  sensors.setSkin(48000);
  expectThermalVote(9);
  dcvs.requestBoost(1100000, 1000);
  sensors.tick();
  expectThermalVote(9);
  sensors.setSkin(51000);
  expectThermalVote(7);
  sensors.setSkin(50000);
  expectThermalVote(7);   // the 51 C rung leaves under 49 C
  sensors.setSkin(49000);
  expectThermalVote(7);
  sensors.setSkin(48999);
  expectThermalVote(9);
  sensors.setSkin(46000);
  expectThermalVote(9);   // the ceiling leaves under 46 C
  sensors.setSkin(45999);
  expectThermalVote(11);
  dcvs.setAcFloor(0);
  for (unsigned i = 0; i < 12; ++i) sensors.tick();   // the boost's hold ends

  // 3. a skin fault on the envelope: 734 (the ceiling rung); a fresh reading releases
  sensors.setSkin(30000);
  expectThermalVote(14);
  sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
  sensors.tick(1);
  sensors.tick();
  CHECK(guard.thermal().skinTable == 2);
  expectThermalVote(9);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);
  sensors.setSkin(30000);
  expectThermalVote(14);

  // 4. the switch at run time (PianoThermal's machdep.piano_cpufreq_skin_policy): 52 C reads 607 / 734 (docked) / 734 (android) / 607
  sensors.setSkin(52000);
  expectThermalVote(7);
  sensors.policy = 0;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 1);
  expectThermalVote(9);
  sensors.boardTable = 0;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 0);
  expectThermalVote(9);
  sensors.policy = 1;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 2);
  expectThermalVote(7);
  // a failed PianoThermal call (a zeroed reading) keeps the policy it read last: the envelope's fault cap, not the board's
  guard.thermal().selectTable(nullptr, 1, sensors.overrideMode);
  CHECK(guard.thermal().skinTable == 2);
  sensors.setSkin(30000);
  expectThermalVote(14);

  // 5. policy 0 is today: the same votes as the docked table (and Android's normal scene) set directly, over the whole sweep. Policy 1
  //    is the docked envelope (table 3) whatever the board's table, and root's override 1 the handheld one (table 2).
  CHECK(sweepVotes(0, 1, 0, sweep) == sweepVotes(-1, 1, 1, sweep));
  CHECK(sweepVotes(0, 0, 1, sweep) == sweepVotes(-1, 0, 0, sweep));
  CHECK(sweepVotes(1, 0, 0, sweep) == sweepVotes(-1, 0, 3, sweep));                      // policy 1 = table 3, whatever the board's table
  CHECK(sweepVotes(1, 1, 0, sweep) == sweepVotes(-1, 1, 3, sweep));
  CHECK(sweepVotes(1, 0, 0, sweep, 1) == sweepVotes(-1, 0, 2, sweep));                    // override 1 = table 2
  CHECK(sweepVotes(1, 0, 0, sweep, 2) == sweepVotes(-1, 0, 3, sweep));                    // override 2 = table 3, as the automatic 0
  CHECK(sweepVotes(0, 1, 0, sweep) != sweepVotes(1, 1, 0, sweep));                       // a negative control: the switch changes the votes
  CHECK(sweepVotes(1, 0, 0, sweep, 1) != sweepVotes(1, 0, 0, sweep));                    // and the profile changes them

  // The power state under pack heat retains only the independent Low Power cap.
  using pianothermal::perf::BatteryHeat;
  using pianothermal::perf::PowerState;
  boot(1100, 1);
  sensors = {};
  sensors.policy = 1;
  sensors.warmup(22000);
  sensors.setSkin(30000);
  expectThermalVote(14);
  for (const PowerState ps : {PowerState::acStrong, PowerState::acWeak, PowerState::batteryHigh, PowerState::batteryAuto,
                              PowerState::lowPower})
    for (const BatteryHeat heat : {BatteryHeat::normal, BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical})
      for (const uint32_t lpm : {342u, 0u, 1100u, 222u}) {
        const uint32_t reported = uint32_t(pianothermal::perf::gpuPowerStateGuarded(ps, heat));
        const uint32_t state = pianogpu::powerStateEffective(reported, false, uint32_t(heat));
        const uint32_t floor = pianogpu::powerFloorMhz(state, pianogpu::kAcFloorDefaultMhz);
        const uint32_t cap = pianogpu::powerCapMhz(state, lpm);
        dcvs.setAcFloor(floor * 1000u);
        setCeiling(pianogpu::kCeilingLowPower, cap * 1000u);
        sensors.tick();
        if (heat >= BatteryHeat::warm) {
          CHECK(!floor && state != pianogpu::kPowerFloor);
          CHECK(state == (ps == PowerState::lowPower ? pianogpu::kPowerLowCap : pianogpu::kPowerGovernor));
        } else {
          CHECK(state == uint32_t(pianothermal::perf::gpuPowerState(ps)));
          if (ps == PowerState::acStrong || ps == PowerState::batteryHigh) CHECK(floor == 607);
        }
        if (state != pianogpu::kPowerLowCap) CHECK(dcvs.level() == 14);   // a busy GPU, a cool skin: the whole table
      }
  dcvs.setAcFloor(0);
  setCeiling(pianogpu::kCeilingLowPower, 0);
  sensors.tick();
  expectThermalVote(14);

  // 6. the battery lane under the new rows (independent of the skin table): the pack ladder caps the vote whatever the skin row, a
  //    missing pack reading keeps a hot rung, and BatteryGuard's heat takes the floor away. Since the pack ladder replaced it
  //    (2026-12-05), BatteryGuard's 48 C level no longer caps the GPU at 342 by itself: at 48 C pack and 40 C skin the vote is
  //    1100 MHz in the other Energy Modes; in Low Power the Energy Mode's own 342 MHz ceiling holds.
  {
    using pianothermal::perf::BatteryGuard;
    boot(1100, 1);
    sensors = {};
    sensors.policy = 1;
    sensors.overrideMode = 1;   // the handheld rows, root's override (the docked table's rows with the pack ladder: testPackLadder)
    sensors.warmup(22000);
    CHECK(guard.thermal().skinTable == 2);
    BatteryGuard battery;
    pianogpu::PackLadder pack;
    // PianoThermal's report (gpuPowerStateReport: the guarded state, the heat, the pack rung) and PianoA830's two consumers of it
    // (powerPolicyApply: the floor and the Low Power ceiling; the pack slot of "piano-gpu-power-state")
    const auto report = [&](bool valid, int32_t packMilli, int32_t skinMilli, PowerState mode = PowerState::acStrong) {
      battery.update(valid, packMilli);
      pack.update(valid, packMilli);
      const auto guarded = pianothermal::perf::gpuPowerStateGuarded(mode, battery.level(), true);
      const uint32_t state = pianogpu::powerStateEffective(uint32_t(guarded), false, uint32_t(battery.level()));
      dcvs.setAcFloor(pianogpu::powerFloorMhz(state, pianogpu::kAcFloorDefaultMhz) * 1000u);
      setCeiling(pianogpu::kCeilingLowPower, pianogpu::powerCapMhz(state, pianogpu::kLowCapDefaultMhz) * 1000u);
      const unsigned rung = pack.activeRung(true);
      bool changed;
      slots.setPack(rung ? Adreno830FulloppMhz[pianogpu::packLevel(rung)] * 1000u : 0, &changed);
      if (changed) adreno830_dcvs_set_ceiling(slots.effective);
      sensors.setSkin(skinMilli);
    };
    report(true, 35000, 40000);
    expectVote(14, 1100000);
    report(true, 48000, 40000);
    CHECK(battery.level() == BatteryHeat::hot && pack.rung == 0 && guard.thermal().skinCap == 14);
    expectVote(14, 1100000);   // BatteryGuard hot alone: the floor is gone, no cap
    report(true, 48000, 40000, PowerState::lowPower);
    expectVote(3, 342000);     // Low Power's 342 MHz ceiling under a hot pack, under a 40 C skin
    report(true, 49999, 40000);
    CHECK(battery.level() == BatteryHeat::hot && guard.thermal().skinCap == 14);
    expectVote(14, 1100000);
    // the pack ladder: 50 / 52 / 54 / 56 / 58 C -> 1050 / 900 / 734 / 607 / 342 MHz, each below the 40 C skin row (14)
    const uint8_t levels[] = {14, 13, 11, 9, 7, 3};
    for (unsigned rung = 1; rung <= 5; ++rung) {
      report(true, 48000 + int32_t(rung) * 2000, 40000);
      CHECK(pack.rung == rung && guard.thermal().skinCap == 14);
      expectVote(levels[rung], expectedMhz[levels[rung] - 1] * 1000u);
    }
    // the hottest rung (342 MHz) under every skin row: the guard's cap is the row's, the vote is the pack's
    const int32_t skins[] = {44500, 47000, 49000, 52000};
    const uint8_t rows[] = {13, 11, 9, 7};
    for (unsigned i = 0; i < std::size(skins); ++i) {
      report(true, 58000, skins[i]);
      CHECK(pack.rung == 5 && guard.thermal().skinCap == rows[i]);
      expectVote(3, 342000);
    }
    // a cooler rung (54 C: 734 MHz) binds under looser skin rows and yields to tighter ones; a missing reading keeps it
    report(true, 53999, 40000);
    CHECK(pack.rung == 3 && guard.thermal().skinCap == 14);
    expectVote(9, 734000);
    report(true, 53999, 44500);
    CHECK(guard.thermal().skinCap == 13);   // under a looser skin row (1050): still the pack's
    expectVote(9, 734000);
    report(true, 53999, 52000);
    CHECK(guard.thermal().skinCap == 7);    // under a tighter skin row (607): the skin's
    expectVote(7, 607000);
    report(false, 0, 44500);
    CHECK(pack.rung == 3 && battery.unknown() && guard.thermal().skinCap == 11);   // a missing pack reading keeps the rung
    expectVote(9, 734000);
    report(true, 47000, 40000);
    CHECK(pack.rung == 0 && battery.level() == BatteryHeat::hot && guard.thermal().skinCap == 14);
    expectVote(14, 1100000);
  }
}

void testExteriorSkinExport()
{
  boot(1100, 1);
  Sensors sensors;
  sensors.policy = 1;
  sensors.overrideMode = 1;
  sensors.warmup(22000);
  sensors.refreshAdc(22000);
  sensors.adc.milliC[channelIndex("batt")] = 43700;
  sensors.adc.milliC[channelIndex("quiet")] = 34700;
  sensors.adc.milliC[channelIndex("charger")] = 38300;
  sensors.adc.milliC[channelIndex("wifi")] = 40400;
  sensors.adc.milliC[channelIndex("msm")] = 62100;
  sensors.tick();
  CHECK(guard.thermal().skinValid && guard.thermal().skinMilli == 36700);
  CHECK(guard.thermal().envBand == 0 && guard.thermal().skinCap == 14);
  sensors.adc.milliC[channelIndex("quiet")] = 42000;
  sensors.tick();
  CHECK(guard.thermal().skinMilli == 44000 && guard.thermal().envBand == 1 && guard.thermal().skinCap == 13);
  sensors.adc.validMask &= ~(1u << channelIndex("quiet"));
  sensors.tick();
  CHECK(!guard.thermal().skinValid && guard.thermal().skinCap == A830R3bThermal::EnvelopeFaultLevel);
}

// The profile switch at run time, now by root's machdep.piano_gpu_skin_profile alone (overrideMode: 1 handheld, 2 docked, 0 automatic =
// docked; the keyboard cover is not read). A rung of the departing envelope stays in force until it clears on valid readings.
void testHotProfileSwitch()
{
  boot();
  Sensors s;
  s.policy = 1;
  s.overrideMode = 1;   // the handheld override is the only way a hot handheld rung can be in hand
  s.warmup(22000);
  s.setSkin(47000);
  expectThermalVote(11);  // handheld: the 46 C rung (900 MHz)
  // The profile can change during a missing thermal-service round. Retain the policy and the hot handheld cap.
  const piano_skin_temps unread{};
  guard.thermal().selectTable(&unread, 1, 2);
  guard.thermal().skinTick(&unread);
  CHECK(guard.thermal().skinTable == 3 && guard.thermal().skinCap == 9);
  s.overrideMode = 2;
  s.tick();
  CHECK(guard.thermal().skinTable == 3);
  expectThermalVote(11);  // the docked table would allow 1050 at 47 C: the handheld rung in force is kept
  CHECK(guard.thermal().previousBand == 2 && guard.thermal().dockedBand == 1);
  s.setSkin(45000);
  expectThermalVote(11);
  s.setSkin(44000);
  expectThermalVote(11);
  s.setSkin(43999);
  expectThermalVote(13);  // the 46 C rung left under 44 C: the 44 C rung (1050) is still in hand
  CHECK(guard.thermal().previousBand == 1);
  s.setSkin(42000);
  expectThermalVote(13);
  s.setSkin(41999);
  expectThermalVote(14);
  CHECK(guard.thermal().previousBand == 0);
  s.setSkin(56000);
  expectThermalVote(3);
  s.overrideMode = 1;  // root forces handheld
  s.tick();
  CHECK(guard.thermal().skinTable == 2 && guard.thermal().previousBand == 5);
  expectThermalVote(3);
  s.adc.validMask &= ~(1u << channelIndex("wifi"));
  s.tick();
  expectThermalVote(3);
  s.overrideMode = 2;
  s.tick();
  CHECK(guard.thermal().skinTable == 3);
  expectThermalVote(3);
  s.overrideMode = 1;
  s.setSkin(54000);
  expectThermalVote(3);  // handheld: the docked 56 C rung (342) is still in hand, and so is the handheld's own 54 C rung
  CHECK(guard.thermal().previousBand == 5 && guard.thermal().envBand == 5);
  s.setSkin(53999);
  expectThermalVote(3);  // the docked rung left under 54 C; the handheld's own 342 rung holds until under 52 C
  CHECK(guard.thermal().previousBand == 4);
  s.setSkin(51999);
  expectThermalVote(7);
  s.setSkin(22000);
  s.overrideMode = 2;
  s.adc.validMask &= ~(1u << channelIndex("wifi"));
  s.tick();
  CHECK(guard.thermal().skinTable == 3 && !guard.thermal().skinValid);
  expectThermalVote(9);
  s.policy = 0;
  s.boardTable = 0;
  s.setSkin(22000);
  CHECK(guard.thermal().skinTable == 0);
  expectThermalVote(14);
}

// The docked envelope (table 3) is the one the GPU uses by itself: the owner decided on 2026-12-08 that the GPU skin policy does not
// consider handheld use, so under skin policy 1 the automatic profile is table 3 whatever a keyboard cover would say (none is published
// in this chain: every row below is the keyboard-absent case). The rows: 1100 MHz under 46 C, then 1050 / 900 / 734 / 607 / 342 MHz at
// 46 / 48 / 50 / 53 / 56 C, each band clearing 2 C under its trigger; a skin fault 734; the ceiling rungs at 50 / 53 / 56 C.
//   - the regression row of the decision: 47 C with no keyboard property is the docked 46 C rung (1050 MHz), not the handheld 900;
//   - over the 0.1 C and 0.7 C sweeps (30..60 C up and down) the cap is the docked envelope's own rung, hysteresis state by state,
//     and never tighter than the handheld envelope's rung on the same readings (it is that table 2 C higher);
//   - root's profile 1 still gives the handheld table, 2 and 0 the docked one; a hot handheld rung survives the return to docked;
//   - policy 0 is today (the manual tables), and the switch works both ways at run time.
void testDockedEnvelope()
{
  boot(1100, 1);
  Sensors s;
  s.policy = 1;
  s.warmup(22000);
  const A830R3bThermal &t = guard.thermal();
  CHECK(t.skinTable == 3 && t.envelopePolicy && t.dockedProfile && t.dockedBand == 0 && t.activeBand() == 0);
  // the regression row and the table's rows up
  struct Row {int32_t milli; uint8_t cap, band;};
  static const Row up[] = {{45999, 14, 0}, {46000, 13, 1}, {47000, 13, 1}, {47999, 13, 1}, {48000, 11, 2}, {49999, 11, 2},
                           {50000, 9, 3}, {52999, 9, 3}, {53000, 7, 4}, {55999, 7, 4}, {56000, 3, 5}, {60000, 3, 5}};
  for (const Row &r : up) {
    s.setSkin(r.milli);
    CHECK(t.skinTable == 3 && t.skinCap == r.cap && t.dockedBand == r.band && t.activeBand() == r.band && t.previousBand == 0);
    CHECK(t.cause == (r.cap < 14 ? A830R3bThermal::CauseSkinBand : A830R3bThermal::CauseNone));
    expectThermalVote(r.cap);
  }
  // down: each band leaves only under its own clear point (2 C under its trigger)
  static const Row down[] = {{54000, 3, 5}, {53999, 7, 4}, {51000, 7, 4}, {50999, 9, 3}, {48000, 9, 3}, {47999, 11, 2},
                             {46000, 11, 2}, {45999, 13, 1}, {44000, 13, 1}, {43999, 14, 0}};
  for (const Row &r : down) {
    s.setSkin(r.milli);
    CHECK(t.skinCap == r.cap && t.dockedBand == r.band);
    expectThermalVote(r.cap);
  }
  // a skin fault on the docked envelope: 734; a fresh reading releases
  s.setSkin(30000);
  expectThermalVote(14);
  s.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
  s.tick(1);
  s.tick();
  CHECK(t.skinTable == 3);
  expectThermalVote(9);
  CHECK(t.cause == A830R3bThermal::CauseSkinUnknown);
  s.setSkin(30000);
  expectThermalVote(14);

  // the sweep: the docked envelope's own rung, never tighter than the handheld envelope's on the same readings
  std::vector<int32_t> sweep;
  for (int32_t m = 30000; m <= 60000; m += 100) sweep.push_back(m);
  for (int32_t m = 60000; m >= 30000; m -= 100) sweep.push_back(m);
  for (int32_t m = 30000; m <= 60000; m += 700) sweep.push_back(m);
  for (int32_t m = 60000; m >= 30000; m -= 700) sweep.push_back(m);
  A830R3bThermal handheld;   // the handheld table (2) on the same readings (skinTick only)
  handheld.android = true;
  handheld.skinTable = 2;
  unsigned ceilingRounds = 0, rungRounds = 0, floorRounds = 0;
  int32_t last = 0;
  bool rising = true;
  std::vector<int32_t> tighter;
  for (const int32_t m : sweep) {
    rising = m >= last;
    last = m;
    s.setSkin(m);
    const uint8_t row = t.dockedBand ? A830R3bThermal::DockedEnvelope[t.dockedBand - 1].level : 14;
    CHECK(t.skinCap == row && t.activeBand() == t.dockedBand);
    CHECK((t.skinCap == 14 && t.cause == A830R3bThermal::CauseNone) || t.cause == A830R3bThermal::CauseSkinBand);
    expectThermalVote(t.skinCap);
    // the hard ceilings of the table, whatever the hysteresis
    if (m >= 50000) { CHECK(t.skinCap <= 9); ++ceilingRounds; }
    if (m >= 53000) { CHECK(t.skinCap <= 7); ++rungRounds; }
    if (m >= 56000) { CHECK(t.skinCap == 3); ++floorRounds; }
    if (rising && m < 46000) CHECK(t.skinCap == 14);
    handheld.skinTick(&s.skin);
    if (t.skinCap < handheld.skinCap) tighter.push_back(m);
  }
  CHECK(ceilingRounds > 0 && rungRounds > 0 && floorRounds > 0);
  for (const int32_t m : tighter) std::fprintf(stderr, "docked envelope tighter than the handheld envelope at %.1f C\n", m / 1000.0);
  CHECK(tighter.empty());
  std::printf("docked envelope, %zu sweep points 30.0-60.0 C up and down (0.1 C and 0.7 C passes): the docked rung at every point, "
              "tighter than the handheld envelope at 0 points; ceiling rounds %u, 607 rung rounds %u, 342 rung rounds %u\n",
              sweep.size(), ceilingRounds, rungRounds, floorRounds);

  // the profile at 47 C: root's 1 is the handheld table (its 46 C rung, 900), and that rung stays in hand when the profile
  // returns to docked (2) or automatic (0) until the skin falls under 44 C
  s.setSkin(47000);
  expectThermalVote(13);  // the regression row again, after the sweep: 1050, not the handheld 900
  s.overrideMode = 1;
  s.tick();
  CHECK(t.skinTable == 2 && !t.dockedProfile && t.previousBand == 1);
  expectThermalVote(11);
  s.overrideMode = 2;
  s.tick();
  CHECK(t.skinTable == 3 && t.dockedProfile && t.previousBand == 2);
  expectThermalVote(11);
  s.setSkin(43999);
  expectThermalVote(13);
  CHECK(t.previousBand == 1);
  s.setSkin(41999);
  expectThermalVote(14);
  CHECK(t.previousBand == 0);

  // the switch at run time (PianoThermal's machdep.piano_cpufreq_skin_policy) at 56 C: 342 (docked envelope) / 525 (docked table) /
  // 734 (Android's normal scene) / 342
  s.setSkin(56000);
  expectThermalVote(3);
  s.policy = 0;
  s.tick();
  CHECK(t.skinTable == 1);
  expectThermalVote(6);
  s.boardTable = 0;
  s.tick();
  CHECK(t.skinTable == 0);
  expectThermalVote(9);
  s.policy = 1;
  s.tick();
  CHECK(t.skinTable == 3);
  expectThermalVote(3);
  // a failed PianoThermal call (a zeroed reading) keeps the policy it read last: the envelope's fault cap, not the board's
  guard.thermal().selectTable(nullptr, 1);
  CHECK(t.skinTable == 3);
  s.setSkin(30000);
  expectThermalVote(14);
}

void testPackLadder()
{
  using namespace pianogpu;
  boot();
  Sensors s;
  s.policy = 1;
  s.warmup(22000);
  PackLadder pack;
  const auto observe = [&](bool valid, int32_t packMilli, unsigned expectedRung, unsigned expectedLevel,
                           int32_t skinMilli, unsigned expectedVote, bool enabled = true) {
    pack.update(valid, packMilli);
    const unsigned report = packReport(2, pack.activeRung(enabled));
    CHECK(packReportValid(report));
    const unsigned rung = report >> 2;
    CHECK(rung == expectedRung && packLevel(rung) == expectedLevel);
    bool changed;
    slots.setPack(rung ? Adreno830FulloppMhz[packLevel(rung)] * 1000u : 0, &changed);
    if (changed) adreno830_dcvs_set_ceiling(slots.effective);
    s.setSkin(skinMilli);
    expectVote(expectedVote, expectedMhz[expectedVote - 1] * 1000u);
  };
  CHECK(!packReportValid(packReport(0, 6)) && !packReportValid(UINTPTR_MAX));
  const unsigned levels[] = {14, 13, 11, 9, 7, 3};
  observe(false, 0, 0, 14, 43999, 14);
  observe(true, 48000, 0, 14, 43999, 14);
  for (unsigned i = 1; i <= 5; ++i) {
    const int32_t enter = 48000 + int(i) * 2000;
    observe(true, enter - 1, i-1, levels[i-1], 43999, levels[i-1]);
    observe(true, enter, i, levels[i], 43999, levels[i]);
    observe(false, 0, i, levels[i], 43999, levels[i]);
  }
  observe(false, 0, 0, 14, 50000, 9, false);  // guard off immediately, skin still binds
  observe(false, 0, 5, 3, 50000, 3);          // guard on with missing pack holds the hot rung
  for (unsigned i = 5; i; --i) {
    const int32_t clear = 46000 + int(i) * 2000;
    observe(true, clear, i, levels[i], 43999, levels[i]);
    observe(true, clear - 1, i-1, levels[i-1], 43999, levels[i-1]);
  }
  // Three modeled minutes at full demand, 100 ms guard rounds, five 36-second plateaux.
  // Cross the old cliffs first, then alternate which sensor binds. Every vote must hit the eligible OPP.
  struct Point { int32_t pack, skin; unsigned rung, level, vote; };
  const Point load[] = {{48000,44500,0,14,14},{50000,46000,1,13,13},{52000,46000,2,11,11},
                        {52000,50000,2,11,9},{54000,53000,3,9,7}};
  for (const auto &v : load) {
    observe(true, v.pack, v.rung, v.level, v.skin, v.vote);
    for (unsigned tick = 1; tick < 360; ++tick) {
      if (tick % 50 == 0) s.refreshAdc(v.skin);
      s.tick();
      expectVote(v.vote, expectedMhz[v.vote - 1] * 1000u);
    }
  }
}

}  // namespace

int main()
{
  testLadder();
  testSkinBands();
  testSkinFaults();
  testInconsistentSkinSnapshot();
  testHotSkinWithInvalidXo();
  testAdvancingAdcRounds();
  testHardFaults();
  testFilteredDieStep();
  testSoftLadderFiltered();
  testGmu14Burst();
  testSoftFloorStopLevel();
  testEnergyModes();
  testEnergyModeSkinTransitions();
  testSimultaneousTripAndModeChange();
  testAtomicCapHandoff();
  testSustain();
  testEnvelope();
  testExteriorSkinExport();
  testDockedEnvelope();
  testHotProfileSwitch();
  testPackLadder();
  testParkBeforeDcvsStart();   // last: the park holds for the rest of the process
  std::printf("PASS: GPU DVFS and thermal policy (%u checks)\n", gChecks);
}
