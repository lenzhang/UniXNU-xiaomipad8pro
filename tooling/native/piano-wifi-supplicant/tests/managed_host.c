// SPDX-License-Identifier: GPL-2.0-or-later
// No credential, authenticator or socket. Only opaque generation handles and
// the lengths/type/flags of a synthetic empty Key envelope reach this test.
#include "../ManagedJoin.h"
#include <assert.h>
#include <stdio.h>

static void exercise(uint8_t akm)
{
  struct managed_join j = {0};
  const uint8_t a[6] = {1}, b[6] = {2};
  uint8_t frame[100] = {2, 3, 0, 95, 2, 0, akm == 5 ? 0x8b : 0x8a};
  const uint32_t current = 11, stale = 10;
  managed_begin(&j, current, 0);
  for (size_t i = 0; i < 99; ++i)
    assert(managed_receive(&j, current, akm, a, a, frame, i, 10) == ManagedDrop);
  assert(managed_receive(&j, current, akm, a, b, frame, 99, 10) == ManagedDrop);
  assert(managed_receive(&j, stale, akm, a, a, frame, 99, 10) == ManagedDrop);
  assert(managed_receive(&j, current, akm, a, a, frame, sizeof frame, 10) == ManagedHeld);
  assert(j.held == 99 && !j.ready);
  frame[0] = 1;
  assert(managed_receive(&j, current, akm, a, a, frame, 99, 11) == ManagedDrop && j.first[0] == 2);
  assert(!managed_success(&j, stale, 12) && !j.ready);
  assert(managed_success(&j, current, 13) && j.held == 99);
  managed_forget_frame(&j);
  assert(!j.held && !j.first[0] && !j.first[6]);
  assert(!managed_success(&j, current, 14) && j.deadline_ms == 9513);
  assert(managed_expired(&j, 9513));
  managed_begin(&j, current + 1, 20);
  assert(!j.ready && !managed_success(&j, current, 21));
  assert(managed_success(&j, current + 1, 22));
  assert(managed_receive(&j, current + 1, akm, b, b, frame, 99, 23) == ManagedProcess);
  assert(!j.held);
  managed_begin(&j, current + 2, 30);
  assert(managed_receive(&j, current + 2, akm, a, a, frame, 99, 31) == ManagedHeld);
  assert(!managed_success(&j, current + 2, 60030));
  managed_begin(&j, 0, 0);  // canceled or refused
  assert(!j.held && !j.ready && !j.first[0] && !j.deadline_ms);
  assert(!managed_success(&j, current + 2, 32));
  managed_begin(&j, 14, 40);
  frame[5] = 1;  // MIC, not an initial request
  assert(managed_receive(&j, 14, akm, a, a, frame, 99, 41) == ManagedDrop);
  frame[5] = 0;
  frame[98] = 1;
  assert(managed_receive(&j, 14, akm, a, a, frame, 99, 42) == ManagedDrop);
}

int main(void)
{
  exercise(1);
  exercise(5);
  assert(!managed_akm(0) && !managed_akm(2) && !managed_akm(6) && !managed_akm(8));
  puts("managed_host: both managed AKMs, two orders, replacement, refusal, timeout and Personal controls passed");
  return 0;
}
