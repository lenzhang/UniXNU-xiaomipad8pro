// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//
// piano-sleepd: zero-polling LaunchDaemon that puts the Xiaomi Pad 8 Pro (piano, SM8750) into deep
// sleep after its built-in screen turns off on battery power (e.g. Power key short press with
// PowerKeyShortPress=displayOff without closing a cover), unless active audio/music, caffeinate,
// Keep Awake, Internet Sharing, piano-update, or an external IOUSBHostDevice still needs the system
// awake. Any other program (a download, a chat program, a remote desktop) gets ten minutes of dark
// screen on battery for that (SleepHolders.h).
//
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tools/tablet/opd-sleepd/opd-sleepd.c
// (BSD-2-Clause-Patent; see NOTICE and LICENSE).
//
// Event sources (zero busy polling):
//   1. NativeGopDisplay / PianoDpu "piano-display-power" kIOMessageServicePropertyChange
//      (preferring the built-in panel instance with "piano-display-power-messages" = true)
//      and IODisplayWrangler power-state interest notifications as fallback.
//   2. Power-source notifications ("com.apple.system.powersources.source") so unplugging AC
//      while the screen is already off arms the grace timer without polling.
//   3. IORegisterForSystemPower notifications so system sleep cancels pending timers and dark
//      wakes with the panel still off re-arm the grace period.
//   4. /Library/Preferences/com.unixnu.piano.plist ("AutoDeepSleepOnDisplayOff", default ON)
//      via vnode watch + Darwin notify ("com.unixnu.piano.power-settings.changed" and
//      "com.unixnu.piano-sleepd.prefs").
//
// Usage:
//   piano-sleepd [-g grace_seconds] [-r retry_seconds] [-a] [-n] [--check]

#include "SleepHolders.h"
#include "SleepPolicy.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <notify.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static const char *gPlistPath = PIANO_SLEEPD_PLIST_PATH;
static uint32_t gCliGraceSec = PIANO_SLEEPD_DEFAULT_GRACE_SEC;
static uint32_t gCliRetrySec = PIANO_SLEEPD_DEFAULT_RETRY_SEC;
static bool gGraceOverriddenByCli = false;
static bool gRetryOverriddenByCli = false;

static uint32_t gGraceSec = PIANO_SLEEPD_DEFAULT_GRACE_SEC;
static uint32_t gRetrySec = PIANO_SLEEPD_DEFAULT_RETRY_SEC;
static bool gAllowAC = false;
static bool gDryRun = false;
static bool gEnabled = true;

// Display state: -1 unknown (treated as lit), 0 off, 1 on.
static int gGopDisplayPower = -1;
static int gDpuDisplayPower = -1;
static int gWranglerDisplayPower = -1;
static bool gDisplayOff = false;

// Whose minutes run (SleepHolders.h), and since when: the seconds awake at which the screen was dark and no charger fed the tablet,
// < 0 while that is not so.
static struct piano_sleep_holders gHolders;
static double gDarkSince = -1;
static dispatch_source_t gLitLook;       // a look while the screen is lit or a charger is in: who has let go?
static bool gLitLookArmed = false;

static dispatch_source_t gTimer;
static bool gTimerArmed = false;
static uint32_t gTimerScheduledSec = 0;
#ifndef PIANO_SLEEPD_HOST_TEST
static dispatch_queue_t gQueue;
static dispatch_source_t gPlistVnode;

static IONotificationPortRef gNotifyPort;
static IONotificationPortRef gRootPowerPort;
static io_connect_t gRootPowerConnect;
static io_object_t gRootPowerNotifier;
static io_connect_t gPMConnect;

static io_service_t gGopService;
static io_object_t gGopInterest;
static bool gGopMarked;

static io_service_t gDpuService;
static io_object_t gDpuInterest;

static io_service_t gWranglerService;
static io_object_t gWranglerInterest;
#endif

static void say(const char *what, const char *detail)
{
  static char last[320];
  char line[320];
  snprintf(line, sizeof(line), "%s%s%s", what, (detail && detail[0]) ? ": " : "", detail ? detail : "");
  if (strcmp(line, last) == 0) return;
  strlcpy(last, line, sizeof(last));
  char at[32];
  const time_t now = time(NULL);
  struct tm tm_now;
  strftime(at, sizeof(at), "%m-%d %H:%M:%S", localtime_r(&now, &tm_now));
  printf("%s piano-sleepd: %s\n", at, line);
  fflush(stdout);
  if (ftello(stdout) > 512 * 1024) {
    rewind(stdout);
    (void)ftruncate(fileno(stdout), 0);
  }
}

// ---- Preferences (/Library/Preferences/com.unixnu.piano.plist) ----------------------------------

