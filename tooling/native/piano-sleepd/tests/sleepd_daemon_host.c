// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host state-machine & plist integration test for piano-sleepd.c (compiled with PIANO_SLEEPD_HOST_TEST):
// exercises display-off -> 15s grace -> IOPMSleepSystem, early screen wake cancellation, AC -> battery
// unplug transition, busy assertion / piano-update / external USB 30s retry, dark wake re-arming, and
// live AutoDeepSleepOnDisplayOff plist toggle.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern void sleepd_test_reset(const char *plist_path, uint32_t grace_sec, uint32_t retry_sec, bool allow_ac, bool dry_run);
extern void sleepd_test_set_display(int gop_power, int dpu_power, int wrangler_power);
extern void sleepd_test_set_power(bool on_battery);
extern void sleepd_test_set_busy(bool busy, const char *reason);
extern void sleepd_test_set_usb(bool attached);
extern void sleepd_test_reload_prefs(void);
extern void sleepd_test_fire_timer(void);
extern void sleepd_test_dark_wake(void);
extern bool sleepd_test_timer_armed(uint32_t *out_sec);
extern unsigned sleepd_test_sleep_calls(void);
extern bool sleepd_test_is_enabled(void);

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

static void write_plist(const char *path, const char *xml)
{
  FILE *f = fopen(path, "wb");
  assert(f != NULL);
  fputs(xml, f);
  fclose(f);
}

int main(void)
{
  char dir[] = "/tmp/piano-sleepd-test-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char plist[512];
  snprintf(plist, sizeof(plist), "%s/com.unixnu.piano.plist", dir);

  // 1. Default absent plist -> enabled=true, grace=15s, zero timer while lit
  uint32_t sec = 0;
  sleepd_test_reset(plist, 15, 30, false, false);
  CHECK(sleepd_test_is_enabled());
  CHECK(!sleepd_test_timer_armed(&sec));
  CHECK(sleepd_test_sleep_calls() == 0);

  // 2. Display turns off on battery -> arms 15s grace timer -> fires -> IOPMSleepSystem once
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 1);
  CHECK(!sleepd_test_timer_armed(&sec));

  // 3. Dark wake with display still off -> re-arms 15s grace; user wakes screen before 15s -> disarms!
  sleepd_test_dark_wake();
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  sleepd_test_set_display(1, -1, 1);
  CHECK(!sleepd_test_timer_armed(&sec));
  CHECK(sleepd_test_sleep_calls() == 1);

  // 4. Busy with music / caffeinate -> retries at 30s until clear, then sleeps
  sleepd_test_set_busy(true, "coreaudiod (312) music playback");
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 1);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 30);
  sleepd_test_set_busy(false, NULL);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 2);

  // 5. External IOUSBHostDevice attached -> blocks sleep (30s retry) until unplugged
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_usb(true);
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 2);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 30);
  sleepd_test_set_usb(false);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 3);

  // 6. On AC power -> zero timer while plugged in; unplugging AC while screen is off arms 15s grace!
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_power(false);
  sleepd_test_set_display(0, -1, 0);
  CHECK(!sleepd_test_timer_armed(&sec));
  sleepd_test_set_power(true);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 4);

  // 7. Toggle AutoDeepSleepOnDisplayOff off via plist (both "off" string and <false/> bool) -> disarms immediately!
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 15);
  write_plist(plist,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
              "<plist version=\"1.0\"><dict>"
              "<key>AutoDeepSleepOnDisplayOff</key><string>off</string>"
              "</dict></plist>");
  sleepd_test_reload_prefs();
  CHECK(!sleepd_test_is_enabled());
  CHECK(!sleepd_test_timer_armed(&sec));

  // Boolean <false/> form also respected, and <true/> + custom grace=20 re-arms with 20s!
  write_plist(plist,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
              "<plist version=\"1.0\"><dict>"
              "<key>AutoDeepSleepOnDisplayOff</key><false/>"
              "</dict></plist>");
  sleepd_test_reload_prefs();
  CHECK(!sleepd_test_is_enabled());

  write_plist(plist,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
              "<plist version=\"1.0\"><dict>"
              "<key>AutoDeepSleepOnDisplayOff</key><true/>"
              "<key>AutoDeepSleepGraceSeconds</key><integer>20</integer>"
              "</dict></plist>");
  sleepd_test_reload_prefs();
  CHECK(sleepd_test_is_enabled());
  CHECK(sleepd_test_timer_armed(&sec) && sec == 20);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 5);

  unlink(plist);
  rmdir(dir);

  if (gFailures) {
    fprintf(stderr, "sleepd_daemon_host: %d/%d checks FAILED\n", gFailures, gChecks);
    return 1;
  }
  printf("sleepd_daemon_host: all %d checks passed\n", gChecks);
  return 0;
}
