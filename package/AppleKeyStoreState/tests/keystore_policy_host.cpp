// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for AppleKeyStoreState identity validation, lock-state clamping, and telemetry formatting.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. keystore_policy_host.cpp -o /tmp/keystore_policy_host && /tmp/keystore_policy_host
#include "PianoKeyStorePolicy.h"
#include <cassert>
#include <cstdint>
#include <cstring>

int main()
{
  using namespace pianoaks;

  // Device ID validation: rejects null, short (<8 B), oversized (>32 B), and all-zero IDs.
  const uint8_t zero8[8] = {};
  const uint8_t valid8[8] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  const uint8_t valid16[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  const uint8_t valid32[32] = {0x47, 0x55, 0x4e, 0x59, 0x41, 0x48, 0x00, 0x01};
  const uint8_t tooLong[33] = {1};

  assert(!isValidDeviceId(nullptr, 8));
  assert(!isValidDeviceId(valid8, 7));
  assert(!isValidDeviceId(tooLong, 33));
  assert(!isValidDeviceId(zero8, 8));
  assert(isValidDeviceId(valid8, 8));
  assert(isValidDeviceId(valid16, 16));
  assert(isValidDeviceId(valid32, 32));

  // Lock state clamping: 0..7 preserved, out-of-range resets to 0 (unlocked).
  for (uint32_t s = 0; s <= kMaxLockState; ++s) {
    assert(clampLockState(s) == s);
  }
  assert(clampLockState(8u) == 0u);
  assert(clampLockState(0xffffffffu) == 0u);

  // Diagnostic formatting including negative status codes and truncation safety.
  char buf[kAksDiagCapacity];
  size_t len = formatAksDiag(true, 0u, 2u, 15u, 1u, 11u, -536870212, buf, sizeof(buf));
  const char *expected =
      "enabled=1 lock_state=0 opens=2 calls=15 refused=1 last_sel=11 last_rc=-536870212\n";
  assert(len == std::strlen(expected));
  assert(std::strcmp(buf, expected) == 0);

  len = formatAksDiag(false, 3u, 0u, 0u, 0u, 0u, 0, buf, sizeof(buf));
  const char *expectedOff = "enabled=0 lock_state=3 opens=0 calls=0 refused=0 last_sel=0 last_rc=0\n";
  assert(len == std::strlen(expectedOff));
  assert(std::strcmp(buf, expectedOff) == 0);

  assert(formatAksDiag(true, 0u, 0u, 0u, 0u, 0u, 0, nullptr, sizeof(buf)) == 0u);
  assert(formatAksDiag(true, 0u, 0u, 0u, 0u, 0u, 0, buf, 0u) == 0u);

  char one[1] = {'x'};
  assert(formatAksDiag(true, 0u, 0u, 0u, 0u, 0u, 0, one, sizeof(one)) == 0u);
  assert(one[0] == '\0');

  char small[12];
  len = formatAksDiag(true, 0u, 1u, 2u, 3u, 4u, 0, small, sizeof(small));
  assert(len == 11u);
  assert(small[10] == '\n' && small[11] == '\0');
  return 0;
}