static void load_prefs_from_plist(const char *path,
                                  bool *out_enabled,
                                  uint32_t *out_grace,
                                  uint32_t *out_retry)
{
  bool enabled = true;
  uint32_t grace = gCliGraceSec;
  uint32_t retry = gCliRetrySec;

  FILE *f = fopen(path, "rb");
  if (f) {
    CFMutableDataRef data = CFDataCreateMutable(kCFAllocatorDefault, 0);
    unsigned char buf[4096];
    size_t n = 0, total = 0;
    while (data && (n = fread(buf, 1, sizeof(buf), f)) > 0 && total < (1u << 20)) {
      CFDataAppendBytes(data, buf, (CFIndex)n);
      total += n;
    }
    fclose(f);
    if (data) {
      CFPropertyListRef plist = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
                                                             kCFPropertyListImmutable, NULL, NULL);
      CFRelease(data);
      if (plist && CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)plist;
        CFTypeRef val = CFDictionaryGetValue(dict, CFSTR(PIANO_SLEEPD_ENABLED_KEY));
        if (val) {
          if (CFGetTypeID(val) == CFBooleanGetTypeID()) {
            enabled = CFBooleanGetValue((CFBooleanRef)val);
          } else if (CFGetTypeID(val) == CFNumberGetTypeID()) {
            int num = 1;
            if (CFNumberGetValue((CFNumberRef)val, kCFNumberIntType, &num)) enabled = (num != 0);
          } else if (CFGetTypeID(val) == CFStringGetTypeID()) {
            char text[32] = "";
            if (CFStringGetCString((CFStringRef)val, text, sizeof(text), kCFStringEncodingUTF8)) {
              const int parsed = piano_sleep_parse_bool_str(text);
              if (parsed >= 0) enabled = (parsed != 0);
            }
          }
        }
        if (!gGraceOverriddenByCli) {
          CFTypeRef gv = CFDictionaryGetValue(dict, CFSTR(PIANO_SLEEPD_GRACE_KEY));
          int gnum = 0;
          if (gv && CFGetTypeID(gv) == CFNumberGetTypeID() &&
              CFNumberGetValue((CFNumberRef)gv, kCFNumberIntType, &gnum)) {
            grace = piano_sleep_clamp_grace(gnum);
          }
        }
        if (!gRetryOverriddenByCli) {
          CFTypeRef rv = CFDictionaryGetValue(dict, CFSTR(PIANO_SLEEPD_RETRY_KEY));
          int rnum = 0;
          if (rv && CFGetTypeID(rv) == CFNumberGetTypeID() &&
              CFNumberGetValue((CFNumberRef)rv, kCFNumberIntType, &rnum)) {
            retry = piano_sleep_clamp_retry(rnum);
          }
        }
      }
      if (plist) CFRelease(plist);
    }
  }

  *out_enabled = enabled;
  *out_grace = grace;
  *out_retry = retry;
}

// ---- Live hardware / power / assertion probes ---------------------------------------------------

#ifdef PIANO_SLEEPD_HOST_TEST
static bool gFakeOnBattery = true;
static bool gFakeBusy = false;
static char gFakeBusyReason[224] = "";
static bool gFakeExternalUsb = false;
static bool gFakeExternalDisplay = false;
static int gFakeScanned = 0;
static double gFakeUp = 1000;
static struct { int pid; const char *proc; } gFakeHolders[4];
static IOReturn gFakeSleepReturn = kIOReturnSuccess;
static unsigned gFakeSleepCalls = 0;
#endif

static double up_seconds(void)   // stands still in a sleep
{
#ifdef PIANO_SLEEPD_HOST_TEST
  return gFakeUp;
#else
  return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
#endif
}

static bool query_on_battery(void)
{
#ifdef PIANO_SLEEPD_HOST_TEST
  return gFakeOnBattery;
#else
  CFTypeRef info = IOPSCopyPowerSourcesInfo();
  if (!info) return false;
  CFStringRef type = IOPSGetProvidingPowerSourceType(info);
  const bool battery = type && CFEqual(type, CFSTR(kIOPMBatteryPowerKey));
  CFRelease(info);
  return battery;
#endif
}

static bool process_is_update(pid_t pid, char *who, size_t size)
{
  static char args[ARG_MAX];
  struct proc_bsdinfo bi;
  if (pid <= 0 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bi, (int)sizeof(bi)) != (int)sizeof(bi)) return false;
  bool blocks = piano_sleep_process_blocks(bi.pbi_comm);
  if (!blocks && piano_sleep_is_interpreter(bi.pbi_comm)) {
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t n = sizeof(args);
    blocks = sysctl(mib, 3, args, &n, NULL, 0) == 0 && piano_sleep_procargs_block(args, n);
  }
  if (blocks) snprintf(who, size, "%s (%d) active update", bi.pbi_comm, (int)pid);
  return blocks;
}

// An update at work, told by its processes. Not being able to look counts as one.
static bool update_running(char *who, size_t size)
{
  static pid_t pids[8192];
  const int count = proc_listallpids(pids, (int)sizeof(pids));   // a count of pids, not of bytes
  if (count <= 0) {
    strlcpy(who, "no process list", size);
    return true;
  }
  for (int i = 0; i < count && i < (int)(sizeof(pids) / sizeof(pids[0])); ++i) {
#ifdef PIANO_SLEEPD_HOST_TEST
    gFakeScanned = i + 1;
#endif
    if (process_is_update(pids[i], who, size)) return true;
  }
  return false;
}

// What one look at the assertions found: who holds the tablet awake, and who has used up its minutes. The first of each, as text.
struct activity {
  char who[224];
  char tired[224];
  bool holds;
};

// pid asks, for itself or (whose) for another program: every program has minutes of its own. All of them are asked, so that their
// minutes run side by side.
static void weigh_holder(struct activity *a, const char *proc, int pid, int whose, const char *text, double limit)
{
  const bool counts = piano_holder_no_limit(proc) || piano_holder_counts(&gHolders, whose, limit);
  char *out = counts ? a->who : a->tired;
  if (!out[0]) {
    char real[64] = "?";
    if (whose != pid) {
      proc_name(whose, real, sizeof(real));
      snprintf(out, sizeof(a->who), "%s (%d) by %s: %s", real, whose, proc, text);
    } else {
      snprintf(out, sizeof(a->who), "%s (%d) %s", proc, pid, text);
    }
  }
  if (counts) a->holds = true;
}

