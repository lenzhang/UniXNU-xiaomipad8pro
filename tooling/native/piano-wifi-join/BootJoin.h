// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The boot join's decisions, free of any framework. One step looks at the current state and names the one thing to do next.
// Nothing ends because time has passed: a service that is late is waited for, and every wait ends with a change that can be
// observed (the driver, its interface, airportd, the power, locationd, the profile file). What does end it: the network is
// joined, somebody else asked for one, the owner's settings say no, or the network refused the credential.
#pragma once
#include <stdint.h>

enum {
  JoinGraceSeconds = 35,         // airportd's own auto-join comes first, from the moment its powered interface is there
  JoinSettleSeconds = 35,        // longer than the driver keeps one request pending (WifiJoinRequest: 22 s, then 9.5 s)
  LocationStableSeconds = 10,
  QueryRetrySeconds = 60, JoinRetrySeconds = 300, RefusedRetrySeconds = 30   // the longest pauses; the first after a failure
};

enum piano_join_action {
  JoinWait, JoinPower, JoinProvision, JoinLocation, JoinAssociate,           // what to do now
  JoinComplete, JoinNative, JoinPreserved, JoinWithdrawn, JoinRefused, JoinDiagnostic   // the ends
};

// The exit status of the child that asks for the association.
enum piano_join_attempt {
  AttemptJoined = 0, AttemptFailed = 1, AttemptAbsent = 2, AttemptNameless = 3, AttemptPowerOff = 4,
  AttemptStale = 5, AttemptNative = 6, AttemptRefused = 7,
  AttemptTimeout = 8             // no answer in time, from the network or from the API (its child was ended by the alarm)
};
enum piano_join_consent { ConsentGiven = 0, ConsentWithheld = 1, ConsentUnanswered = 2 };
enum saved_profile { SavedReady = 0, SavedUnavailable = 1, SavedPreserved = 2 };

struct piano_join_view {
  uint64_t now;           // seconds awake
  int approved;           // the owner's profile file: 1 usable, 0 gone, -1 refused
  uint64_t edition;       // counts the changes of that file
  int native;             // 1 native boot, 0 diagnostic boot, -1 the driver has not registered yet
  uint64_t instance;      // the controller and the interface it answers on, 0 without one
  uint64_t airportd;      // the airportd that adopted it, 0 without one
  uint32_t accepted;      // the newest SET20 generation, 0 without one
  int64_t current;        // the pending or authorized generation, 0 without one, -1 unreadable
  int64_t location;       // the pid of the one live locationd, 0 without one
};

struct piano_join_timer { uint64_t at; uint32_t pause; };

struct piano_join {
  enum piano_join_action end;    // JoinWait while it goes on
  const char *waiting;           // for the log
  int started, power, saved, located, tracked;
  int held;                      // the driver took the request and it ended for another reason than a timeout
  uint32_t seen, own;            // the newest request accounted for; this helper's own, if the driver took one
  uint64_t instance, airportd, edition, powered_at, own_at;
  int64_t location;
  uint64_t location_at;
  struct piano_join_timer ask_power, ask_saved, ask_location, ask_join;
};

static inline void piano_join_later(struct piano_join_timer *t, uint64_t now, uint32_t least, uint32_t most)
{
  const uint32_t next = t->pause ? t->pause * 2 : 2;
  t->pause = next < least ? least : next > most ? most : next;
  t->at = now + t->pause;
}

static inline void piano_join_soon(struct piano_join_timer *t)
{
  t->at = 0;
  t->pause = 0;
}

static inline enum piano_join_action piano_join_wait(struct piano_join *j, const char *why)
{
  j->waiting = why;
  return JoinWait;
}

static inline enum piano_join_action piano_join_step(struct piano_join *j, const struct piano_join_view *v)
{
  if (j->end) return j->end;
  if (v->approved != 1) return j->end = v->approved ? JoinRefused : JoinWithdrawn;
  if (v->native == 0) return j->end = JoinDiagnostic;
  // locationd's age counts from the first look, not from the end of the other waits.
  if (v->location != j->location) {
    j->location = v->location;
    j->location_at = v->now;
    piano_join_soon(&j->ask_location);
  }
  if (v->native < 0) return piano_join_wait(j, "driver");
  if (v->current < 0) return piano_join_wait(j, "join-state");
  if (!j->started) {
    j->started = 1;
    j->seen = v->accepted;
  }
  // A request that is not this helper's, pending, joined or already over, is the user's or airportd's. It decides from here on:
  // a network they left, or a certificate or password they refused, is not answered with a join of the saved one.
  if ((v->current && v->current != (int64_t)j->own) || (v->accepted && v->accepted != j->seen)) return j->end = JoinNative;
  // The driver may still finish this helper's own request after the API gave up on it.
  if (j->own && v->current == (int64_t)j->own) {
    if (!j->tracked) {
      j->tracked = 1;
      j->own_at = v->now;
    }
    if (v->now - j->own_at >= JoinSettleSeconds) return j->end = JoinComplete;
    return piano_join_wait(j, "own-request");
  }
  j->tracked = 0;
  if (v->edition != j->edition) {
    j->edition = v->edition;
    j->saved = 0;
    j->held = 0;
    piano_join_soon(&j->ask_saved);
    piano_join_soon(&j->ask_join);
  }
  if (v->instance != j->instance || v->airportd != j->airportd) {
    j->instance = v->instance;
    j->airportd = v->airportd;
    j->power = j->held = 0;
    piano_join_soon(&j->ask_power);
    piano_join_soon(&j->ask_saved);
    piano_join_soon(&j->ask_join);
  }
  if (!v->instance) return piano_join_wait(j, "interface");
  if (!v->airportd) return piano_join_wait(j, "airportd");
  if (!j->power) return v->now >= j->ask_power.at ? JoinPower : piano_join_wait(j, "power");
  // A saved network that is not there yet (the System keychain starts late on a first boot) does not hold the fallback up.
  if (!j->saved && v->now >= j->ask_saved.at) return JoinProvision;
  if (v->now - j->powered_at < JoinGraceSeconds) return piano_join_wait(j, "native-join");
  if (!j->located) {
    if (!v->location || v->now - j->location_at < LocationStableSeconds) return piano_join_wait(j, "locationd");
    return v->now >= j->ask_location.at ? JoinLocation : piano_join_wait(j, "location-consent");
  }
  if (j->held) return piano_join_wait(j, "change");
  return v->now >= j->ask_join.at ? JoinAssociate : piano_join_wait(j, "network");
}

