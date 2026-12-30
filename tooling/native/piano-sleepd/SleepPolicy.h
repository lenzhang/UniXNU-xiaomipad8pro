// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// Pure C11 policy rules for piano-sleepd: screen-off auto-sleep grace/retry clamping,
// IOPMAssertion filtering (ignoring powerd's own "display is on" assertion while respecting
// audio, downloads, caffeinate, piano-update, and external USB devices), and zero-polling
// timer state transitions. No IOKit or CoreFoundation headers so host unit tests exercise
// every branch deterministically.
#ifndef PIANO_SLEEP_POLICY_H
#define PIANO_SLEEP_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PIANO_SLEEPD_PLIST_PATH "/Library/Preferences/com.unixnu.piano.plist"
#define PIANO_SLEEPD_ENABLED_KEY "AutoDeepSleepOnDisplayOff"
#define PIANO_SLEEPD_GRACE_KEY "AutoDeepSleepGraceSeconds"
#define PIANO_SLEEPD_RETRY_KEY "AutoDeepSleepRetrySeconds"
#define PIANO_SLEEPD_NOTIFY_PREFS "com.unixnu.piano-sleepd.prefs"
#define PIANO_SLEEPD_NOTIFY_POWER_SETTINGS "com.unixnu.piano.power-settings.changed"

enum {
  PIANO_SLEEPD_DEFAULT_GRACE_SEC = 15,
  PIANO_SLEEPD_MIN_GRACE_SEC = 3,
  PIANO_SLEEPD_MAX_GRACE_SEC = 3600,

  PIANO_SLEEPD_DEFAULT_RETRY_SEC = 30,
  PIANO_SLEEPD_MIN_RETRY_SEC = 5,
  PIANO_SLEEPD_MAX_RETRY_SEC = 3600,
};

static inline uint32_t piano_sleep_clamp_grace(int raw_sec)
{
  if (raw_sec < PIANO_SLEEPD_MIN_GRACE_SEC || raw_sec > PIANO_SLEEPD_MAX_GRACE_SEC) {
    return (uint32_t)PIANO_SLEEPD_DEFAULT_GRACE_SEC;
  }
  return (uint32_t)raw_sec;
}

static inline uint32_t piano_sleep_clamp_retry(int raw_sec)
{
  if (raw_sec < PIANO_SLEEPD_MIN_RETRY_SEC || raw_sec > PIANO_SLEEPD_MAX_RETRY_SEC) {
    return (uint32_t)PIANO_SLEEPD_DEFAULT_RETRY_SEC;
  }
  return (uint32_t)raw_sec;
}

// Parses a string preference value for AutoDeepSleepOnDisplayOff:
// returns 1 for on/true/1/yes, 0 for off/false/0/no, -1 for unrecognized.
static inline int piano_sleep_parse_bool_str(const char *text)
{
  if (!text) return -1;
  if (!strcmp(text, "on") || !strcmp(text, "ON") || !strcmp(text, "true") ||
      !strcmp(text, "TRUE") || !strcmp(text, "yes") || !strcmp(text, "YES") ||
      !strcmp(text, "1")) {
    return 1;
  }
  if (!strcmp(text, "off") || !strcmp(text, "OFF") || !strcmp(text, "false") ||
      !strcmp(text, "FALSE") || !strcmp(text, "no") || !strcmp(text, "NO") ||
      !strcmp(text, "0")) {
    return 0;
  }
  return -1;
}

// Whether an external NativeGopDisplay role must be ignored when locating the built-in panel.
static inline bool piano_sleep_is_external_gop_role(const char *role)
{
  if (!role || !*role) return false;
  return !strcmp(role, "piano-dp-fake") || !strcmp(role, "piano-dp-physical");
}

// Whether an active IOPMAssertion prevents automatic deep sleep when the panel is off.
// Adapted from opd-sleepd.c busy(): powerd's own "display is on" assertion does not count,
// while audio playback (coreaudiod), active downloads, caffeinate, screen sharing, or updates do.
static inline bool piano_sleep_assertion_blocks(const char *type,
                                                int level,
                                                const char *proc_name,
                                                const char *assertion_name)
{
  if (!type || level == 0) return false;
  const bool system_sleep_type =
      !strcmp(type, "PreventUserIdleSystemSleep") ||
      !strcmp(type, "NoIdleSleepAssertion") ||
      !strcmp(type, "PreventSystemSleep") ||
      !strcmp(type, "ExternalMedia");
  if (!system_sleep_type) return false;
  if (proc_name && !strcmp(proc_name, "powerd") &&
      assertion_name && strstr(assertion_name, "display is on") != NULL) {
    return false;
  }
  return true;
}

// Critical update/maintenance processes that must never be interrupted mid-stage even between assertions.
static inline bool piano_sleep_process_blocks(const char *comm)
{
  if (!comm || !*comm) return false;
  return !strcmp(comm, "piano-update") || !strcmp(comm, "piano-esp-fat");
}

enum piano_sleep_action {
  PIANO_SLEEP_DISARM = 0,       // Lit or disabled: cancel any pending timer (zero wakeups).
  PIANO_SLEEP_HOLD_AC,          // Display off on external power: stay awake, wait for power-source notification (zero polling).
  PIANO_SLEEP_ARM_GRACE,        // Display just turned off (or enabled/unplugged while off): arm one-shot grace timer.
  PIANO_SLEEP_RETRY_BUSY,       // Grace/retry expired while busy (assertion, piano-update, or external USB): arm retry timer.
  PIANO_SLEEP_WOULD_SLEEP,      // Dry-run (-n): all clear, log without calling IOPMSleepSystem, arm retry timer.
  PIANO_SLEEP_NOW,              // All clear on battery: call IOPMSleepSystem.
};

struct piano_sleep_facts {
  bool enabled;                 // AutoDeepSleepOnDisplayOff (default true)
  bool display_off;             // Built-in panel is off
  bool allow_ac;                // -a flag (default false)
  bool on_battery;              // Providing power source is Battery Power
  bool has_blocking_activity;   // IOPMAssertion or active piano-update
  bool has_external_usb;        // Non-built-in IOUSBHostDevice attached
  bool dry_run;                 // -n flag
};

// Decides what to do when state changes (display/power/prefs/wake), BEFORE a timer expires.
static inline enum piano_sleep_action piano_sleep_on_state_change(const struct piano_sleep_facts *f,
                                                                  bool timer_already_armed)
{
  if (!f->enabled || !f->display_off) {
    return PIANO_SLEEP_DISARM;
  }
  if (!f->allow_ac && !f->on_battery) {
    return PIANO_SLEEP_HOLD_AC;
  }
  if (timer_already_armed) {
    return PIANO_SLEEP_ARM_GRACE; // caller keeps existing timer running
  }
  return PIANO_SLEEP_ARM_GRACE;
}

// Decides what to do when the grace or retry timer fires.
static inline enum piano_sleep_action piano_sleep_on_timer_fire(const struct piano_sleep_facts *f)
{
  if (!f->enabled || !f->display_off) {
    return PIANO_SLEEP_DISARM;
  }
  if (!f->allow_ac && !f->on_battery) {
    return PIANO_SLEEP_HOLD_AC;
  }
  if (f->has_blocking_activity || f->has_external_usb) {
    return PIANO_SLEEP_RETRY_BUSY;
  }
  if (f->dry_run) {
    return PIANO_SLEEP_WOULD_SLEEP;
  }
  return PIANO_SLEEP_NOW;
}

#endif