// limit: how many seconds a program may hold, 0 = as long as it likes.
static bool query_blocking_activity(struct activity *act, double limit)
{
  char *const who = act->who;
  const size_t size = sizeof(act->who);
  memset(act, 0, sizeof(*act));
  const double now = up_seconds();
  piano_holders_look(&gHolders, now, gDarkSince >= 0 ? gDarkSince : now);
#ifdef PIANO_SLEEPD_HOST_TEST
  for (size_t i = 0; i < sizeof(gFakeHolders) / sizeof(gFakeHolders[0]); ++i) {
    if (gFakeHolders[i].pid) weigh_holder(act, gFakeHolders[i].proc, gFakeHolders[i].pid, gFakeHolders[i].pid, "test", limit);
  }
  piano_holders_looked(&gHolders);
  if (act->holds) return true;
  if (gFakeBusy) {
    strlcpy(who, gFakeBusyReason[0] ? gFakeBusyReason : "test assertion", size);
    return true;
  }
  return false;
#else
  // 1. Check active critical update helper processes first.
  if (update_running(who, size)) return true;

  // 2. Check IOPMAssertions across all processes.
  CFDictionaryRef all = NULL;
  if (IOPMCopyAssertionsByProcess(&all) != kIOReturnSuccess) {
    strlcpy(who, "no answer from powerd", size);
    return true;
  }

  const CFIndex n = all ? CFDictionaryGetCount(all) : 0;
  const void **pids = (const void **)calloc((size_t)n + 1, sizeof(*pids));
  const void **lists = (const void **)calloc((size_t)n + 1, sizeof(*lists));
  if (all && pids && lists) {
    CFDictionaryGetKeysAndValues(all, pids, lists);
  }
  for (CFIndex i = 0; pids && lists && i < n; ++i) {
    int pid = 0;
    if (CFGetTypeID(pids[i]) == CFNumberGetTypeID()) {
      CFNumberGetValue((CFNumberRef)pids[i], kCFNumberIntType, &pid);
    }
    if (CFGetTypeID(lists[i]) != CFArrayGetTypeID()) continue;
    CFArrayRef arr = (CFArrayRef)lists[i];
    const CFIndex count = CFArrayGetCount(arr);
    for (CFIndex k = 0; k < count; ++k) {
      CFTypeRef item = CFArrayGetValueAtIndex(arr, k);
      if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
      CFDictionaryRef a = (CFDictionaryRef)item;
      CFStringRef type_cf = (CFStringRef)CFDictionaryGetValue(a, kIOPMAssertionTypeKey);
      CFStringRef name_cf = (CFStringRef)CFDictionaryGetValue(a, kIOPMAssertionNameKey);
      CFNumberRef level_cf = (CFNumberRef)CFDictionaryGetValue(a, kIOPMAssertionLevelKey);
      int level = 0;
      if (level_cf && CFGetTypeID(level_cf) == CFNumberGetTypeID()) {
        CFNumberGetValue(level_cf, kCFNumberIntType, &level);
      }
      if (!type_cf || CFGetTypeID(type_cf) != CFStringGetTypeID() || level == 0) continue;

      char type_str[96] = "";
      char proc_str[64] = "?";
      char name_str[128] = "";
      CFStringGetCString(type_cf, type_str, sizeof(type_str), kCFStringEncodingUTF8);
      if (pid > 0) proc_name(pid, proc_str, sizeof(proc_str));
      if (name_cf && CFGetTypeID(name_cf) == CFStringGetTypeID()) {
        CFStringGetCString(name_cf, name_str, sizeof(name_str), kCFStringEncodingUTF8);
      }
      if (!piano_sleep_assertion_blocks(type_str, level, proc_str, name_str)) continue;
      int whose = pid;
      CFTypeRef other = CFDictionaryGetValue(a, CFSTR("AssertionOnBehalfOfPID"));
      if (other && CFGetTypeID(other) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)other, kCFNumberIntType, &whose);
      weigh_holder(act, proc_str, pid, whose, name_str, limit);
    }
  }
  piano_holders_looked(&gHolders);
  free(pids);
  free(lists);
  if (all) CFRelease(all);
  return act->holds;
#endif
}

#ifndef PIANO_SLEEPD_HOST_TEST
static bool service_is_builtin_usb(io_registry_entry_t entry)
{
  CFTypeRef built_in = IORegistryEntrySearchCFProperty(entry, kIOServicePlane, CFSTR("Built-In"),
                                                       kCFAllocatorDefault, 0);
  bool internal = false;
  if (built_in) {
    if (CFGetTypeID(built_in) == CFBooleanGetTypeID()) {
      internal = CFBooleanGetValue((CFBooleanRef)built_in);
    } else if (CFGetTypeID(built_in) == CFNumberGetTypeID()) {
      int v = 0;
      if (CFNumberGetValue((CFNumberRef)built_in, kCFNumberIntType, &v)) internal = (v != 0);
    }
    CFRelease(built_in);
  }
  return internal;
}
#endif

static bool query_external_usb(void)
{
#ifdef PIANO_SLEEPD_HOST_TEST
  return gFakeExternalUsb;
#else
  io_iterator_t it = IO_OBJECT_NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it) !=
      kIOReturnSuccess) {
    return true;   // no answer: stay awake
  }
  bool found = false;
  io_object_t dev;
  while ((dev = IOIteratorNext(it)) != IO_OBJECT_NULL) {
    if (!service_is_builtin_usb(dev)) {
      found = true;
    }
    IOObjectRelease(dev);
    if (found) break;
  }
  IOObjectRelease(it);
  return found;
#endif
}

// The panel's own power says nothing about a monitor on the USB-C port: NativeGopDisplay publishes none for that head. PianoDp's
// stream generation is non-zero from the first picture until the stream is retired.
static bool query_external_display(void)
{
#ifdef PIANO_SLEEPD_HOST_TEST
  return gFakeExternalDisplay;
#else
  io_service_t dp = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDp"));
  if (!dp) return false;
  CFTypeRef v = IORegistryEntryCreateCFProperty(dp, CFSTR("piano-dp-stream-generation"), kCFAllocatorDefault, 0);
  IOObjectRelease(dp);
  int64_t generation = 0;
  if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &generation);
  if (v) CFRelease(v);
  return generation != 0;
