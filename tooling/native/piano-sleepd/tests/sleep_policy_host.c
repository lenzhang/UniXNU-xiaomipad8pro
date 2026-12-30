// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SleepPolicy.h: grace/retry clamping, boolean preference strings,
// external GOP role filtering, IOPMAssertion filtering (ignoring powerd's "display is on"
// while respecting music/audio, downloads, caffeinate, piano-update, and external USB),
// and zero-polling timer state transitions.
#include "../SleepPolicy.h"
#include <stdio.h>

static int gFailures = 0;
static int gChecks = 0;
#define CHECK(cond)                                                            \
  do {                                                                         \
    ++gChecks;                                                                 \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      ++gFailures;                                                             \
    }                                                                          \
  } while (0)

int main(void)
{
  // 1. Grace & retry clamping (default 15s grace, 30s retry)
  CHECK(piano_sleep_clamp_grace(15) == 15);
  CHECK(piano_sleep_clamp_grace(3) == 3);
  CHECK(piano_sleep_clamp_grace(3600) == 3600);
  CHECK(piano_sleep_clamp_grace(0) == 15);
  CHECK(piano_sleep_clamp_grace(2) == 15);
  CHECK(piano_sleep_clamp_grace(-5) == 15);
  CHECK(piano_sleep_clamp_grace(7200) == 15);

  CHECK(piano_sleep_clamp_retry(30) == 30);
  CHECK(piano_sleep_clamp_retry(5) == 5);
  CHECK(piano_sleep_clamp_retry(3600) == 3600);
  CHECK(piano_sleep_clamp_retry(4) == 30);
  CHECK(piano_sleep_clamp_retry(-1) == 30);
  CHECK(piano_sleep_clamp_retry(4000) == 30);

  // 2. Boolean string parsing
  CHECK(piano_sleep_parse_bool_str("on") == 1);
  CHECK(piano_sleep_parse_bool_str("true") == 1);
  CHECK(piano_sleep_parse_bool_str("1") == 1);
  CHECK(piano_sleep_parse_bool_str("yes") == 1);
  CHECK(piano_sleep_parse_bool_str("off") == 0);
  CHECK(piano_sleep_parse_bool_str("false") == 0);
  CHECK(piano_sleep_parse_bool_str("0") == 0);
  CHECK(piano_sleep_parse_bool_str("no") == 0);
  CHECK(piano_sleep_parse_bool_str("junk") == -1);
  CHECK(piano_sleep_parse_bool_str(NULL) == -1);

  // 3. External NativeGopDisplay roles skipped
  CHECK(!piano_sleep_is_external_gop_role(NULL));
  CHECK(!piano_sleep_is_external_gop_role(""));
  CHECK(!piano_sleep_is_external_gop_role("panel"));
  CHECK(piano_sleep_is_external_gop_role("piano-dp-fake"));
  CHECK(piano_sleep_is_external_gop_role("piano-dp-physical"));

  // 4. IOPMAssertion filtering
  // powerd's "display is on" assertion must NOT block auto-sleep when the panel is off
  CHECK(!piano_sleep_assertion_blocks("PreventUserIdleSystemSleep", 255,
                                      "powerd", "InternalPreventSleep: \"display is on\""));
  // Another powerd assertion (e.g. network wake / darkwake hold) DOES block
  CHECK(piano_sleep_assertion_blocks("PreventSystemSleep", 255,
                                     "powerd", "Powerd - Prevent sleep while darkwake active"));
  // Active music / audio (coreaudiod) blocks
  CHECK(piano_sleep_assertion_blocks("PreventUserIdleSystemSleep", 255,
                                     "coreaudiod", "com.apple.audio.AppleHDAEngineOutput.context.preventuseridlesleep"));
  // Active download (nsurlsessiond / Safari) blocks
  CHECK(piano_sleep_assertion_blocks("PreventUserIdleSystemSleep", 255,
                                     "nsurlsessiond", "NSURLSessionTask background download"));
  // caffeinate blocks
  CHECK(piano_sleep_assertion_blocks("NoIdleSleepAssertion", 255,
                                     "caffeinate", "caffeinate command-line tool"));
  // Inactive assertion (level == 0) or display-only assertion from inactive source does not block
  CHECK(!piano_sleep_assertion_blocks("PreventUserIdleSystemSleep", 0, "caffeinate", "off"));
  CHECK(!piano_sleep_assertion_blocks("PreventUserIdleDisplaySleep", 255, "WindowServer", "user active"));
  CHECK(!piano_sleep_assertion_blocks("BackgroundTask", 255, "mds", "indexing"));

  // Critical update process protection
  CHECK(piano_sleep_process_blocks("piano-update"));
  CHECK(piano_sleep_process_blocks("piano-esp-fat"));
  CHECK(!piano_sleep_process_blocks("Finder"));
  CHECK(!piano_sleep_process_blocks(NULL));

  // 5. State machine decisions
  struct piano_sleep_facts f = {
    .enabled = true,
    .display_off = false,
    .allow_ac = false,
    .on_battery = true,
    .has_blocking_activity = false,
    .has_external_usb = false,
    .dry_run = false,
  };
  // Lit screen -> DISARM (zero polling)
  CHECK(piano_sleep_on_state_change(&f, false) == PIANO_SLEEP_DISARM);
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_DISARM);

  // Screen turns off on battery -> ARM_GRACE, then SLEEP_NOW
  f.display_off = true;
  CHECK(piano_sleep_on_state_change(&f, false) == PIANO_SLEEP_ARM_GRACE);
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_NOW);

  // Disabled via AutoDeepSleepOnDisplayOff=off -> DISARM
  f.enabled = false;
  CHECK(piano_sleep_on_state_change(&f, true) == PIANO_SLEEP_DISARM);
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_DISARM);
  f.enabled = true;

  // On AC power without -a -> HOLD_AC (no timer polling!)
  f.on_battery = false;
  CHECK(piano_sleep_on_state_change(&f, false) == PIANO_SLEEP_HOLD_AC);
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_HOLD_AC);

  // On AC power with -a -> ARM_GRACE / SLEEP_NOW
  f.allow_ac = true;
  CHECK(piano_sleep_on_state_change(&f, false) == PIANO_SLEEP_ARM_GRACE);
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_NOW);
  f.allow_ac = false;
  f.on_battery = true;

  // Busy assertion or external USB -> RETRY_BUSY
  f.has_blocking_activity = true;
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_RETRY_BUSY);
  f.has_blocking_activity = false;
  f.has_external_usb = true;
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_RETRY_BUSY);
  f.has_external_usb = false;

  // Dry-run (-n) -> WOULD_SLEEP
  f.dry_run = true;
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_WOULD_SLEEP);

  if (gFailures) {
    fprintf(stderr, "sleep_policy_host: %d/%d checks FAILED\n", gFailures, gChecks);
    return 1;
  }
  printf("sleep_policy_host: all %d checks passed\n", gChecks);
  return 0;
}
