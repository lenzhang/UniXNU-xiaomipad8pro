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
  PIANO_SLEEPD_DEFAULT_GRACE_SEC = 10,   // as opd-sleepd of GuangYiDing/OPPO-Pad-Mini-macOS-Release (its -g)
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
  // `caffeinate -d`, Keep Awake and video players hold only these; WindowServer's own says no more than that the user was active.
  const bool display_sleep_type =
      (!strcmp(type, "PreventUserIdleDisplaySleep") || !strcmp(type, "NoDisplaySleepAssertion")) &&
      !(proc_name && !strcmp(proc_name, "WindowServer"));
  if (!system_sleep_type && !display_sleep_type) return false;
  if (proc_name && !strcmp(proc_name, "powerd") &&
      assertion_name && strstr(assertion_name, "display is on") != NULL) {
    return false;
  }
  return true;
}

// Update processes that must never be interrupted mid-stage, even between assertions. piano-update is a shell script and its
// stages are Python and shell scripts, so the kernel names those processes after the interpreter ("bash", "Python"): only the
// native helpers can be told by name, the rest by the script in their arguments.
static inline bool piano_sleep_process_blocks(const char *comm)
{
  if (!comm || !*comm) return false;
  return !strcmp(comm, "piano-update") || !strcmp(comm, "piano-esp-fat");
}

static inline bool piano_sleep_is_interpreter(const char *comm)
{
  if (!comm) return false;
  return !strcmp(comm, "sh") || !strcmp(comm, "bash") || !strcmp(comm, "zsh") || !strcmp(comm, "dash") ||
         !strncmp(comm, "python", 6) || !strncmp(comm, "Python", 6);
}

// Whether an interpreter's argument names a script of the update: piano-update itself, a file of its libexec directory
// (stage_system.py, updater.py, install-pack.sh ...), or the userland archive's apply-update.sh.
static inline bool piano_sleep_script_blocks(const char *arg)
{
  if (!arg) return false;
  const char *slash = strrchr(arg, '/');
  const char *base = slash ? slash + 1 : arg;
  return !strcmp(base, "piano-update") || !strcmp(base, "piano-update.sh") || !strcmp(base, "apply-update.sh") ||
         strstr(arg, "/libexec/piano-update/") != NULL;
}

// KERN_PROCARGS2 of an interpreter: argc, the executable's path, padding NULs, then argv. The script is the first argument that is
// not an option; nothing after it counts (an editor or a grep that only mentions piano-update does not block).
static inline bool piano_sleep_procargs_block(const char *buf, size_t size)
{
  int argc = 0;
  if (!buf || size <= sizeof(argc)) return false;
  memcpy(&argc, buf, sizeof(argc));
  size_t at = sizeof(argc);
  while (at < size && buf[at]) ++at;    // the executable's path
  while (at < size && !buf[at]) ++at;
  for (int i = 0; i < argc && at < size; ++i) {
    const size_t len = strnlen(buf + at, size - at);
    if (len == size - at) return false; // cut off: no NUL to end it
    if (i > 0 && buf[at] != '-') return piano_sleep_script_blocks(buf + at);
    if (i > 0 && buf[at + 1] != '-' && strchr(buf + at, 'c')) return false;   // -c, -lc: a command's text, not a script
    at += len + 1;
  }
  return false;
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
  bool has_external_display;    // A DisplayPort monitor still shows a picture (cover closed, panel off)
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
  if (f->has_blocking_activity || f->has_external_usb || f->has_external_display) {
    return PIANO_SLEEP_RETRY_BUSY;
  }
  if (f->dry_run) {
    return PIANO_SLEEP_WOULD_SLEEP;
  }
  return PIANO_SLEEP_NOW;
}

#endif