#endif
}

static IOReturn trigger_system_sleep(void)
{
#ifdef PIANO_SLEEPD_HOST_TEST
  ++gFakeSleepCalls;
  return gFakeSleepReturn;
#else
  if (!gPMConnect) {
    gPMConnect = IOPMFindPowerManagement(MACH_PORT_NULL);
  }
  if (!gPMConnect) return kIOReturnNotReady;
  return IOPMSleepSystem(gPMConnect);
#endif
}

// ---- Display power resolution -------------------------------------------------------------------

static bool compute_effective_display_off(void)
{
  if (gGopDisplayPower >= 0) return gGopDisplayPower == 0;
  if (gDpuDisplayPower >= 0) return gDpuDisplayPower == 0;
  if (gWranglerDisplayPower >= 0) return gWranglerDisplayPower == 0;
  return false; // unknown counts as lit
}

#ifndef PIANO_SLEEPD_HOST_TEST
static int read_io_display_power_prop(io_registry_entry_t service)
{
  if (!service) return -1;
  CFTypeRef prop = IORegistryEntryCreateCFProperty(service, CFSTR("piano-display-power"),
                                                   kCFAllocatorDefault, 0);
  if (!prop) return -1;
  int state = -1;
  if (CFGetTypeID(prop) == CFBooleanGetTypeID()) {
    state = CFBooleanGetValue((CFBooleanRef)prop) ? 1 : 0;
  } else if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
    int num = 1;
    if (CFNumberGetValue((CFNumberRef)prop, kCFNumberIntType, &num)) state = (num != 0) ? 1 : 0;
  }
  CFRelease(prop);
  return state;
}

static int read_wrangler_power_prop(io_registry_entry_t service)
{
  if (!service) return -1;
  CFTypeRef pm = IORegistryEntryCreateCFProperty(service, CFSTR("IOPowerManagement"),
                                                 kCFAllocatorDefault, 0);
  if (!pm) return -1;
  int state = -1;
  if (CFGetTypeID(pm) == CFDictionaryGetTypeID()) {
    CFTypeRef cur = CFDictionaryGetValue((CFDictionaryRef)pm, CFSTR("CurrentPowerState"));
    int pstate = 4;
    if (cur && CFGetTypeID(cur) == CFNumberGetTypeID() &&
        CFNumberGetValue((CFNumberRef)cur, kCFNumberIntType, &pstate)) {
      // IODisplayWrangler states: 0..3 asleep/dimmed-off, 4 active/lit.
      state = (pstate >= 4) ? 1 : 0;
    }
  }
  CFRelease(pm);
  return state;
}
#endif

// ---- Timer & state machine (runs serialized on gQueue) ------------------------------------------

static void cancel_sleep_timer(void)
{
  if (gTimer) {
    dispatch_source_cancel(gTimer);
    gTimer = NULL;
  }
  gTimerArmed = false;
  gTimerScheduledSec = 0;
}

static void on_timer_fired(void);

static void arm_sleep_timer(uint32_t seconds)
{
  cancel_sleep_timer();
  gTimerArmed = true;
  gTimerScheduledSec = seconds;
#ifndef PIANO_SLEEPD_HOST_TEST
  dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQueue);
  if (!t) {
    gTimerArmed = false;
    gTimerScheduledSec = 0;
    return;
  }
  const uint64_t ns = (uint64_t)seconds * NSEC_PER_SEC;
  dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns),
                            DISPATCH_TIME_FOREVER, NSEC_PER_SEC);
  dispatch_source_set_event_handler(t, ^{
    on_timer_fired();
  });
  gTimer = t;
  dispatch_resume(t);
#endif
}

// Nobody's minutes run while the screen is lit or a charger feeds the tablet, but a program that lets go then has let go, and gets new
// minutes for its next job. Looked at once a minute, and only as long as a program is still listed.
static void look_who_let_go(void);

static void arm_lit_look(bool on)
{
  if (gLitLook) {
    dispatch_source_cancel(gLitLook);
    gLitLook = NULL;
  }
  gLitLookArmed = on && piano_holders_any(&gHolders);
#ifndef PIANO_SLEEPD_HOST_TEST
  if (!gLitLookArmed) return;
  dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQueue);
  if (!t) return;
  dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, (int64_t)PIANO_HOLDER_LIT_LOOK_SEC * (int64_t)NSEC_PER_SEC),
                            DISPATCH_TIME_FOREVER, 10 * NSEC_PER_SEC);
  dispatch_source_set_event_handler(t, ^{
    look_who_let_go();
  });
  gLitLook = t;
  dispatch_resume(t);
#endif
}

static void look_who_let_go(void)
{
  struct activity act;
  (void)query_blocking_activity(&act, 0);
  arm_lit_look(true);
}

// The minutes of SleepHolders.h run with the screen dark and no charger in.
static void note_dark_on_battery(bool dark)
{
  if (!dark) {
    gDarkSince = -1;
  } else if (gDarkSince < 0) {
    gDarkSince = up_seconds();
  }
  if (dark ? gLitLookArmed : !gLitLookArmed) arm_lit_look(!dark);
}

static void refresh_display_properties_from_iokit(void)
{
#ifndef PIANO_SLEEPD_HOST_TEST
  if (gGopService) gGopDisplayPower = read_io_display_power_prop(gGopService);
  if (gDpuService) gDpuDisplayPower = read_io_display_power_prop(gDpuService);
  if (gWranglerService) gWranglerDisplayPower = read_wrangler_power_prop(gWranglerService);
#endif
  gDisplayOff = compute_effective_display_off();
}

