// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "PianoDriverDefaults.h"
#include "PianoDpTiming.h"

namespace pianodpd {

constexpr char kBootArg[] = "piano-dpu-dp";
constexpr char kScanoutFunction[] = "PianoDpuDpScanout";
constexpr char kHeadFunction[] = "NativeGopDisplayDpHead";
constexpr char kHeadWatchFunction[] = "PianoDpuDpHeadWatch";
constexpr char kIntfWordsFunction[] = "PianoDpuDpIntfWords"; // observation: staged INTF_0 words for one generation
constexpr char kSubmitFunction[] = "PianoDpSubmit";
constexpr uint32_t kVersion = 4;

constexpr bool enabled(uint32_t arg) { return arg == 1; }

enum class Stream : uint32_t { off, pattern, desktop };

constexpr bool streamRequested(uint32_t arg)
{
  return arg == uint32_t(Stream::pattern) || arg == uint32_t(Stream::desktop);
}

// The IOMFB personality registers at boot. Desktop DP coordinates the shared DMA4 cursor, MDP clock and MM0 vote at plug time.
// Legacy panel refresh and the external-presentation hardware pair retain their own boot profiles.
constexpr char kStreamArg[] = "piano-dp-stream";
constexpr uint32_t kDefaultDpStream = 2;

template <class Read>
Stream streamProfile(Read arg)
{
  const unsigned stream = arg(kStreamArg, kDefaultDpStream);
  const bool panelServing = arg("piano-dpu-flip", 4) == 4;
  const bool hardwarePair = arg("piano-dpu-dyn-refresh", 0) && arg("native-gop-display-builtin", 1) != 1;
  if (!streamRequested(stream) || !enabled(arg(kBootArg, 1)) || arg("piano-dpu", pianoboot::kDefaultDpuLevel) != 2 || !panelServing ||
      arg("piano-dpu-smmu", 3) != 3 || arg("piano-dp", pianoboot::kDefaultDpLevel) != 2 || arg("piano-dp-train", 1) != 1 ||
      arg("piano-dp-live", 1) != 1 || arg("piano-dp-fake", 0) || arg("piano-dp-fake-boot", 0) ||
      arg("piano-dpu-refresh", 0) || hardwarePair)
    return Stream::off;
  return Stream(stream);
}

constexpr unsigned kBufferSlots = 2;

// From the validated sink EDID. Generation is a nonzero, increasing session
// number, including after retrain on the same attachment. Timing IDs identify
// EDID timings independently of the trained link.
struct Sink {
  uint16_t manufacturer = 0, product = 0, widthMm = 0, heightMm = 0;
  uint32_t serial = 0;
  uint8_t week = 0;
  uint16_t year = 0;
  struct Name {
    char text[14]{};
    constexpr bool operator==(const Name &) const = default;
  } name{};
  constexpr bool operator==(const Sink &) const = default;
};

struct Head {
  uint64_t generation = 0;
  Sink sink;
  pianodp::DpExternalTiming mode{};
  uint32_t timingId = 0;
  uint32_t frame = 0;    // INTF_0 counter, modulo 2^32
  uint8_t frontSlot = 0; // only the other slot may be written by the producer
};

struct HeadMode {
  pianodp::DpExternalTiming timing{};
  uint32_t id = 0;
  constexpr bool operator==(const HeadMode &) const = default;
};

// Supported timings and the EDID's true native format. The connect caller owns
// the input list. A query can supply room for kMaxExternalTimingModes records;
// the DPU copies the reply under its lock and points list at the caller's storage.
struct HeadModes {
  const HeadMode *list = nullptr;
  uint32_t count = 0;
  uint32_t nativeIndex = 0;   // index in list when the EDID preferred/native timing was admitted
  uint16_t nativeWidth = 0, nativeHeight = 0; // EDID preferred DTD, else first native SVD; 0 when none

  constexpr const HeadMode *find(uint32_t id) const
  {
    for (uint32_t i = 0; list && i < count; ++i)
      if (list[i].id == id) return &list[i];
    return nullptr;
  }
};

enum class Action : uint32_t { query, connect, present, disconnect, setMode };
enum class Result : uint32_t { offline, ok, stale, busy, mode, resources, budget, backend, held };

// Borrowed kernel RAM for one synchronous submit. The caller owns the
// composed pixels until return. DPU copies into its inactive wired slot.
struct Pixels {
  const void *address = nullptr;
  uint32_t stride = 0, bytes = 0;
};

struct Request {
  uint32_t size = sizeof(Request), version = kVersion;
  Action action = Action::query;
  uint64_t generation = 0;
  uint8_t slot = 0;
  Result result = Result::offline;
  Head head;
  uint32_t timingId = 0; // setMode input; generation identifies the currently installed head
  HeadModes modes; // query reply: the supported mode list and true native size of head.generation
};

constexpr bool valid(const Request &request)
{
  return request.size == sizeof(Request) && request.version == kVersion;
}

}  // namespace pianodpd
