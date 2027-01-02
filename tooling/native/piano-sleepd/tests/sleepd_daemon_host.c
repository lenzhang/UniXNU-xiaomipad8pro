// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host state-machine & plist integration test for piano-sleepd.c (compiled with PIANO_SLEEPD_HOST_TEST):
// exercises display-off -> 10s grace -> IOPMSleepSystem, early screen wake cancellation, AC -> battery
// unplug transition, busy assertion / piano-update / external USB 30s retry, dark wake re-arming, and
// live AutoDeepSleepOnDisplayOff plist toggle.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

extern void sleepd_test_reset(const char *plist_path, uint32_t grace_sec, uint32_t retry_sec, bool allow_ac, bool dry_run);
extern void sleepd_test_set_display(int gop_power, int dpu_power, int wrangler_power);
extern void sleepd_test_set_power(bool on_battery);
extern void sleepd_test_set_busy(bool busy, const char *reason);
extern void sleepd_test_set_holder(int slot, int pid, const char *proc);
extern void sleepd_test_advance(double seconds);
extern bool sleepd_test_lit_look(void);
extern void sleepd_test_set_usb(bool attached);
extern void sleepd_test_reload_prefs(void);
extern void sleepd_test_set_external_display(bool lit);
extern int sleepd_test_scanned(void);
extern bool sleepd_test_process_is_update(int pid, char *who, size_t size);
extern bool sleepd_test_update_running(char *who, size_t size);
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

// The timer fires when it is due; true if the daemon asked for a sleep then.
static bool fire(void)
{
  uint32_t sec = 0;
  const unsigned before = sleepd_test_sleep_calls();
  if (!sleepd_test_timer_armed(&sec)) return false;
  sleepd_test_advance(sec);
  sleepd_test_fire_timer();
  return sleepd_test_sleep_calls() != before;
}

// Seconds from now until the daemon asks for a sleep; -1: not within two hours.
static int seconds_to_sleep(void)
{
  int at = 0;
  uint32_t sec = 0;
  while (at < 7200 && sleepd_test_timer_armed(&sec)) {
    at += (int)sec;
    if (fire()) return at;
  }
  return -1;
}

// A program that holds an assertion as long as it runs: ten minutes of dark screen on battery, then the tablet sleeps (SleepHolders.h).
static void holders(const char *plist)
{
  sleepd_test_reset(plist, 10, 30, false, false);
  sleepd_test_set_holder(0, 90001, "ChatProgram");
  sleepd_test_set_display(0, -1, 0);
  CHECK(seconds_to_sleep() == 10 + 600);
  // Later wakes with it still asking: no new minutes.
  sleepd_test_dark_wake();
  CHECK(seconds_to_sleep() == 10);
  // It lets go while the screen is lit, and asks again for a new job: new minutes.
  sleepd_test_set_display(1, -1, 1);
  CHECK(sleepd_test_lit_look());
  sleepd_test_set_holder(0, 0, NULL);
  CHECK(sleepd_test_lit_look());
  CHECK(!sleepd_test_lit_look());   // nobody is left to look at: no timer while lit
  sleepd_test_set_holder(0, 90001, "ChatProgram");
  sleepd_test_set_display(0, -1, 0);
  CHECK(seconds_to_sleep() == 10 + 600);

  // On a charger no minutes run, and after it the count goes on from the dark time on battery alone.
  sleepd_test_reset(plist, 10, 30, false, false);
  sleepd_test_set_holder(0, 90001, "ChatProgram");
  sleepd_test_set_display(0, -1, 0);
  for (int i = 0; i < 11; ++i) CHECK(!fire());   // met at 10 s, 300 s of its minutes gone
  sleepd_test_set_power(false);
  sleepd_test_advance(7200);
  CHECK(sleepd_test_lit_look());
  sleepd_test_set_power(true);
  CHECK(seconds_to_sleep() == 10 + 300);   // 300 s and the grace are 310 s, and a look comes every 30 s

  // Sound, and what the user switched on for it, hold as long as they like, also beside one whose minutes are over.
  static const char *const free_ones[] = {"coreaudiod", "caffeinate", "piano-keepawake", "InternetSharing"};
  for (unsigned i = 0; i < 4; ++i) {
    sleepd_test_reset(plist, 10, 30, false, false);
    sleepd_test_set_holder(0, 90001, "ChatProgram");
    sleepd_test_set_holder(1, 90002, free_ones[i]);
    sleepd_test_set_display(0, -1, 0);
    CHECK(seconds_to_sleep() == -1);
    sleepd_test_set_holder(1, 0, NULL);
    CHECK(seconds_to_sleep() == 30);
  }

  // So does an update.
  sleepd_test_reset(plist, 10, 30, false, false);
  sleepd_test_set_busy(true, "piano-update (1) active update");
  sleepd_test_set_display(0, -1, 0);
  CHECK(seconds_to_sleep() == -1);
}