static void evaluate_state_change(const char *reason, bool force_reset_grace)
{
  gDisplayOff = compute_effective_display_off();
  struct piano_sleep_facts facts = {
    .enabled = gEnabled,
    .display_off = gDisplayOff,
    .allow_ac = gAllowAC,
    .on_battery = query_on_battery(),
    .has_blocking_activity = false,
    .has_external_usb = false,
    .dry_run = gDryRun,
  };

  note_dark_on_battery(facts.display_off && facts.on_battery);

  if (force_reset_grace && gTimerArmed) {
    cancel_sleep_timer();
  }

  const enum piano_sleep_action act = piano_sleep_on_state_change(&facts, gTimerArmed);
  switch (act) {
    case PIANO_SLEEP_DISARM:
      if (gTimerArmed) {
        cancel_sleep_timer();
        say("disarmed", !gEnabled ? "AutoDeepSleepOnDisplayOff=off" : "display is on");
      }
      break;
    case PIANO_SLEEP_HOLD_AC:
      if (gTimerArmed) cancel_sleep_timer();
      say("stays awake", "external power");
      break;
    case PIANO_SLEEP_ARM_GRACE:
      if (!gTimerArmed) {
        char detail[96];
        snprintf(detail, sizeof(detail), "%s (grace %us)", reason ? reason : "display off", gGraceSec);
        say("armed", detail);
        arm_sleep_timer(gGraceSec);
      }
      break;
    default:
      break;
  }
}

static void on_timer_fired(void)
{
  cancel_sleep_timer();
  // Re-sample live display power immediately so a last-moment wake aborts sleep cleanly.
  refresh_display_properties_from_iokit();

  struct activity act_found = {0};
  const bool on_batt = query_on_battery();
  note_dark_on_battery(gDisplayOff && on_batt);
  const bool has_usb = (gEnabled && gDisplayOff && (gAllowAC || on_batt)) ? query_external_usb() : false;
  const bool has_display = (gEnabled && gDisplayOff && (gAllowAC || on_batt)) ? query_external_display() : false;
  const bool is_busy = (gEnabled && gDisplayOff && (gAllowAC || on_batt) && !has_usb && !has_display)
                           ? query_blocking_activity(&act_found, on_batt ? PIANO_HOLDER_MINUTES * 60.0 : 0)
                           : false;

  struct piano_sleep_facts facts = {
    .enabled = gEnabled,
    .display_off = gDisplayOff,
    .allow_ac = gAllowAC,
    .on_battery = on_batt,
    .has_blocking_activity = is_busy,
    .has_external_usb = has_usb,
    .has_external_display = has_display,
    .dry_run = gDryRun,
  };

  const enum piano_sleep_action act = piano_sleep_on_timer_fire(&facts);
  switch (act) {
    case PIANO_SLEEP_DISARM:
      say("disarmed", !gEnabled ? "AutoDeepSleepOnDisplayOff=off" : "display woke before sleep");
      return;
    case PIANO_SLEEP_HOLD_AC:
      say("stays awake", "external power");
      return;
    case PIANO_SLEEP_ARM_GRACE:
      arm_sleep_timer(gGraceSec);
      return;
    case PIANO_SLEEP_RETRY_BUSY:
      say("stays awake", has_usb ? "an external USB device is connected"
                            : has_display ? "an external display is in use" : act_found.who);
      arm_sleep_timer(gRetrySec);
      return;
    case PIANO_SLEEP_WOULD_SLEEP:
      say("would sleep", act_found.tired[0] ? act_found.tired : "dry run");
      arm_sleep_timer(gRetrySec);
      return;
    case PIANO_SLEEP_NOW: {
      // Final race guard right before IOPMSleepSystem.
      refresh_display_properties_from_iokit();
      if (!gDisplayOff || !gEnabled) {
        say("disarmed", "display woke right before IOPMSleepSystem");
        return;
      }
      if (!gAllowAC && !query_on_battery()) {   // the process and assertion scans took time: the charger may be in by now
        say("stays awake", "external power");
        return;
      }
      if (act_found.tired[0]) say("has had its ten minutes", act_found.tired);
      say("sleep", "entering IOPMSleepSystem");
      const IOReturn rc = trigger_system_sleep();
      if (rc != kIOReturnSuccess) {
        char err[64];
        snprintf(err, sizeof(err), "IOPMSleepSystem returned 0x%x", (unsigned)rc);
        say("refused", err);
        arm_sleep_timer(gRetrySec);
      }
      return;
    }
  }
}

// ---- Preference vnode + notify watchers ---------------------------------------------------------

static void reload_preferences(const char *why)
{
  bool next_enabled = true;
  uint32_t next_grace = gGraceSec;
  uint32_t next_retry = gRetrySec;
  load_prefs_from_plist(gPlistPath, &next_enabled, &next_grace, &next_retry);
  const bool changed_en = (next_enabled != gEnabled);
  const bool changed_gr = (next_grace != gGraceSec);
  gEnabled = next_enabled;
  gGraceSec = next_grace;
  gRetrySec = next_retry;
  if (changed_en) {
    say(gEnabled ? "enabled" : "disabled", why);
  }
  evaluate_state_change(why, changed_en || changed_gr);
}

