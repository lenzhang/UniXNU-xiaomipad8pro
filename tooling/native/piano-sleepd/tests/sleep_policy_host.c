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

  // caffeinate -d and a video player hold only a display assertion: the power key's screen-off must not sleep under them
  CHECK(piano_sleep_assertion_blocks("PreventUserIdleDisplaySleep", 255, "caffeinate", "caffeinate command-line tool"));
  CHECK(piano_sleep_assertion_blocks("NoDisplaySleepAssertion", 255, "QuickTime Player", "Video playback"));
  CHECK(!piano_sleep_assertion_blocks("PreventUserIdleDisplaySleep", 0, "caffeinate", "off"));

  // Critical update process protection
  CHECK(piano_sleep_process_blocks("piano-update"));
  CHECK(piano_sleep_process_blocks("piano-esp-fat"));
  CHECK(!piano_sleep_process_blocks("Finder"));
  CHECK(!piano_sleep_process_blocks(NULL));
  // The kernel names a script after its interpreter: the script comes from the arguments
  CHECK(!piano_sleep_process_blocks("bash") && piano_sleep_is_interpreter("bash") && piano_sleep_is_interpreter("sh"));
  CHECK(piano_sleep_is_interpreter("python3.13") && piano_sleep_is_interpreter("Python") && !piano_sleep_is_interpreter("less"));
  {
    char block[256];
    const struct { int argc; const char *words; size_t size; bool blocks; } cases[] = {
#define WORDS(s) s, sizeof(s)
        {3, WORDS("/bin/bash\0\0\0/bin/sh\0/usr/local/bin/piano-update\0boot"), true},
        {4, WORDS("/bin/bash\0/bin/sh\0-eu\0/usr/local/bin/piano-update\0install"), true},
        {3, WORDS("/opt/p/Python\0\0python3\0/usr/local/libexec/piano-update/stage_system.py\0--restart"), true},
        {3, WORDS("/bin/sh\0\0sh\0/var/tmp/w/apply-update.sh\0userland-update.tar"), true},
        {3, WORDS("/bin/bash\0\0bash\0/usr/local/libexec/piano-update-notices\0x"), false},
        {3, WORDS("/bin/bash\0\0bash\0/tmp/log.sh\0/usr/local/bin/piano-update"), false},   // only mentions it
        {3, WORDS("/bin/zsh\0\0zsh\0-c\0grep x /usr/local/libexec/piano-update/updater.py"), false},
        {1, WORDS("/bin/zsh\0\0-zsh"), false},
        {9, WORDS("/bin/zsh\0\0-zsh"), false},   // argc past the block
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
      memcpy(block, &cases[i].argc, sizeof(int));
      memcpy(block + sizeof(int), cases[i].words, cases[i].size);
      CHECK(piano_sleep_procargs_block(block, sizeof(int) + cases[i].size) == cases[i].blocks);
      for (size_t cut = 0; cut < sizeof(int) + cases[i].size; ++cut) (void)piano_sleep_procargs_block(block, cut);   // ASan: no overread
    }
    // cut inside the script's name: not read past the end, not taken for a match
    CHECK(!piano_sleep_procargs_block(block, sizeof(int) + 3));
    CHECK(!piano_sleep_procargs_block(NULL, 0));
  }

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
  f.has_external_display = true;
  CHECK(piano_sleep_on_timer_fire(&f) == PIANO_SLEEP_RETRY_BUSY);
  f.has_external_display = false;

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
