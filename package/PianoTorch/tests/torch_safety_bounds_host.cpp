// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all torch_safety_bounds_host.cpp -o /tmp/torch_safety_bounds_host && /tmp/torch_safety_bounds_host

#include "../TorchCore.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <vector>

namespace {
using namespace pianotorch;

constexpr unsigned kSafetyCeilingMa = 400;
constexpr unsigned kSafetyCeilingUa = kSafetyCeilingMa * 1000;
constexpr unsigned kDefaultCurrentUa = kOnMa * 1000;
static_assert(kDefaultLevel == 2 && kOnMa == kSafetyCeilingMa && kHardMaxMa == kSafetyCeilingMa);

int failures = 0;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #expr); ++failures; } } while (0)

// PM8550 register fixture. Observer reads are memory copies. Owner writes use
// the real SPMI transaction and status decoder with a fake channel and no delays.
class FlashPmic {
 public:
  FlashPmic()
  {
    reg[kRegType] = kTypeFlash;
    reg[kRegSubtype] = kSubtype4ch;
  }

  std::array<uint8_t, 256> reg{};
  unsigned writeAttempts = 0, writeFailures = 0, peakUa = 0;
  bool denyWrites = false, unplugged = false;
  struct WriteFault {
    unsigned attempt = 0;
    uint32_t status = 0;
    bool applied = false;
  } fault;

  Bus bus()
  {
    return {this,
            [](void *ctx, uint8_t addr, uint8_t *out, unsigned bytes) {
              const auto &pmic = *static_cast<FlashPmic *>(ctx);
              if (pmic.unplugged || !pianospmi::validRange(addr, bytes)) return false;
              std::memcpy(out, pmic.reg.data() + addr, bytes);
              return true;
            },
            [](void *ctx, uint8_t addr, uint8_t value) {
              auto &pmic = *static_cast<FlashPmic *>(ctx);
              const bool ok = spmiWriteByte(pmic.channel_, addr, value) == WriteResult::ok;
              if (!ok) ++pmic.writeFailures;
              return ok;
            }};
  }

  // Derive current from both hardware enables, the resolution and the programmed
  // targets. Ignore the clamp here so a bad ITARGET cannot hide behind it.
  unsigned currentUa() const
  {
    if (!(reg[kRegModuleEn] & kModuleEnBit)) return 0;
    unsigned ua = 0;
    for (unsigned ch = 0; ch < kChannels4ch; ++ch) {
      if (!(reg[kRegChanEn] & (1u << ch))) continue;
      const unsigned stepUa = (reg[kRegIres] & (1u << ch)) ? 5000 : 12500;
      ua += ((reg[kRegItarget0 + ch] & kItargetMask) + 1) * stepUa;
    }
    return ua;
  }

  // Advance the PMIC through a hardware-timed pulse without calling Torch::poll.
  void runTimers(uint64_t msSinceActivation)
  {
    if (!(reg[kRegModuleEn] & kModuleEnBit)) return;
    for (unsigned ch = 0; ch < kChannels4ch; ++ch) {
      const uint8_t bit = uint8_t(1u << ch);
      const uint8_t timer = reg[kRegTimer0 + ch];
      if ((reg[kRegChanEn] & bit) && (timer & kTimerEnable) && msSinceActivation >= (timer & kTimerValueMask) * 10u) {
        reg[kRegChanEn] &= uint8_t(~bit);
        reg[kRegStatus3] |= uint8_t(1u << (2 * ch));
      }
    }
  }

 private:
  void writeChannel(uint32_t offset, uint32_t value)
  {
    if (offset == kChnlWdata0) {
      data_ = uint8_t(value);
      return;
    }
    CHECK(offset == kChnlCmd && value == (uint32_t(uint8_t(value >> 4)) << 4));
    const bool failed = ++writeAttempts == fault.attempt;
    const bool denied = unplugged || denyWrites;
    status_ = denied ? kStatusDone | pianospmi::kDenied : failed ? fault.status : kStatusDone;
    if (denied || (failed && !fault.applied)) return;
    reg[uint8_t(value >> 4)] = data_;
    peakUa = std::max(peakUa, currentUa());
  }