#ifndef PIANO_SLEEPD_HOST_TEST
static void watch_plist_vnode(void)
{
  if (gPlistVnode) {
    dispatch_source_cancel(gPlistVnode);
    gPlistVnode = NULL;
  }
  const int fd = open(gPlistPath, O_EVTONLY);
  if (fd < 0) return;
  dispatch_source_t src = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd,
      DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME |
          DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_REVOKE,
      gQueue);
  if (!src) {
    close(fd);
    return;
  }
  dispatch_source_set_event_handler(src, ^{
    const unsigned long flags = dispatch_source_get_data(src);
    if (flags & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE)) {
      watch_plist_vnode();
    }
    reload_preferences("plist updated");
  });
  dispatch_source_set_cancel_handler(src, ^{
    close(fd);
  });
  gPlistVnode = src;
  dispatch_resume(src);
}
#endif

// ---- IOKit interest & matching callbacks --------------------------------------------------------

#ifndef PIANO_SLEEPD_HOST_TEST

static bool gop_has_messages_marker(io_registry_entry_t svc)
{
  CFTypeRef m = IORegistryEntryCreateCFProperty(svc, CFSTR("piano-display-power-messages"),
                                                kCFAllocatorDefault, 0);
  const bool ok = m && CFGetTypeID(m) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)m);
  if (m) CFRelease(m);
  return ok;
}

static bool gop_is_external(io_registry_entry_t svc)
{
  CFTypeRef r = IORegistryEntryCreateCFProperty(svc, CFSTR("NativeGopDisplayRole"),
                                                kCFAllocatorDefault, 0);
  bool ext = false;
  if (r && CFGetTypeID(r) == CFStringGetTypeID()) {
    char role[64] = "";
    if (CFStringGetCString((CFStringRef)r, role, sizeof(role), kCFStringEncodingUTF8)) {
      ext = piano_sleep_is_external_gop_role(role);
    }
  }
  if (r) CFRelease(r);
  return ext;
}

static void gop_interest_cb(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)arg;   // the property name's address in the kernel: not readable here
  if (type != kIOMessageServicePropertyChange || service != gGopService) return;
  const int prev = gGopDisplayPower;
  gGopDisplayPower = read_io_display_power_prop(service);
  if (gGopDisplayPower != prev) {
    evaluate_state_change(gGopDisplayPower == 0 ? "NativeGopDisplay off" : "NativeGopDisplay on", true);
  }
}

static void gop_matched_cb(void *refcon, io_iterator_t it)
{
  (void)refcon;
  io_service_t svc;
  while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
    if (gop_is_external(svc)) {
      IOObjectRelease(svc);
      continue;
    }
    const bool marked = gop_has_messages_marker(svc);
    if (gGopService && (gGopMarked || !marked)) {
      IOObjectRelease(svc);
      continue;
    }
    if (gGopInterest) {
      IOObjectRelease(gGopInterest);
      gGopInterest = IO_OBJECT_NULL;
    }
    if (gGopService) {
      IOObjectRelease(gGopService);
    }
    gGopService = svc;
    gGopMarked = marked;
    IOServiceAddInterestNotification(gNotifyPort, svc, kIOGeneralInterest, gop_interest_cb, NULL,
                                     &gGopInterest);
    gGopDisplayPower = read_io_display_power_prop(svc);
    evaluate_state_change("NativeGopDisplay matched", false);
  }
}

static void dpu_interest_cb(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)arg;
  if (type != kIOMessageServicePropertyChange || service != gDpuService) return;
  const int next = read_io_display_power_prop(service);
  if (next >= 0 && next != gDpuDisplayPower) {
    gDpuDisplayPower = next;
    evaluate_state_change(next == 0 ? "PianoDpu off" : "PianoDpu on", true);
  }
}

static void dpu_matched_cb(void *refcon, io_iterator_t it)
{
  (void)refcon;
  io_service_t svc;
  while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
    if (gDpuService) {
      IOObjectRelease(svc);
      continue;
    }
    gDpuService = svc;
    IOServiceAddInterestNotification(gNotifyPort, svc, kIOGeneralInterest, dpu_interest_cb, NULL,
                                     &gDpuInterest);
    gDpuDisplayPower = read_io_display_power_prop(svc);
    evaluate_state_change("PianoDpu matched", false);
  }
}

static void wrangler_interest_cb(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)arg;
  if (service != gWranglerService) return;
  int next = gWranglerDisplayPower;
  if (type == kIOMessageDeviceWillPowerOff) {
    next = 0;
  } else if (type == kIOMessageDeviceHasPoweredOn) {
    next = 1;
  } else if (type == kIOMessageServicePropertyChange) {
    const int sampled = read_wrangler_power_prop(service);
    if (sampled >= 0) next = sampled;
  } else {
    return;
  }
  if (next != gWranglerDisplayPower) {
    gWranglerDisplayPower = next;
    evaluate_state_change(next == 0 ? "IODisplayWrangler off" : "IODisplayWrangler on", true);
  }
}

static void wrangler_matched_cb(void *refcon, io_iterator_t it)
{
  (void)refcon;
  io_service_t svc;
  while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
    if (gWranglerService) {
      IOObjectRelease(svc);
      continue;
    }
    gWranglerService = svc;
    IOServiceAddInterestNotification(gNotifyPort, svc, kIOGeneralInterest, wrangler_interest_cb,
                                     NULL, &gWranglerInterest);
    gWranglerDisplayPower = read_wrangler_power_prop(svc);
    evaluate_state_change("IODisplayWrangler matched", false);
  }
}

static void usb_terminated_cb(void *refcon, io_iterator_t it)
{
  (void)refcon;
  bool any = false;
  io_object_t dev;
  while ((dev = IOIteratorNext(it)) != IO_OBJECT_NULL) {
    any = true;
    IOObjectRelease(dev);
  }
  if (any && gDisplayOff && gEnabled) {
    // Arms the grace timer when none runs; a running retry timer keeps its time (30 s at most).
    evaluate_state_change("USB device removed", false);
  }
}

