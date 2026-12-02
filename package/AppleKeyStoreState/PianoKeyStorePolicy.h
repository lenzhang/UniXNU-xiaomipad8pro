// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_APPLE_KEYSTORE_POLICY_H
#define PIANO_APPLE_KEYSTORE_POLICY_H

#include <stddef.h>
#include <stdint.h>

namespace pianoaks {

constexpr uint32_t kMaxLockState = 7u;
constexpr size_t kMinDeviceIdBytes = 8u;
constexpr size_t kMaxDeviceIdBytes = 32u;
constexpr size_t kAksDiagCapacity = 256u;

inline bool isValidDeviceId(const uint8_t *bytes, size_t len)
{
  if (!bytes || len < kMinDeviceIdBytes || len > kMaxDeviceIdBytes) return false;
  uint8_t any = 0u;
  for (size_t i = 0; i < len; ++i) {
    any |= bytes[i];
  }
  return any != 0u;
}

constexpr uint32_t clampLockState(uint32_t value)
{
  return value <= kMaxLockState ? value : 0u;
}

namespace detail {

inline void appendStr(char *out, size_t limit, size_t *at, const char *s)
{
  while (*s && *at < limit) {
    out[(*at)++] = *s++;
  }
}

inline void appendDecU32(char *out, size_t limit, size_t *at, uint32_t value)
{
  char digits[16];
  unsigned count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10u));
    value /= 10u;
  } while (value != 0u);
  while (count > 0u && *at < limit) {
    out[(*at)++] = digits[--count];
  }
}

inline void appendDecI32(char *out, size_t limit, size_t *at, int32_t value)
{
  if (value < 0) {
    appendStr(out, limit, at, "-");
    const uint32_t mag = static_cast<uint32_t>(-(static_cast<int64_t>(value)));
    appendDecU32(out, limit, at, mag);
    return;
  }
  appendDecU32(out, limit, at, static_cast<uint32_t>(value));
}

}  // namespace detail

inline size_t formatAksDiag(bool enabled,
                            uint32_t lockState,
                            uint32_t opens,
                            uint32_t calls,
                            uint32_t refused,
                            uint32_t lastSel,
                            int32_t lastRc,
                            char *out,
                            size_t capacity)
{
  if (!out || capacity == 0u) return 0u;
  if (capacity == 1u) {
    out[0] = '\0';
    return 0u;
  }
  const size_t limit = capacity - 2u;
  size_t at = 0u;
  detail::appendStr(out, limit, &at, "enabled=");
  detail::appendDecU32(out, limit, &at, enabled ? 1u : 0u);
  detail::appendStr(out, limit, &at, " lock_state=");
  detail::appendDecU32(out, limit, &at, lockState);
  detail::appendStr(out, limit, &at, " opens=");
  detail::appendDecU32(out, limit, &at, opens);
  detail::appendStr(out, limit, &at, " calls=");
  detail::appendDecU32(out, limit, &at, calls);
  detail::appendStr(out, limit, &at, " refused=");
  detail::appendDecU32(out, limit, &at, refused);
  detail::appendStr(out, limit, &at, " last_sel=");
  detail::appendDecU32(out, limit, &at, lastSel);
  detail::appendStr(out, limit, &at, " last_rc=");
  detail::appendDecI32(out, limit, &at, lastRc);
  out[at++] = '\n';
  out[at] = '\0';
  return at;
}

}  // namespace pianoaks

#endif
