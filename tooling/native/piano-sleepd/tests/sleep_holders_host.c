// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Host test of SleepHolders.h: how long a program may keep the tablet awake behind a dark screen. The first case is a program that
// asks from its start on and never lets go. Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release
// tests/sleep_holders_host_test.cpp (pull request 520).
#include "../SleepHolders.h"

#include <stdio.h>

static int gFail = 0;
#define EXPECT_EQ(a, b)                                                                                     \
  do {                                                                                                      \
    const long long a_ = (long long)(a), b_ = (long long)(b);                                               \
    if (a_ != b_) {                                                                                         \
      fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, a_, #b, b_);          \
      ++gFail;                                                                                              \
    }                                                                                                       \
  } while (0)

static const double kTen = PIANO_HOLDER_MINUTES * 60.0;
enum { kLink = 1055, kSync = 6193, kLoad = 700 };

// One look at a tablet where only `pid` asks (0 = nobody). Does it stay awake?
static bool look(struct piano_sleep_holders *s, double now, double dark, int pid, double limit)
{
  piano_holders_look(s, now, dark);
  const bool stays = pid != 0 && piano_holder_counts(s, pid, limit);
  piano_holders_looked(s);
  return stays;
}

static void asks_for_ever(void)
{
  static struct piano_sleep_holders s;
  double now = 1000, dark = now;
  int looks = 0;
  for (now += 10; looks < 1000 && look(&s, now, dark, kLink, kTen); now += 30) ++looks;
  EXPECT_EQ(now - dark, 610);   // ten minutes after it was first met, not a night
  EXPECT_EQ(looks, 20);
  EXPECT_EQ(look(&s, now + 10, dark, kLink, kTen), 0);

  dark = now + 7200;            // used for two hours, then dark again: it has never let go
  EXPECT_EQ(look(&s, dark + 10, dark, kLink, kTen), 0);

  EXPECT_EQ(look(&s, dark + 40, dark, 0, kTen), 0);   // it lets go, and asks anew later
  EXPECT_EQ(look(&s, dark + 70, dark, kLink, kTen), 1);
}

// With a lit screen or on the charger nobody's minutes run, but whoever lets go there has let go.
static void lets_go_while_lit(void)
{
  static struct piano_sleep_holders s;
  EXPECT_EQ(piano_holders_any(&s), 0);
  for (double now = 10; now <= 700; now += 30) (void)look(&s, now, 0, kLoad, kTen);
  EXPECT_EQ(look(&s, 710, 0, kLoad, kTen), 0);     // used up
  EXPECT_EQ(look(&s, 800, 800, kLoad, 0), 1);      // on the charger: no end, and still known
  EXPECT_EQ(piano_holders_any(&s), 1);
  EXPECT_EQ(look(&s, 900, 890, kLoad, kTen), 0);   // it has not let go
  EXPECT_EQ(look(&s, 960, 960, 0, 0), 0);          // gone
  EXPECT_EQ(piano_holders_any(&s), 0);
  EXPECT_EQ(look(&s, 1010, 1000, kLoad, kTen), 1); // a new job, with minutes of its own
  EXPECT_EQ(look(&s, 1100, 1100, kLink, 0), 1);    // a look without an end makes no entries
  EXPECT_EQ(piano_holders_any(&s), 0);
}

static void lit_time_does_not_count(void)
{
  static struct piano_sleep_holders s;
  EXPECT_EQ(look(&s, 110, 100, kLoad, kTen), 1);
  EXPECT_EQ(look(&s, 400, 100, kLoad, kTen), 1);     // 290 s so far
  EXPECT_EQ(look(&s, 9010, 9000, kLoad, kTen), 1);   // lit for hours meanwhile: 300 s
  EXPECT_EQ(look(&s, 9300, 9000, kLoad, kTen), 1);   // 590 s
  EXPECT_EQ(look(&s, 9310, 9000, kLoad, kTen), 0);   // 600 s
}

static void side_by_side(void)
{
  static struct piano_sleep_holders s;
  for (double now = 10; now <= 600; now += 30) {
    piano_holders_look(&s, now, 0);
    EXPECT_EQ(piano_holder_counts(&s, kLink, kTen), 1);
    EXPECT_EQ(piano_holder_counts(&s, kLink, kTen), 1);   // asks twice: its time counts once
    EXPECT_EQ(piano_holder_counts(&s, kLoad, kTen), 1);
    piano_holders_looked(&s);
  }
  piano_holders_look(&s, 610, 0);
  EXPECT_EQ(piano_holder_counts(&s, kLink, kTen), 0);     // both at the same moment, not one after the other
  EXPECT_EQ(piano_holder_counts(&s, kLoad, kTen), 0);
  EXPECT_EQ(piano_holder_counts(&s, kSync, kTen), 1);     // one that has just come
  piano_holders_looked(&s);
}

static void no_limit(void)
{
  static struct piano_sleep_holders s;
  for (double now = 10; now < 40000; now += 30) EXPECT_EQ(look(&s, now, 0, kLink, 0), 1);
  static const char *const free_ones[] = {"coreaudiod", "caffeinate", "piano-keepawake", "InternetSharing"};
  for (size_t i = 0; i < sizeof(free_ones) / sizeof(free_ones[0]); ++i) EXPECT_EQ(piano_holder_no_limit(free_ones[i]), 1);
  static const char *const others[] = {"oplus_remote_service", "bluetoothd", "powerd", "apsd", "Google Chrome", "nsurlsessiond", ""};
  for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); ++i) EXPECT_EQ(piano_holder_no_limit(others[i]), 0);
  EXPECT_EQ(piano_holder_no_limit(NULL), 0);
}

static void full(void)
{
  static struct piano_sleep_holders s;
  piano_holders_look(&s, 10, 0);
  for (int pid = 1; pid <= PIANO_HOLDERS_MAX; ++pid) EXPECT_EQ(piano_holder_counts(&s, pid, kTen), 1);
  EXPECT_EQ(piano_holder_counts(&s, 9999, kTen), 0);
  piano_holders_looked(&s);
  EXPECT_EQ(look(&s, 40, 0, 0, kTen), 0);
  EXPECT_EQ(look(&s, 70, 0, 9999, kTen), 1);   // the others have gone
}

int main(void)
{
  asks_for_ever();
  lets_go_while_lit();
  lit_time_does_not_count();
  side_by_side();
  no_limit();
  full();
  if (gFail) {
    fprintf(stderr, "sleep_holders_host: %d FAILED\n", gFail);
    return 1;
  }
  printf("sleep_holders_host: ok\n");
  return 0;
}
