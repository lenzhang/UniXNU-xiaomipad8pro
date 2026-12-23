// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I package/PianoCamera package/PianoCamera/tests/camera_rate_host.cpp -o /tmp/camera_rate_host && /tmp/camera_rate_host
// W-105: machdep.piano_camera_rate's arithmetic and line (CameraRate.h): the clock a stream's delivered frames move, the stream
// rate over its first to last frame, expected = produced + dropped, the names, and a reader's two-read rate from the line alone.
#include "../CameraRate.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {
using namespace pianocamera::rate;
constexpr uint64_t kMs = 1000000;

// What a reader takes from the line: key=value as an unsigned number (tenths for stream-fps).
uint64_t field(const char *line, const char *key)
{
  char pattern[40];
  std::snprintf(pattern, sizeof pattern, " %s=", key);
  const char *at = std::strstr(line, pattern);
  if (!at && !std::strncmp(line, pattern + 1, std::strlen(pattern + 1))) at = line - 1;
  CHECK(at);
  at += std::strlen(pattern);
  uint64_t whole = std::strtoull(at, const_cast<char **>(&at), 10);
  if (*at == '.') whole = whole * 10 + uint64_t(at[1] - '0');
  return whole;
}
}  // namespace

int main()
{
  unsigned checks = 0;
  // A 30 fps stream: frame k at 1000 ms + k * 33.333 ms.
  Clock clock{};
  PianoCameraLiveStatus s{};
  s.version = kPianoCameraLiveVersion;
  s.sensor = kPianoCameraRear;
  s.state = kPianoCameraStreaming;
  for (uint64_t k = 0; k < 301; ++k) {
    Delivered(clock, s.produced, 1000 * kMs + k * 100 * kMs / 3);
    ++s.produced;
  }
  CHECK(clock.first == 1000 * kMs && clock.last == 1000 * kMs + 10000 * kMs);
  ++checks;
  CHECK(StreamFpsTenths(s.produced, clock.first, clock.last) == 300);   // 300 intervals in 10 s
  ++checks;
  s.dropped = 7;
  s.paced = 2;
  char line[256];
  const int n = Format(line, sizeof line, s, clock.first, clock.last, 11500 * kMs);
  CHECK(n > 0 && size_t(n) < sizeof line);
  CHECK(!std::strcmp(line, "state=streaming sensor=rear produced=301 dropped=7 expected=308 paced=2 stream-fps=30.0 first-ms=1000 "
                           "last-ms=11000 uptime-ms=11500"));
  ++checks;
  // A reader's two reads: the delivered rate between them, from the line alone (10 fps behind the sensor's 30).
  const uint64_t produced1 = field(line, "produced"), uptime1 = field(line, "uptime-ms");
  for (uint64_t k = 1; k <= 20; ++k) {
    Delivered(clock, s.produced, 11000 * kMs + k * 100 * kMs);
    ++s.produced;
    s.dropped += 2;
  }
  Format(line, sizeof line, s, clock.first, clock.last, 13500 * kMs);
  CHECK((field(line, "produced") - produced1) * 1000 / (field(line, "uptime-ms") - uptime1) == 10);
  CHECK(field(line, "expected") == field(line, "produced") + field(line, "dropped") && field(line, "dropped") == 47);
  CHECK(field(line, "stream-fps") == 267);   // 320 intervals over 12 s: 26.67 -> 26.7
  ++checks;
  // Rounding to the nearest tenth, and no rate below two frames or without a span.
  CHECK(StreamFpsTenths(2, 0, 3 * kMs) == 3333 && StreamFpsTenths(3, 0, 600 * kMs) == 33 && StreamFpsTenths(2, 0, 7 * kMs) == 1429);
  CHECK(!StreamFpsTenths(0, 0, 0) && !StreamFpsTenths(1, 5, 9) && !StreamFpsTenths(9, 5, 5) && !StreamFpsTenths(9, 9, 5));
  ++checks;
  // A start resets the clock with the status (PianoCamera.cpp: both zeroed under gServeLock); the first frame sets both ends.
  clock = {};
  s = {};
  s.state = kPianoCameraStarting;
  s.sensor = kPianoCameraFront;
  Format(line, sizeof line, s, clock.first, clock.last, 20000 * kMs);
  CHECK(!std::strcmp(line, "state=starting sensor=front produced=0 dropped=0 expected=0 paced=0 stream-fps=0.0 first-ms=0 last-ms=0 "
                           "uptime-ms=20000"));
  Delivered(clock, s.produced, 20100 * kMs);
  ++s.produced;
  CHECK(clock.first == clock.last && clock.first == 20100 * kMs && !StreamFpsTenths(s.produced, clock.first, clock.last));
  ++checks;
  // Every state and sensor has its name; anything else is "none".
  CHECK(!std::strcmp(StateName(0), "none") && !std::strcmp(StateName(kPianoCameraStopped), "stopped") &&
        !std::strcmp(StateName(kPianoCameraFailed), "failed") && !std::strcmp(StateName(99), "none") &&
        !std::strcmp(SensorName(0), "none") && !std::strcmp(SensorName(3), "none"));
  ++checks;
  // The widest line fits the handler's buffer (PianoCamera.cpp: char line[256]).
  s.produced = s.dropped = s.paced = UINT64_MAX / 4;
  s.state = kPianoCameraStreaming;
  CHECK(Format(line, sizeof line, s, UINT64_MAX / 2, UINT64_MAX, UINT64_MAX) < int(sizeof line));
  ++checks;
  std::printf("camera_rate_host: PASS: %u checks (stream rate, expected = produced + dropped, two-read rate, reset, names, width)\n",
              checks);
  return 0;
}