static void system_power_cb(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)service;
  switch (type) {
    case kIOMessageCanSystemSleep:
      IOAllowPowerChange(gRootPowerConnect, (long)arg);
      break;
    case kIOMessageSystemWillSleep:
      cancel_sleep_timer();
      IOAllowPowerChange(gRootPowerConnect, (long)arg);
      break;
    case kIOMessageSystemWillNotSleep:   // refused after all: without a new timer the screen-off tablet would stay awake for good
      evaluate_state_change("system sleep refused", false);
      break;
    case kIOMessageSystemHasPoweredOn:
      say("awake again", "");
      refresh_display_properties_from_iokit();
      evaluate_state_change("system woke with display off", true);
      break;
    default:
      break;
  }
}

static int cmd_check(void)
{
  bool enabled = true;
  uint32_t grace = gCliGraceSec, retry = gCliRetrySec;
  load_prefs_from_plist(gPlistPath, &enabled, &grace, &retry);

  io_iterator_t it = IO_OBJECT_NULL;
  if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("NativeGopDisplay"), &it) ==
      kIOReturnSuccess) {
    io_service_t svc;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
      if (!gop_is_external(svc)) {
        const bool m = gop_has_messages_marker(svc);
        if (gGopDisplayPower < 0 || m) {
          gGopDisplayPower = read_io_display_power_prop(svc);
        }
      }
      IOObjectRelease(svc);
    }
    IOObjectRelease(it);
  }
  io_service_t dpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoDpu"));
  if (dpu) {
    gDpuDisplayPower = read_io_display_power_prop(dpu);
    IOObjectRelease(dpu);
  }
  io_service_t wr = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IODisplayWrangler"));
  if (wr) {
    gWranglerDisplayPower = read_wrangler_power_prop(wr);
    IOObjectRelease(wr);
  }
  const bool off = compute_effective_display_off();
  struct activity busy;
  const bool active = query_blocking_activity(&busy, 0);
  const bool usb = query_external_usb();
  const bool monitor = query_external_display();
  const bool batt = query_on_battery();

  printf("AutoDeepSleepOnDisplayOff=%s\n", enabled ? "on" : "off");
  printf("grace_seconds=%u\nretry_seconds=%u\n", grace, retry);
  printf("display_power=%s (gop=%d dpu=%d wrangler=%d)\n", off ? "off" : "on",
         gGopDisplayPower, gDpuDisplayPower, gWranglerDisplayPower);
  printf("on_battery=%s\n", batt ? "yes" : "no");
  printf("external_usb=%s\n", usb ? "yes" : "no");
  printf("external_display=%s\n", monitor ? "yes" : "no");
  printf("blocking_activity=%s\n", active ? busy.who : "none");
  return 0;
}

#endif // !PIANO_SLEEPD_HOST_TEST

// ---- Host test hooks (excluded from installed binary) -------------------------------------------

#ifdef PIANO_SLEEPD_HOST_TEST
void sleepd_test_reset(const char *plist_path, uint32_t grace_sec, uint32_t retry_sec, bool allow_ac, bool dry_run)
{
  cancel_sleep_timer();
  gPlistPath = plist_path;
  gCliGraceSec = piano_sleep_clamp_grace((int)grace_sec);
  gCliRetrySec = piano_sleep_clamp_retry((int)retry_sec);
  gGraceOverriddenByCli = false;
  gRetryOverriddenByCli = false;
  gGraceSec = gCliGraceSec;
  gRetrySec = gCliRetrySec;
  gAllowAC = allow_ac;
  gDryRun = dry_run;
  gGopDisplayPower = 1;
  gDpuDisplayPower = -1;
  gWranglerDisplayPower = 1;
  gDisplayOff = false;
  gFakeOnBattery = true;
  gFakeBusy = false;
  gFakeBusyReason[0] = '\0';
  gFakeUp = 1000;
  memset(gFakeHolders, 0, sizeof(gFakeHolders));
  memset(&gHolders, 0, sizeof(gHolders));
  gDarkSince = -1;
  gLitLookArmed = false;
  gFakeExternalUsb = false;
  gFakeExternalDisplay = false;
  gFakeSleepReturn = kIOReturnSuccess;
  gFakeSleepCalls = 0;
  reload_preferences("test init");
}

void sleepd_test_set_display(int gop_power, int dpu_power, int wrangler_power)
{
  gGopDisplayPower = gop_power;
  gDpuDisplayPower = dpu_power;
  gWranglerDisplayPower = wrangler_power;
  evaluate_state_change("test display change", true);
}

void sleepd_test_set_power(bool on_battery)
{
  gFakeOnBattery = on_battery;
  evaluate_state_change("test power source change", false);
}

void sleepd_test_set_busy(bool busy, const char *reason)
{
  gFakeBusy = busy;
  strlcpy(gFakeBusyReason, reason ? reason : "", sizeof(gFakeBusyReason));
}

void sleepd_test_set_holder(int slot, int pid, const char *proc)
{
  gFakeHolders[slot].pid = pid;
  gFakeHolders[slot].proc = proc;
}

void sleepd_test_advance(double seconds)
{
  gFakeUp += seconds;
}

bool sleepd_test_lit_look(void)   // is a look due while lit? It happens here.
{
  if (!gLitLookArmed) return false;
  look_who_let_go();
  return true;
}

void sleepd_test_set_usb(bool attached)
{
  const bool was = gFakeExternalUsb;
  gFakeExternalUsb = attached;
  if (was && !attached) {
    evaluate_state_change("test usb detached", false);
  }
}

void sleepd_test_set_external_display(bool lit)
{
  gFakeExternalDisplay = lit;
}

bool sleepd_test_process_is_update(int pid, char *who, size_t size)
{
  return process_is_update(pid, who, size);
}

