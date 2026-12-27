// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// DpuFlip host still/steady replay on Piano's bonded timing transaction.
#include <cstdio>
#include <cstring>
#include <initializer_list>
extern "C" {
void boot(), lastPorch(), quiet(), choose(unsigned), closePen(void *), power(bool);
void *connectPen(unsigned);
unsigned scan();
}
bool extra(const char *);
int main(int, char **argv)
{
  const char *name = argv[1];
  boot();
  if (!strcmp(name, "boundary")) lastPorch();
  void *pen = connectPen(0x70656e72);
  bool ok = true;
  if (!strcmp(name, "selected")) {
    for (unsigned hz : {144u, 90u, 30u, 48u, 50u, 60u, 120u}) {
      choose(hz);
      quiet();
      ok &= scan() == hz;
    }
  } else if (!strcmp(name, "sleep")) {
    power(false);
    ok &= scan() == 30;
    power(true);
    quiet();
    ok &= scan() == 120;
    power(false);
    closePen(pen);
    pen = nullptr;
    ok &= scan() == 30;
    power(true);
    quiet();
    ok &= scan() == 60;
  } else if (!strcmp(name, "sessions")) {
    void *next = connectPen(0x70656e72);
    closePen(pen);
    pen = next;
    ok &= scan() == 120;
  } else ok = extra(name);
  closePen(pen);
  ok &= scan() == 60;
  std::printf("%s %s\n", name, ok ? "PASS" : "FAIL");
  return !ok;
}
