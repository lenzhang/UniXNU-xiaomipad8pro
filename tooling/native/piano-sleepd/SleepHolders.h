// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// How long a program may keep the tablet awake behind a dark screen (piano-sleepd.c, tests/sleep_holders_host.c).
//
// Some programs ask macOS not to sleep as long as they run, not only while they have something to do: remote desktops, phone
// links, chat programs. A MacBook does not notice, it sleeps when its lid is closed whoever asks. With the screen turned off by the
// power key nothing closes here, so one such program empties the battery in a night. On battery a program therefore gets some
// minutes of dark screen; after that its wish counts no more, until it has let go of it. What takes longer stands still in the
// sleep and goes on after it.
//
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tools/tablet/opd-sleepd/sleep-holders.h (pull request 520, see NOTICE);
// the ten minutes are that project's. No macOS headers and no clock here: the caller says how many seconds the tablet has been
// awake (they stand still in a sleep).
#ifndef PIANO_SLEEP_HOLDERS_H
#define PIANO_SLEEP_HOLDERS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { PIANO_HOLDER_MINUTES = 10, PIANO_HOLDERS_MAX = 64, PIANO_HOLDER_LIT_LOOK_SEC = 60 };

struct piano_sleep_holder {
  int pid;
  double held;     // seconds it asked with the screen dark, on battery
  uint32_t look;   // the look it was last met in, 0 = free
};

struct piano_sleep_holders {   // all zero at first
  struct piano_sleep_holder one[PIANO_HOLDERS_MAX];
  uint32_t look;
  double at, add;
};

// Sound that plays or is recorded, and what the user has switched on for just this, may take all night: caffeinate, Keep Awake and
// debug sessions (piano-keepawake), Internet Sharing.
static inline bool piano_holder_no_limit(const char *proc)
{
  return proc && (!strcmp(proc, "coreaudiod") || !strcmp(proc, "caffeinate") || !strcmp(proc, "piano-keepawake") ||
                  !strcmp(proc, "InternetSharing"));
}

// A look at all programs begins. now: seconds awake; since: what `now` was when their time began to count.
static inline void piano_holders_look(struct piano_sleep_holders *s, double now, double since)
{
  const double from = s->at > since ? s->at : since;
  s->add = now > from ? now - from : 0;
  s->at = now;
  if (++s->look == 0) s->look = 1;
}

// This program asks the tablet to stay awake, once or several times. Does that count? limit: in seconds, 0 = always.
static inline bool piano_holder_counts(struct piano_sleep_holders *s, int pid, double limit)
{
  struct piano_sleep_holder *mine = NULL, *spare = NULL;
  for (int i = 0; i < PIANO_HOLDERS_MAX; ++i) {
    struct piano_sleep_holder *one = &s->one[i];
    if (one->look != 0 && one->pid == pid) mine = one;
    if (one->look == 0 && !spare) spare = one;
  }
  if (!mine && limit > 0 && spare) {   // from now on
    mine = spare;
    mine->pid = pid;
    mine->held = 0;
  } else if (mine && mine->look != s->look) {
    mine->held += s->add;
  }
  if (mine) mine->look = s->look;
  return limit <= 0 || (mine && mine->held < limit);   // no room, more than any tablet runs: rather a sleep too early than none
}

// The look is over: who was not met in it has let go, and may ask anew.
static inline void piano_holders_looked(struct piano_sleep_holders *s)
{
  for (int i = 0; i < PIANO_HOLDERS_MAX; ++i) {
    if (s->one[i].look != s->look) s->one[i].look = 0;
  }
}

// Is there a program whose minutes run? Then the daemon has to look now and then whether it has let go, also while the screen is lit.
static inline bool piano_holders_any(const struct piano_sleep_holders *s)
{
  for (int i = 0; i < PIANO_HOLDERS_MAX; ++i) {
    if (s->one[i].look != 0) return true;
  }
  return false;
}

#endif