int sleepd_test_scanned(void)
{
  return gFakeScanned;
}

bool sleepd_test_update_running(char *who, size_t size)
{
  return update_running(who, size);
}

void sleepd_test_reload_prefs(void)
{
  reload_preferences("test prefs reload");
}

void sleepd_test_fire_timer(void)
{
  if (gTimerArmed) {
    on_timer_fired();
  }
}

void sleepd_test_dark_wake(void)
{
  evaluate_state_change("test dark wake", true);
}

bool sleepd_test_timer_armed(uint32_t *out_sec)
{
  if (out_sec) *out_sec = gTimerScheduledSec;
  return gTimerArmed;
}

unsigned sleepd_test_sleep_calls(void)
{
  return gFakeSleepCalls;
}

bool sleepd_test_is_enabled(void)
{
  return gEnabled;
}
#else

int main(int argc, char **argv)
{
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--check") == 0) {
      return cmd_check();
    }
  }

  int c;
  while ((c = getopt(argc, argv, "g:r:an")) != -1) {
    if (c == 'g') {
      gCliGraceSec = piano_sleep_clamp_grace(atoi(optarg));
      gGraceOverriddenByCli = true;
    } else if (c == 'r') {
      gCliRetrySec = piano_sleep_clamp_retry(atoi(optarg));
      gRetryOverriddenByCli = true;
    } else if (c == 'a') {
      gAllowAC = true;
    } else if (c == 'n') {
      gDryRun = true;
    } else {
      fprintf(stderr, "usage: piano-sleepd [-g grace_sec] [-r retry_sec] [-a] [-n] [--check]\n");
      return 2;
    }
  }

  gPMConnect = IOPMFindPowerManagement(MACH_PORT_NULL);
  if (!gPMConnect) {
    fprintf(stderr, "piano-sleepd: IOPMFindPowerManagement unavailable\n");
    return 1;
  }

  gQueue = dispatch_queue_create("com.unixnu.piano-sleepd", DISPATCH_QUEUE_SERIAL);
  signal(SIGTERM, SIG_IGN);
  dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, gQueue);
  if (term) {
    dispatch_source_set_event_handler(term, ^{
      cancel_sleep_timer();
      say("stopped", "SIGTERM");
      exit(0);
    });
    dispatch_resume(term);
  }

  dispatch_async(gQueue, ^{
    load_prefs_from_plist(gPlistPath, &gEnabled, &gGraceSec, &gRetrySec);
    watch_plist_vnode();

    int prefs_tok = NOTIFY_TOKEN_INVALID;
    notify_register_dispatch(PIANO_SLEEPD_NOTIFY_POWER_SETTINGS, &prefs_tok, gQueue, ^(int tok) {
      (void)tok;
      watch_plist_vnode();
      reload_preferences("power-settings notification");
    });
    int sleep_tok = NOTIFY_TOKEN_INVALID;
    notify_register_dispatch(PIANO_SLEEPD_NOTIFY_PREFS, &sleep_tok, gQueue, ^(int tok) {
      (void)tok;
      watch_plist_vnode();
      reload_preferences("sleepd prefs notification");
    });
    int ps_tok = NOTIFY_TOKEN_INVALID;
    notify_register_dispatch(kIOPSNotifyPowerSource, &ps_tok, gQueue, ^(int tok) {
      (void)tok;
      evaluate_state_change("power source changed", false);
    });

    gNotifyPort = IONotificationPortCreate(kIOMainPortDefault);
    if (gNotifyPort) {
      IONotificationPortSetDispatchQueue(gNotifyPort, gQueue);

      io_iterator_t gop_it = IO_OBJECT_NULL;
      if (IOServiceAddMatchingNotification(gNotifyPort, kIOPublishNotification,
                                           IOServiceMatching("NativeGopDisplay"),
                                           gop_matched_cb, NULL, &gop_it) == KERN_SUCCESS) {
        gop_matched_cb(NULL, gop_it);
      }

      io_iterator_t dpu_it = IO_OBJECT_NULL;
      if (IOServiceAddMatchingNotification(gNotifyPort, kIOPublishNotification,
                                           IOServiceMatching("PianoDpu"),
                                           dpu_matched_cb, NULL, &dpu_it) == KERN_SUCCESS) {
        dpu_matched_cb(NULL, dpu_it);
      }

      io_iterator_t wr_it = IO_OBJECT_NULL;
      if (IOServiceAddMatchingNotification(gNotifyPort, kIOPublishNotification,
                                           IOServiceMatching("IODisplayWrangler"),
                                           wrangler_matched_cb, NULL, &wr_it) == KERN_SUCCESS) {
        wrangler_matched_cb(NULL, wr_it);
      }

      io_iterator_t usb_term_it = IO_OBJECT_NULL;
      if (IOServiceAddMatchingNotification(gNotifyPort, kIOTerminatedNotification,
                                           IOServiceMatching("IOUSBHostDevice"),
                                           usb_terminated_cb, NULL, &usb_term_it) == KERN_SUCCESS) {
        usb_terminated_cb(NULL, usb_term_it);
      }
    }

    gRootPowerConnect = IORegisterForSystemPower(NULL, &gRootPowerPort, system_power_cb,
                                                 &gRootPowerNotifier);
    if (gRootPowerConnect && gRootPowerPort) {
      IONotificationPortSetDispatchQueue(gRootPowerPort, gQueue);
    }

    char start_detail[96];
    snprintf(start_detail, sizeof(start_detail), "enabled=%s grace=%us retry=%us%s",
             gEnabled ? "on" : "off", gGraceSec, gRetrySec, gDryRun ? " dry-run" : "");
    say("started", start_detail);
    evaluate_state_change("startup", false);
  });

  dispatch_main();
}
#endif