  uint8_t data_ = 0;
  uint32_t status_ = 0;
  const ChnlIo channel_{this,
                        [](void *ctx, uint32_t offset) {
                          CHECK(offset == kChnlStatus);
                          return static_cast<FlashPmic *>(ctx)->status_;
                        },
                        [](void *ctx, uint32_t offset, uint32_t value) {
                          static_cast<FlashPmic *>(ctx)->writeChannel(offset, value);
                        },
                        [](void *, unsigned) {}};
};

void checkOff(FlashPmic &pmic, Torch &torch)
{
  const auto live = torch.controller().live();
  CHECK(live.ok && !(live.moduleEn & kModuleEnBit) && !(live.chanEn & 0x0f));
  CHECK(!torch.lit() && torch.ma() == 0 && !torch.needsOff());
  CHECK(pmic.currentUa() == 0 && pmic.peakUa <= kSafetyCeilingUa);
}

void checkTeardown(FlashPmic &pmic, Torch &torch, const Torch::Outcome &off, Reason reason)
{
  CHECK(!off.lit && off.ma == 0 && off.reason == reason);
  CHECK(off.steps.ok && off.steps.readbacks >= 4);
  checkOff(pmic, torch);
}

void checkCurrent(uint64_t rawMa, unsigned configuredMaxMa)
{
  FlashPmic pmic;
  Torch torch(pmic.bus(), {}, configuredMaxMa);
  const unsigned expectedMax = std::clamp(configuredMaxMa, 10u, kSafetyCeilingMa);
  const uint64_t clamped = std::clamp<uint64_t>(rawMa, 10, expectedMax);
  const unsigned expectedMa = rawMa ? unsigned(clamped / 10) * 10 : 0;
  // setProperties and PianoTorchSet bound the incoming value before narrowing it.
  const auto out = torch.request(0, boundedRequest(rawMa, kHardMaxMa), 1, {});
  CHECK(torch.maxMa() == expectedMax && out.steps.ok);
  CHECK(out.lit == (expectedMa != 0) && out.ma == expectedMa && torch.ma() == expectedMa);
  CHECK(pmic.currentUa() == expectedMa * 1000 && pmic.peakUa <= expectedMax * 1000);
  if (expectedMa) {
    const uint8_t target = uint8_t(expectedMa / 10 - 1);
    CHECK(pmic.reg[kRegChanEn] == kPianoChannelMask && pmic.reg[kRegIres] == kPianoChannelMask);
    CHECK(out.steps.writes == 16 && out.steps.readbacks == 16);
    CHECK(pmic.reg[kRegItarget0] == target && pmic.reg[kRegItarget0 + 1] == target && target <= pmic.reg[kRegTorchClamp]);
    CHECK(pmic.reg[kRegTorchClamp] == expectedMax / 10 - 1);
  } else {
    checkOff(pmic, torch);
  }
}

void testCurrentBounds()
{
  // Include a non-quantized configured ceiling and an oversized boot argument.
  for (const unsigned limit : {0u, 9u, 10u, 95u, kUbuntuTorchMaxMa, 101u, 199u, 399u, kHardMaxMa, 401u, 500u, UINT32_MAX}) {
    for (unsigned ma = 0; ma <= 500; ++ma) checkCurrent(ma, limit);
    for (const uint64_t ma : {uint64_t(UINT32_MAX), uint64_t(uint32_t(INT32_MIN)), uint64_t(uint32_t(-2)),
                              uint64_t(INT64_MIN), uint64_t(-2), UINT64_MAX})
      checkCurrent(ma, limit);
    // Two channels share one total budget. Accumulate at ABI width before
    // clamping, including sums that would wrap to 0 or 1 in a 32-bit carrier.
    checkCurrent(uint64_t(51) + 50, limit);
    checkCurrent(uint64_t(UINT32_MAX) + 1, limit);
    checkCurrent(uint64_t(UINT32_MAX) + 2, limit);
    checkCurrent(uint64_t(UINT32_MAX) + UINT32_MAX, limit);
  }

  FlashPmic pmic;
  Torch torch(pmic.bus(), {}, 500);
  const auto on = torch.request(0, UINT32_MAX, 1, {});
  CHECK(on.lit && on.ma == kSafetyCeilingMa && pmic.currentUa() == kSafetyCeilingUa);
  CHECK(torch.controller().on(60, 60).ok);
  CHECK(pmic.reg[kRegTorchClamp] == 39 && pmic.reg[kRegItarget0] == 39 && pmic.reg[kRegItarget0 + 1] == 39);
  CHECK(pmic.currentUa() == kSafetyCeilingUa && pmic.peakUa == kSafetyCeilingUa);
  checkTeardown(pmic, torch, torch.turnOff(1, Reason::user), Reason::user);
}

void checkSoftwareDeadline(unsigned seconds, unsigned expectedSeconds)
{
  FlashPmic pmic;
  Torch torch(pmic.bus(), {}, kHardMaxMa);
  constexpr uint64_t start = uint64_t(1) << 32;
  const uint64_t end = start + uint64_t(expectedSeconds) * 1000;
  const auto on = torch.request(start, kOnMa, seconds, {});
  CHECK(on.lit && torch.deadlineMs() == end);
  CHECK(pmic.reg[kRegTimer0] == 0 && pmic.reg[kRegTimer0 + 1] == 0);
  CHECK(torch.poll(end - 1, {}).lit && pmic.currentUa() == kDefaultCurrentUa);
  pmic.runTimers(uint64_t(expectedSeconds) * 1000);
  CHECK(pmic.currentUa() == kDefaultCurrentUa);
  checkTeardown(pmic, torch, torch.poll(end, {}), Reason::timeout);
  const unsigned writes = pmic.writeAttempts;
  CHECK(!torch.poll(end + 1000, {}).lit && pmic.writeAttempts == writes);
}

void testFaultCutoffs()
{
  const struct { uint8_t reg, bits; Reason reason; } cases[] = {
    {kRegStatus2, kSts2Otst1, Reason::pmicThermal}, {kRegStatus2, kSts2Otst2, Reason::pmicThermal},
    {kRegStatus2, kSts2BobThermOverload, Reason::pmicThermal}, {kRegStatus2, kSts2VphLow, Reason::pmicVoltage},
    {kRegStatus2, kSts2BclIbat, Reason::pmicCurrent}, {kRegStatus2, kSts2BobIlimS1, Reason::pmicCurrent},
    {kRegStatus2, kSts2BobIlimS2, Reason::pmicCurrent},
    {kRegStatus1, 0x01, Reason::shortCircuit}, {kRegStatus1, 0x04, Reason::shortCircuit},
  };
  for (const auto &[addr, bits, reason] : cases) {
    FlashPmic pmic;
    Torch torch(pmic.bus(), {}, 400);
    CHECK(torch.request(0, 300, 0).lit);
    const uint64_t trip = 1000;
    pmic.reg[addr] = bits;
    const auto off = torch.poll(trip, {});
    CHECK(off.steps.writes == 4 && off.steps.readbacks == 4);
    checkTeardown(pmic, torch, off, reason);
    pmic.reg[addr] = 0;
  }

  const struct { Temperatures below, at; Reason reason; } temperatures[] = {
    {{.socValid = true, .socDeci = 849}, {.socValid = true, .socDeci = 850}, Reason::socHot},
    {{.batteryValid = true, .batteryCenti = 4499}, {.batteryValid = true, .batteryCenti = 4500}, Reason::batteryHot},
  };
  for (const auto &[below, at, reason] : temperatures) {
    FlashPmic pmic;
    Torch torch(pmic.bus(), {}, 400);
    const auto refused = torch.request(0, 400, 10, at);
    CHECK(!refused.lit && refused.reason == reason && pmic.writeAttempts == 0);
    CHECK(torch.request(0, 300, 0).lit);
    CHECK(torch.poll(1000, below).lit);
    const auto off = torch.poll(2000, at);
    CHECK(off.steps.writes == 4 && off.steps.readbacks == 4);
    checkTeardown(pmic, torch, off, reason);
  }
}

void testSpmiWriteFaults()
{
  FlashPmic healthy;
  Torch normal(healthy.bus(), {}, 400);
  const auto on = normal.request(0, 400, 1, {});
  CHECK(on.lit && on.steps.writes == 16);
  const auto timeout = normal.poll(1000, {});
  checkTeardown(healthy, normal, timeout, Reason::timeout);

  for (const uint32_t status : {0u, kStatusDone | pianospmi::kDenied}) {
    // A timed-out write may still have reached the PMIC, even the final enable.
    for (unsigned step = 1; step <= on.steps.writes; ++step) {
      FlashPmic pmic;
      Torch torch(pmic.bus(), {}, 400);
      pmic.fault = {step, status, status == 0};
      const auto failed = torch.request(0, 400, 1, {});
      CHECK(!failed.lit && failed.ma == 0 && failed.reason == Reason::writeFailed);
      CHECK(!failed.steps.ok && pmic.writeFailures == 1);
      if (step <= 4) {
        CHECK(!pmic.peakUa && !failed.cleanedUp);
        checkOff(pmic, torch);
        continue;
      }
      CHECK(failed.steps.writes == step - 1);
      CHECK(failed.cleanedUp && failed.cleanup.ok && failed.cleanup.readbacks == 4);
      if (step == on.steps.writes && status == 0) CHECK(pmic.peakUa == kSafetyCeilingUa);
      checkOff(pmic, torch);
    }
    for (unsigned step = 1; step <= timeout.steps.writes; ++step) {
      FlashPmic pmic;
      Torch torch(pmic.bus(), {}, 400);
      CHECK(torch.request(0, 400, 1, {}).lit);
      pmic.fault = {pmic.writeAttempts + step, status, status == 0};
      checkTeardown(pmic, torch, torch.poll(1000, {}), Reason::timeout);
      CHECK(pmic.writeFailures == 1);
    }
  }
}

void testBootOff()
{
  FlashPmic pmic;
  Torch torch(pmic.bus(), {}, kHardMaxMa);
  const auto boot = torch.checkBootState(0, survey(pmic.bus()));
  CHECK(!boot.lit && boot.ma == 0 && boot.reason == Reason::none && pmic.writeAttempts == 0);
  checkOff(pmic, torch);

  // Even an enabled controller that inherits a lit pair on startup clears it.
  pmic.reg[kRegModuleEn] = kModuleEnBit;
  pmic.reg[kRegChanEn] = kPianoChannelMask;
  CHECK(pmic.currentUa() > 0);
  checkTeardown(pmic, torch, torch.checkBootState(1, survey(pmic.bus())), Reason::bootFoundOn);
}

}  // namespace

int main()
{
  testCurrentBounds();
  for (unsigned seconds : {1u, 1800u, 1801u, UINT32_MAX}) checkSoftwareDeadline(seconds, seconds);
  testFaultCutoffs();
  testSpmiWriteFaults();
  testBootOff();
  if (failures) return 1;
  std::puts("torch_safety_bounds_host: all passed");
  return 0;
}