int main(void)
{
  char dir[] = "/tmp/piano-sleepd-test-XXXXXX";
  assert(mkdtemp(dir) != NULL);
  char plist[512];
  snprintf(plist, sizeof(plist), "%s/com.unixnu.piano.plist", dir);

  // 1. Default absent plist -> enabled=true, grace=10s, zero timer while lit
  uint32_t sec = 0;
  sleepd_test_reset(plist, 10, 30, false, false);
  CHECK(sleepd_test_is_enabled());
  CHECK(!sleepd_test_timer_armed(&sec));
  CHECK(sleepd_test_sleep_calls() == 0);

  // 2. Display turns off on battery -> arms 10s grace timer -> fires -> IOPMSleepSystem once
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 1);
  CHECK(!sleepd_test_timer_armed(&sec));

  // 3. Dark wake with display still off -> re-arms 10s grace; user wakes screen before 10s -> disarms!
  sleepd_test_dark_wake();
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
  sleepd_test_set_display(1, -1, 1);
  CHECK(!sleepd_test_timer_armed(&sec));
  CHECK(sleepd_test_sleep_calls() == 1);

  // 4. Busy with music / caffeinate -> retries at 30s until clear, then sleeps
  sleepd_test_set_busy(true, "coreaudiod (312) music playback");
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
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
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 2);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 30);
  sleepd_test_set_usb(false);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 3);

  // 5b. A DisplayPort monitor still shows a picture with the panel off (cover closed) -> stays awake until it is gone
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_external_display(true);
  sleepd_test_set_display(0, -1, 0);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 3);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 30);
  sleepd_test_set_external_display(false);
  sleepd_test_set_display(1, -1, 1);

  // 5c. The live process scan finds a real shell script named piano-update, wherever it sits in the process list
  {
    char script[600], who[224] = "";
    snprintf(script, sizeof(script), "%s/piano-update", dir);
    write_plist(script, "#!/bin/sh\nsleep 20; :\n");
    chmod(script, 0755);
    CHECK(!sleepd_test_process_is_update(getpid(), who, sizeof(who)));
    // The list is newest first, so a script started now is found early; one that has run for a while needs the whole of it.
    // (Another update test at work on this Mac ends the scan at its script: nothing to measure then.)
    static pid_t pids[8192];
    if (!sleepd_test_update_running(who, sizeof(who)))
      CHECK(sleepd_test_scanned() >= proc_listallpids(pids, sizeof(pids)) * 3 / 4);
    else
      printf("  scan length not checked: %s\n", who);
    pid_t child = 0;
    char *const argv[] = {script, (char *)"install", NULL};
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP);   // its sleep goes with it
    CHECK(posix_spawn(&child, script, NULL, &attr, argv, environ) == 0);
    posix_spawnattr_destroy(&attr);
    bool found = false;
    for (int i = 0; i < 100 && !found; ++i) {   // exec of the interpreter takes a moment
      usleep(20000);
      found = sleepd_test_process_is_update(child, who, sizeof(who));
    }
    CHECK(found && strstr(who, "active update") != NULL);
    CHECK(sleepd_test_update_running(who, sizeof(who)));
    kill(-child, SIGKILL);
    waitpid(child, NULL, 0);
    unlink(script);
    CHECK(!sleepd_test_process_is_update(child, who, sizeof(who)));
  }

  // 6. On AC power -> zero timer while plugged in; unplugging AC while screen is off arms 10s grace!
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_power(false);
  sleepd_test_set_display(0, -1, 0);
  CHECK(!sleepd_test_timer_armed(&sec));
  sleepd_test_set_power(true);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
  sleepd_test_fire_timer();
  CHECK(sleepd_test_sleep_calls() == 4);

  // 7. Toggle AutoDeepSleepOnDisplayOff off via plist (both "off" string and <false/> bool) -> disarms immediately!
  sleepd_test_set_display(1, -1, 1);
  sleepd_test_set_display(0, -1, 0);
  CHECK(sleepd_test_timer_armed(&sec) && sec == 10);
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
  holders(plist);
  rmdir(dir);

  if (gFailures) {
    fprintf(stderr, "sleepd_daemon_host: %d/%d checks FAILED\n", gFailures, gChecks);
    return 1;
  }
  printf("sleepd_daemon_host: all %d checks passed\n", gChecks);
  return 0;
}
