// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-keepawake itself (included), its assertions, registry, power source and clock from memory (mock_iokit.c): when does it keep the
// tablet from idle sleep? Run by run-desktop4-host.sh, which also builds it against an older tree (KEEPAWAKE_DIR) to show what failed there.
#include "mock_iokit.h"
#include <net/if.h>
#include <time.h>
#ifndef DESKTOP4_BASE
#include "DebugSession.h"
static struct ka_signs gSigns;
static struct ka_signs mock_signs(const char *bsd);
#define ka_signs_read mock_signs
#endif
static uint64_t gNow = 5000;   // seconds
static __attribute__((unused)) uint64_t mock_clock(clockid_t id) { return id == CLOCK_MONOTONIC ? gNow * 1000000000ull : 0; }
#define clock_gettime_nsec_np mock_clock
#define main piano_keepawake_main
#include "piano-keepawake.c"
#undef main

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

#ifndef DESKTOP4_BASE
static struct ka_signs mock_signs(const char *bsd)
{
  if (strcmp(bsd, "en9")) abort();
  return gSigns;
}
#define SIGNS(...) (gSigns = (struct ka_signs){__VA_ARGS__})
#else
#define SIGNS(...) ((void)0)
#endif
static uint32_t gPackets;
static void quiet(void) { SIGNS(0, 0, gPackets, UINT64_MAX); }

static const char *held(void)
{
  static char all[600];
  all[0] = 0;
  for (unsigned i = 0; i < MOCK_ASSERTIONS; ++i)
    if (gMock.held[i][0]) snprintf(all + strlen(all), sizeof all - strlen(all), "%s%s", *all ? "," : "", gMock.held[i]);
  return all;
}
#define HELD(want) CHECK(!strcmp(held(), want))
#define IDLE "PreventUserIdleSystemSleep"

static void later(unsigned seconds)   // the 10 s check, SECONDS long
{
  for (unsigned i = 0; i < seconds; i += 10) {
    gNow += 10;
    evaluate("check");
  }
}
static void file(const char *path, int there)
{
  char p[1024];
  path_of(path, p, sizeof p);
  if (!there) {
    unlink(p);
    return;
  }
  FILE *f = fopen(p, "w");
  if (f) fclose(f);
}

int main(int argc, char **argv)
{
  if (argc != 2) return 2;
  gRoot = argv[1];
  gLaunchctl = "/usr/bin/false";

  printf("battery, whatever is plugged in: nothing held\n");
  gMock.power = "Battery Power";
  gMock.link = 2;
  SIGNS(0, 3, 0, 0);
  evaluate("start");
  HELD("");

  printf("AC and the Mac's link: a session is assumed when the cable comes\n");
  gMock.power = "AC Power";
  quiet();
  on_power(NULL);
  HELD(IDLE);
  later(1700);
  HELD(IDLE);

  printf("nobody uses the link for 30 min: a tablet that only charges sleeps by the owner's timer\n");
  later(200);
  HELD("");

  printf("a short command (its packets only) starts a session again; it lasts 30 min\n");
  gPackets += 40;
  quiet();
  later(10);
  HELD(IDLE);
  later(1780);
  HELD(IDLE);
  later(40);
  HELD("");

  printf("the link's own chatter is no session\n");
  for (int i = 0; i < 200; ++i) {
    gPackets += 3;
    quiet();
    later(10);
  }
  HELD("");

  printf("a connection that stays silent for hours is a session\n");
  SIGNS(0, 1, gPackets, UINT64_MAX);
  later(4 * 3600);
  HELD(IDLE);
  quiet();
  later(1900);
  HELD("");

  printf("the USB console: used 2 min ago, then left alone\n");
  SIGNS(0, 0, gPackets, 120);
  later(10);
  HELD(IDLE);
  quiet();
  later(1900);
  HELD("");

  printf("signs that cannot be read hold: no session is lost to a failed read\n");
  SIGNS(1, 0, gPackets, UINT64_MAX);
  later(3600);
  HELD(IDLE);

  printf("AC -> battery at once, also in a session; AC again: the cable came again\n");
  SIGNS(0, 1, gPackets, UINT64_MAX);
  gMock.power = "Battery Power";
  on_power(NULL);
  HELD("");
  gMock.power = "AC Power";
  quiet();
  on_power(NULL);
  HELD(IDLE);

  printf("a charger, no answer from powerd: nothing\n");
  gMock.link = 0;
  later(10);
  HELD("");
  gMock.link = 2;
  gMock.power = NULL;
  later(10);
  HELD("");

  printf("a session never holds more than idle sleep: the cover, the power key and pmset sleepnow still sleep the tablet\n");
  gMock.power = "AC Power";
  SIGNS(0, 1, gPackets, UINT64_MAX);
  later(10);
  HELD(IDLE);

  printf("the owner's files: the display with a session only, force always\n");
  file(KA_DISPLAY, 1);
  later(10);
  HELD(IDLE ",PreventUserIdleDisplaySleep");
  quiet();
  later(1900);
  HELD("");
  file(KA_DISPLAY, 0);
  file(KA_FORCE, 1);
  gMock.power = "Battery Power";
  later(10);
  CHECK(gHeld.mask == KA_ALL);
  file(KA_FORCE, 0);
  later(10);
  HELD("");
  CHECK(gMock.registry_writes == 0);

  printf("%d of %d checks passed\n", checks - failures, checks);
  return failures != 0;
}
