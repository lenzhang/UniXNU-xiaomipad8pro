// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace pianousb {

// Console, user pipe, HID commands and notes. The owner serializes access and supplies a power-of-two buffer size.
struct ByteRing {
  uint8_t *buf;
  uint32_t size, head, tail;
  uint64_t dropped;

  uint32_t used() const { return head - tail; }
  uint32_t space() const { return size - used(); }
  void clear() { tail = head; }
  uint32_t put(const uint8_t *s, uint32_t n)
  {
    if (n > space()) { dropped += n - space(); n = space(); }
    if (!n) return 0;
    const uint32_t at = head & (size - 1), first = n < size - at ? n : size - at;
    __builtin_memcpy(buf + at, s, first);
    if (first < n) __builtin_memcpy(buf, s + first, n - first);
    head += n;
    return n;
  }
  uint32_t get(uint8_t *d, uint32_t n)
  {
    if (n > used()) n = used();
    if (!n) return 0;
    const uint32_t at = tail & (size - 1), first = n < size - at ? n : size - at;
    __builtin_memcpy(d, buf + at, first);
    if (first < n) __builtin_memcpy(d + first, buf, n - first);
    tail += n;
    return n;
  }
};

}  // namespace pianousb