static inline void piano_join_powered(struct piano_join *j, uint64_t now, int on)
{
  j->power = on;
  if (on) {
    j->powered_at = now;
    piano_join_soon(&j->ask_power);
  } else {
    piano_join_later(&j->ask_power, now, 2, QueryRetrySeconds);
  }
}

static inline void piano_join_saved(struct piano_join *j, uint64_t now, enum saved_profile result)
{
  if (result == SavedPreserved) j->end = JoinPreserved;
  else if (result == SavedReady) j->saved = 1;
  else piano_join_later(&j->ask_saved, now, 2, JoinRetrySeconds);
}

static inline void piano_join_located(struct piano_join *j, uint64_t now, enum piano_join_consent result)
{
  if (result == ConsentGiven) j->located = 1;
  else if (result == ConsentWithheld) piano_join_later(&j->ask_location, now, 2, QueryRetrySeconds);
  else j->location_at = now;   // no answer: locationd has to be stable for a while again
}

// v was read after the child ended. A child that was ended by a signal counts as AttemptTimeout.
static inline void piano_join_attempted(struct piano_join *j, const struct piano_join_view *v, int result)
{
  switch (result) {
    case AttemptPowerOff: piano_join_powered(j, v->now, 0); return;
    case AttemptNative: j->end = JoinNative; return;
    case AttemptStale: piano_join_later(&j->ask_join, v->now, 2, 2); return;
    case AttemptAbsent:
    case AttemptNameless: piano_join_later(&j->ask_join, v->now, 2, JoinRetrySeconds); return;
    case AttemptRefused: j->end = JoinRefused; return;
    default: break;
  }
  // The child looks for other requests right before it asks, so the next generation is its own. One more is a newer request,
  // which the next step finds.
  if (v->accepted && v->accepted == j->seen + 1) {
    j->own = j->seen = v->accepted;
    if (result == AttemptJoined) {
      j->end = JoinComplete;
      return;
    }
    // The driver took the request and it ended without the network being late: the user may have left it (SET22 cannot be told
    // from a failure here). Only a change of the interface, airportd or the profile asks again.
    j->held = result != AttemptTimeout;
  }
  piano_join_later(&j->ask_join, v->now, RefusedRetrySeconds, JoinRetrySeconds);
}

struct piano_join_transport {
  void *context;
  void (*look)(void *, const struct piano_join *, struct piano_join_view *);
  int (*powered)(void *);
  enum saved_profile (*provision)(void *);
  enum piano_join_consent (*locate)(void *);
  int (*associate)(void *, const struct piano_join *);
  void (*pause)(void *, const struct piano_join *);
};

static inline enum piano_join_action piano_boot_join(struct piano_join *j, const struct piano_join_transport *t)
{
  struct piano_join_view v;
  for (;;) {
    t->look(t->context, j, &v);
    const enum piano_join_action action = piano_join_step(j, &v);
    if (j->end) return j->end;
    switch (action) {
      case JoinPower: {
        const int on = t->powered(t->context);
        t->look(t->context, j, &v);
        piano_join_powered(j, v.now, on);
        break;
      }
      case JoinProvision: {
        const enum saved_profile saved = t->provision(t->context);
        t->look(t->context, j, &v);
        piano_join_saved(j, v.now, saved);
        break;
      }
      case JoinLocation: {
        const enum piano_join_consent consent = t->locate(t->context);
        const int64_t asked = j->location;
        t->look(t->context, j, &v);
        piano_join_located(j, v.now, v.location == asked ? consent : ConsentUnanswered);
        break;
      }
      case JoinAssociate: {
        const int result = t->associate(t->context, j);
        t->look(t->context, j, &v);
        piano_join_attempted(j, &v, result);
        break;
      }
      default:
        t->pause(t->context, j);
    }
  }
}
