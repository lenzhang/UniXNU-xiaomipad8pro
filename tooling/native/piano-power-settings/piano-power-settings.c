// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-power-settings: the owner's two choices about the cover and the power button (docs/policy.md section 13), and automatic
// brightness (docs/drivers/backlight.md).
//   cover close on battery   sleep | displayOff      LidCloseOnBattery    -> machdep.piano_policy_lid_sleep_batt  (1 sleep, 0 display off)
//   power button short press displayOff | sleep      PowerKeyShortPress   -> machdep.piano_policy_powerkey_action (1 display off, 0 sleep)
//   automatic brightness     on | off                AutomaticBrightness  -> PianoBacklight piano-backlight-auto (1 on, 0 manual), written
//                                                                            only when piano-backlight-auto-requested differs (so "on",
//                                                                            the driver's own default, writes nothing); "off" is brought
//                                                                            back after every boot (the driver keeps it for the boot)
//   charge limit             on | off                ChargeLimit          -> PianoPower's 6-key setProperties transaction (enabled,
//                                                                            stop 80, resume 75, mode preserved or 1, inhibit 0, the
//                                                                            revision read before), issued only when the published
//                                                                            PianoCharge state differs: on = the 80 % hold, the adapter
//                                                                            powering the system (resume at 75); off = charge to 100 %
//                                                                            (the default; a boot default never costs a transaction)
//   the Dynamic Island       on | off                DynamicIsland        -> "piano-update island on|off": a word of the boot menu, which
//                                                                            the next start reads (docs/island.md). The plist takes the
//                                                                            choice once the menu has it; at a start of the daemon that
//                                                                            does not follow the plist the menu is written again
// A root task of Piano's system service (com.unixnu.piano-power-settings in tooling/userland/startup-jobs/tasks.h: started at boot,
// always restarted). launchd gives the Mach service com.unixnu.piano.power-settings to the service itself, which passes the requests on
// (tooling/userland/startup-jobs/relay.h):
//   1. reads /Library/Preferences/com.unixnu.piano.plist at start and whenever it changes (a vnode watch; a slow retry while the file or
//      the kernel's sysctls are absent, or PianoBacklight while the brightness choice is off), and writes the two sysctls PianoPolicy
//      owns and PianoBacklight's automatic mode (only when they differ). A choice the plist does not hold is
//      not imposed: the cover sysctls and the brightness mode stay as the boot arguments, the driver or a tool left them (their own
//      defaults are ours: battery sleep, power display off, automatic); only the power key's default (display off) is written. A bad
//      value counts as no choice, logged. A choice taken out while the daemon runs gets its default back.
//   2. serves the Mach service: "get" and "set" (key, value), from a peer whose euid is root or a member of admin. The plist is written
//      here, atomically, the one key that was set (the UI never writes it, never touches a sysctl). "bootflag" reads the OS switch's byte (machdep.piano_bootflag is
//      root-only both ways, so the pane and PianoMonitor read it here); "bootflag-set" <request> writes it: the request number is checked
//      against the whitelist first (1..8 and 11 valid, 9/10 reserved for the Windows tile, anything else refused) and only then written as root by
//      sysctlbyname; the PianoDwc3 kext refuses every write unless piano-bootflag-write=1 (EPERM), and the daemon maps that and the other
//      errno/kext refusals to a ps_bootflag_status for the client. "restart" then runs shutdown -r now as root (a user's shutdown fails).
//   3. serves the power key's display-off request: PianoPolicy bumps the property piano-policy-display-sleep-requests on its service and
//      sends kIOMessageServicePropertyChange; on a counter above the last handled one this runs /usr/bin/pmset displaysleepnow (the root
//      daemon of piano-policy-agent does the same for the cover) and writes machdep.piano_policy_display_sleep_served. If the display
//      stays on, PianoPolicy sleeps the system itself 2 s after the request (a dead daemon never leaves the key doing nothing).
//   The daemon writes no macOS user setting. In particular it leaves the Lock Screen setting alone ("require password after sleep or
//   screen saver begins": com.apple.screensaver askForPassword and askForPasswordDelay): until 2026-12-09 it turned the password
//   requirement on for the console user at every start, apply, login and key press, which wrote the owner's own choice (for example
//   "after 5 minutes") back over at the next boot (defaults audit row A35). Whether the display's sleep locks the session is the
//   owner's setting in System Settings > Lock Screen, and the settings pane says so and opens it.
// Stock calls only: CoreFoundation, IOKit, XPC, sysctlbyname, posix_spawn of pmset (and, as root, launchctl for the same pmset in the
// console user's session). Idle cost: no timer unless something is missing.
//
//   piano-power-settings --run            the daemon (its job's arguments)
//   piano-power-settings --check          read only: the plist, the effective settings, the kernel's values, the counters
//   piano-power-settings --get            the settings, one KEY=VALUE per line
//   piano-power-settings --set KEY VALUE  (root) write the plist and apply it now; the daemon notices the plist as well
// Log: log show --last 1h --predicate 'process == "piano-power-settings"'
#include "PowerSettingsModel.h"
#include "PowerSettingsPlist.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <grp.h>
#include <membership.h>
#include <notify.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <string.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <syslog.h>
#include <xpc/xpc.h>

extern char **environ;

static const char *gPlist = PS_PLIST_PATH;
static const char *gService = PS_SERVICE;
static const char *gPmset = "/usr/bin/pmset";
static gid_t gAdminGid = PS_ADMIN_GID;
static unsigned gRetryMs = 60000;       // while the plist or a sysctl is missing
static const char *gSysctlDir;          // host tests: files in place of sysctls
static const char *gRequestsFile;       // host tests: the request counter in place of the registry property
static const char *gConsoleUidFile;     // host tests: the console user's uid in a file (0 = nobody)
static const char *gBacklightFile;      // host tests: PianoBacklight's piano-backlight-auto-requested in a file (absent = no driver)
static int gBacklightPending;           // the brightness choice is off and PianoBacklight (with automatic mode) is not there yet
static const char *gChargeFile;         // host tests: PianoPower's PianoCharge state in a file (absent = no service)
static int gChargePending;              // the charge-limit choice is not applied yet (PianoPower absent, or a failed transaction)
static const char *gUpdate = "/usr/local/bin/piano-update";
static const char *gIslandFile;         // host tests: whether this boot has the Dynamic Island, in a file (absent = cannot be told)
static int gCli;                        // the command line modes print to stdout, the daemon logs
#ifdef PIANO_PS_HOST_TEST
static const char *gLogFile;
#endif

static dispatch_queue_t gQ;
static struct ps_settings gSettings;    // as last applied
static int gHaveSettings, gKernelOk;
static unsigned gOwned;                 // one bit a key: this run applied a choice of the plist (a choice taken out again gets its default)
static uint32_t gHandled;               // display-off requests handled (the counter's last value acted on)
static int gBaselined;
static dispatch_source_t gWatch, gRetry;
static unsigned gGeneration;

#ifdef PIANO_PS_HOST_TEST
// The host tests (tests/run-power-settings-host.sh) only, never in the installed binary: scratch plist and sysctl files, a pmset
// stand-in, an own Mach service name, a short retry, another "admin" group, and SIGUSR1 for the request counter.
static void host_config(void)
{
  const char *v;
  if ((v = getenv("PIANO_PS_PLIST"))) gPlist = v;
  gLogFile = getenv("PIANO_PS_LOGFILE");
  if ((v = getenv("PIANO_PS_SERVICE"))) gService = v;
  if ((v = getenv("PIANO_PS_PMSET"))) gPmset = v;
  if ((v = getenv("PIANO_PS_SYSCTL_DIR"))) gSysctlDir = v;
  if ((v = getenv("PIANO_PS_REQUESTS_FILE"))) gRequestsFile = v;
  if ((v = getenv("PIANO_PS_CONSOLE_UID_FILE"))) gConsoleUidFile = v;
  if ((v = getenv("PIANO_PS_BACKLIGHT_FILE"))) gBacklightFile = v;
  if ((v = getenv("PIANO_PS_CHARGE_FILE"))) gChargeFile = v;
  if ((v = getenv("PIANO_PS_UPDATE"))) gUpdate = v;
  if ((v = getenv("PIANO_PS_ISLAND_FILE"))) gIslandFile = v;
  if ((v = getenv("PIANO_PS_ADMIN_GID"))) gAdminGid = (gid_t)atoi(v);
  if ((v = getenv("PIANO_PS_RETRY_MS")) && atoi(v) > 0) gRetryMs = (unsigned)atoi(v);
}
#endif

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
  char line[600];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (gCli) printf("%s\n", line);
  else syslog(LOG_NOTICE, "%s", line);
#ifdef PIANO_PS_HOST_TEST
  if (gLogFile) {   // the host tests read the daemon's lines from a file
    FILE *f = fopen(gLogFile, "a");
    if (f) {
      fprintf(f, "%s\n", line);
      fclose(f);
    }
  }
#endif
}

// ------------------------------------------------------------------------------------------------------------------- sysctls
// 0, or an errno. In a host test a sysctl is a file DIR/NAME holding a number.
static int sysctl_get(const char *name, int *value)
{
  if (gSysctlDir) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", gSysctlDir, name);
    FILE *f = fopen(p, "r");
    if (!f) return ENOENT;
    int ok = fscanf(f, "%d", value) == 1;
    fclose(f);
    return ok ? 0 : EINVAL;
  }
  size_t len = sizeof *value;
  return sysctlbyname(name, value, &len, NULL, 0) ? errno : 0;
}
static int sysctl_set(const char *name, int value)
{
  if (gSysctlDir) {
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", gSysctlDir, name);
    if (access(p, F_OK)) return ENOENT;
    FILE *f = fopen(p, "w");
    if (!f) return errno;
    fprintf(f, "%d\n", value);
    return fclose(f) ? errno : 0;
  }
  return sysctlbyname(name, NULL, NULL, &value, sizeof value) ? errno : 0;
}
static int sysctl_text(const char *name, char *out, size_t size)
{
  out[0] = 0;
  if (gSysctlDir) return ENOENT;
  size_t len = size - 1;
  if (sysctlbyname(name, out, &len, NULL, 0)) return errno;
  out[len < size ? len : size - 1] = 0;
  return 0;
}

// ------------------------------------------------------------------------------------------------------------ the OS switch's boot flag
// machdep.piano_bootflag (firmware/selector/bootflag.h): root-only to read AND write (the PianoDwc3 kext gates both with
// kauth_cred_issuser), so the pane and the menu read it through this daemon. The kext refuses every write unless the boot argument
// piano-bootflag-write=1 is set (EPERM), and refuses a byte another writer owns (also EPERM). The daemon is root, so it reads the byte,
// decides whether it is ours (skip the write if it is not), and writes the whitelisted request.
static int bootflag_read(int *byte)
{
  *byte = -1;
  return sysctl_get(PS_BF_SYSCTL, byte);   // 0 or an errno (ENOENT: PianoDwc3 absent or older)
}

// The piano-bootflag-write boot argument as the kext holds it (host tests only: the file DIR/piano-bootflag-write; absent = writes refused).
#ifdef PIANO_PS_HOST_TEST
static int bootflag_write_allowed(void)
{
  int v = 0;
  return sysctl_get("piano-bootflag-write", &v) == 0 && v == 1;
}
#endif

// Writes a whitelisted request (the caller already checked 1..8, 11) and maps the outcome to a ps_bootflag_status. The byte is read first: if
// it is not ours the write is skipped (FOREIGN), so the EPERM that comes back after a byte that is ours is only the piano-bootflag-write=0
// refusal. Host tests emulate the kext's piano-bootflag-write gate with the file DIR/piano-bootflag-write.
static enum ps_bootflag_status bootflag_write(int req)
{
  int byte = -1;
  if (bootflag_read(&byte)) return PS_BF_READ_FAILED;
  int once, def;
  if (ps_bootflag_decode(byte, &once, &def) != 0) return PS_BF_FOREIGN;
#ifdef PIANO_PS_HOST_TEST
  if (!bootflag_write_allowed()) return PS_BF_WRITE_REFUSED;
#endif
  const int err = sysctl_set(PS_BF_SYSCTL, req);
  if (err == 0) return PS_BF_OK;
  if (err == EPERM) return PS_BF_WRITE_REFUSED;
  return PS_BF_WRITE_FAILED;
}

// ------------------------------------------------------------------------------------------------------------- PianoBacklight
// piano-backlight-auto-requested: 1, 0, or -1 (no PianoBacklight, or one without automatic mode).
static int backlight_requested(void)
{
  if (gBacklightFile) {
    FILE *f = fopen(gBacklightFile, "r");
    if (!f) return -1;
    int v = -1;
    const int ok = fscanf(f, "%d", &v) == 1;
    fclose(f);
    return ok ? v != 0 : -1;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_BACKLIGHT_CLASS));
  if (!svc) return -1;
  CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, PS_BACKLIGHT_REQUESTED, kCFStringEncodingUTF8);
  CFTypeRef p = name ? IORegistryEntryCreateCFProperty(svc, name, kCFAllocatorDefault, 0) : NULL;
  if (name) CFRelease(name);
  IOObjectRelease(svc);
  int r = -1;
  if (p && CFGetTypeID(p) == CFBooleanGetTypeID()) r = CFBooleanGetValue((CFBooleanRef)p) ? 1 : 0;
  else if (p && CFGetTypeID(p) == CFNumberGetTypeID()) {
    int v = 0;
    if (CFNumberGetValue((CFNumberRef)p, kCFNumberIntType, &v)) r = v != 0;
  }
  if (p) CFRelease(p);
  return r;
}
// Sets piano-backlight-auto (ON 1/0) as an administrator; 0 or an IOReturn / errno.
static int backlight_set(int on)
{
  if (gBacklightFile) {
    FILE *f = fopen(gBacklightFile, "w");
    if (!f) return errno;
    fprintf(f, "%d\n", on ? 1 : 0);
    if (fclose(f)) return errno;
    char calls[1100];
    snprintf(calls, sizeof calls, "%s.calls", gBacklightFile);
    if ((f = fopen(calls, "a"))) {
      fprintf(f, "%s=%d\n", PS_BACKLIGHT_AUTO, on ? 1 : 0);
      fclose(f);
    }
    return 0;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_BACKLIGHT_CLASS));
  if (!svc) return ENOENT;
  const int32_t value = on ? 1 : 0;
  CFStringRef key = CFStringCreateWithCString(kCFAllocatorDefault, PS_BACKLIGHT_AUTO, kCFStringEncodingUTF8);
  CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &value);
  const void *keys[] = {key}, *values[] = {number};
  CFDictionaryRef request = key && number ? CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                               &kCFTypeDictionaryValueCallBacks)
                                          : NULL;
  const kern_return_t kr = request ? IORegistryEntrySetCFProperties(svc, request) : KERN_RESOURCE_SHORTAGE;
  if (request) CFRelease(request);
  if (number) CFRelease(number);
  if (key) CFRelease(key);
  IOObjectRelease(svc);
  return kr == KERN_SUCCESS ? 0 : (int)kr;
}

// Brings PianoBacklight's automatic mode in line with the AutomaticBrightness choice (nothing when it already is). Without a choice in the
// plist the driver's state stays, and S takes it: it is the driver's default, or somebody's (piano-brightness-control --auto 0).
static void backlight_apply(const char *why, struct ps_settings *s)
{
  const int requested = backlight_requested();
  if (!ps_given(s, PS_AUTO_BRIGHTNESS) && !(gOwned & 1u << PS_AUTO_BRIGHTNESS)) {
    gBacklightPending = 0;
    if (requested >= 0) s->v[PS_AUTO_BRIGHTNESS] = requested ? PS_AUTO_ON : PS_AUTO_OFF;
    return;
  }
  const int value = s->v[PS_AUTO_BRIGHTNESS];
  const enum ps_backlight_action a = ps_backlight_decide(value, requested);
  const int was = gBacklightPending;
  gBacklightPending = a == PS_BL_UNAVAILABLE;
  if (a == PS_BL_UNAVAILABLE) {
    if (!was)
      say("%s: AutomaticBrightness = off, but PianoBacklight has no automatic mode (piano-backlight=2 piano-backlight-auto=1) yet; asked "
          "again in %u s", why, gRetryMs / 1000);
    return;
  }
  if (a == PS_BL_NONE) return;
  const int err = backlight_set(value == PS_AUTO_ON);
  if (err) {
    gBacklightPending = 1;   // retried with the slow timer
    say("%s: AutomaticBrightness = %s: %s = %d failed (%#x)", why, ps_value_name(PS_AUTO_BRIGHTNESS, value), PS_BACKLIGHT_AUTO,
        value == PS_AUTO_ON, (unsigned)err);
    return;
  }
  say("%s: AutomaticBrightness = %s: %s %d -> %d", why, ps_value_name(PS_AUTO_BRIGHTNESS, value), PS_BACKLIGHT_REQUESTED, requested,
      value == PS_AUTO_ON);
}

// ------------------------------------------------------------------------------------------------------------- PianoPower charge limit
// The PianoCharge dictionary's numbers (host tests: the file holds "enabled stop resume revision" or
// "enabled stop resume mode revision", -1 when a value is unknown).
static int charge_state_read(struct ps_charge_state *st)
{
  st->enabled = st->stop = st->resume = st->mode = st->revision = -1;
  if (gChargeFile) {
    FILE *f = fopen(gChargeFile, "r");
    if (!f) return ENOENT;
    char line[128];
    const int have = fgets(line, sizeof line, f) != NULL;
    fclose(f);
    if (!have) return EINVAL;
    int a, b, c, d, e;
    const int n = sscanf(line, "%d %d %d %d %d", &a, &b, &c, &d, &e);
    if (n == 5) {
      st->enabled = a;
      st->stop = b;
      st->resume = c;
      st->mode = d;
      st->revision = e;
      return 0;
    }
    if (n == 4) {
      st->enabled = a;
      st->stop = b;
      st->resume = c;
      st->mode = -1;
      st->revision = d;
      return 0;
    }
    return EINVAL;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_CHARGE_CLASS));
  if (!svc) return ENOENT;
  CFTypeRef p = IORegistryEntryCreateCFProperty(svc, CFSTR(PS_CHARGE_DICT), kCFAllocatorDefault, 0);
  int r = ENOENT;
  if (p && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
    CFDictionaryRef d = (CFDictionaryRef)p;
    const char *const keys[4] = {"HealthEnabled", "HealthStop", "HealthResume", "ConfigRevision"};
    int *const out[4] = {&st->enabled, &st->stop, &st->resume, &st->revision};
    int got = 0;
    for (int i = 0; i < 4; ++i) {
      CFStringRef k = ps_cf(keys[i]);
      CFNumberRef n = k ? (CFNumberRef)CFDictionaryGetValue(d, k) : NULL;   // borrowed; d stays for the loop
      if (n && CFGetTypeID(n) == CFNumberGetTypeID()) {
        int64_t v = 0;
        if (CFNumberGetValue(n, kCFNumberSInt64Type, &v)) {
          *out[i] = (int)v;
          ++got;
        }
      }
      if (k) CFRelease(k);
    }
    CFStringRef mk = ps_cf("Mode");
    CFNumberRef mn = mk ? (CFNumberRef)CFDictionaryGetValue(d, mk) : NULL;
    if (mn && CFGetTypeID(mn) == CFNumberGetTypeID()) {
      int64_t mv = 0;
      if (CFNumberGetValue(mn, kCFNumberSInt64Type, &mv)) st->mode = (int)mv;
    }
    if (mk) CFRelease(mk);
    r = got == 4 ? 0 : ENOENT;
  }
  if (p) CFRelease(p);
  IOObjectRelease(svc);
  return r;
}
// Sends the 6-key transaction to PianoPower (administrator-gated in the kext; the daemon is root). Host tests: the applied state is
// written to the file (the kext bumps the revision on apply) and the transaction is appended to CALLS.
static int charge_tx_send(const struct ps_charge_tx *t)
{
  if (gChargeFile) {
    FILE *f = fopen(gChargeFile, "w");
    if (!f) return errno;
    fprintf(f, "%u %u %u %u %u\n", t->enabled, t->stop, t->resume, t->mode, t->revision + 1u);
    if (fclose(f)) return errno;
    char calls[1100];
    snprintf(calls, sizeof calls, "%s.calls", gChargeFile);
    if ((f = fopen(calls, "a"))) {
      fprintf(f, "enabled=%u stop=%u resume=%u mode=%u inhibit=%u rev=%u\n", t->enabled, t->stop, t->resume, t->mode, t->inhibit,
              t->revision);
      fclose(f);
    }
    return 0;
  }
  const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(PS_CHARGE_CLASS));
  if (!svc) return ENOENT;
  const uint32_t values[6] = {t->enabled, t->stop, t->resume, t->mode, t->inhibit, t->revision};
  const char *const keys[6] = {"ChargeLimitEnabled", "ChargeLimitStop", "ChargeLimitResume", "ChargeMode", "ChargeTestInhibitSeconds",
                               "ChargeConfigRevision"};
  CFStringRef ckeys[6] = {0};
  CFNumberRef cnums[6] = {0};
  CFMutableDictionaryRef request = CFDictionaryCreateMutable(kCFAllocatorDefault, 6, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
  for (int i = 0; i < 6 && request; ++i) {
    ckeys[i] = CFStringCreateWithCString(kCFAllocatorDefault, keys[i], kCFStringEncodingUTF8);
    cnums[i] = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &values[i]);
    if (!ckeys[i] || !cnums[i]) { request = NULL; break; }   // the loop's creations are released below
    CFDictionarySetValue(request, ckeys[i], cnums[i]);
  }
  const kern_return_t kr = request ? IORegistryEntrySetCFProperties(svc, request) : KERN_RESOURCE_SHORTAGE;
  for (int i = 0; i < 6; ++i) {
    if (ckeys[i]) CFRelease(ckeys[i]);
    if (cnums[i]) CFRelease(cnums[i]);
  }
  if (request) CFRelease(request);
  IOObjectRelease(svc);
  return kr == KERN_SUCCESS ? 0 : (int)kr;
}

// Brings PianoPower's charge limit in line with the ChargeLimit choice (nothing when it already is). PianoPower absent while the
// choice is on, a state without the numbers, or a transaction the kext refused: the slow retry (its next read has a fresh revision).
static void charge_apply(const char *why, const struct ps_settings *s)
{
  const int value = s->v[PS_CHARGE_LIMIT];
  struct ps_charge_state cur = {-1, -1, -1, -1, -1};
  (void)charge_state_read(&cur);
  const enum ps_charge_action a = ps_charge_decide(value, &cur);
  const int was = gChargePending;
  gChargePending = a != PS_CHG_NONE;
  if (a == PS_CHG_NONE) return;
  if (a == PS_CHG_UNAVAILABLE) {
    if (!was)
      say("%s: ChargeLimit = on, but PianoPower has no %s state yet; asked again in %u s", why, PS_CHARGE_DICT, gRetryMs / 1000);
    return;
  }
  if (cur.revision < 0) {   // a state that names no revision: the transaction cannot be versioned, wait for the next read
    if (!was) say("%s: ChargeLimit = %s: PianoPower publishes no %s yet; asked again in %u s", why, ps_value_name(PS_CHARGE_LIMIT, value),
                  "ConfigRevision", gRetryMs / 1000);
    return;
  }
  struct ps_charge_tx t;
  (void)ps_charge_tx_build_mode(value == PS_CHG_ON, cur.mode, (unsigned)cur.revision, &t);
  const int serr = charge_tx_send(&t);
  if (serr) {
    gChargePending = 1;
    say("%s: ChargeLimit = %s: the PianoPower transaction failed (%#x); asked again in %u s", why,
        ps_value_name(PS_CHARGE_LIMIT, value), (unsigned)serr, gRetryMs / 1000);
    return;
  }
  gChargePending = 0;
  say("%s: ChargeLimit = %s: PianoCharge enabled %d -> %d (stop %u, resume %u, rev %u) mode %d -> %u", why,
      ps_value_name(PS_CHARGE_LIMIT, value), cur.enabled, t.enabled, t.stop, t.resume, t.revision, cur.mode, t.mode);
}

// ---------------------------------------------------------------------------------------------------------------- the settings
static struct ps_settings load_settings(enum ps_plist_state *state, int *bad)
{
  CFMutableDictionaryRef d = ps_plist_read(gPlist, state);
  struct ps_settings s = ps_plist_settings(d, bad);
  CFRelease(d);
  return s;
}

static void arm_retry(void);

// Reads the plist and brings the two sysctls and PianoBacklight's automatic mode in line (only those that differ). Returns 1 when the
// kernel has the two sysctls (the brightness choice has its own retry flag, gBacklightPending).
static int apply(const char *why)
{
  enum ps_plist_state state;
  int bad;
  struct ps_settings s = load_settings(&state, &bad);
  if (state == PS_PLIST_BAD) say("%s: %s is not a readable property list: the defaults apply", why, gPlist);
  else if (bad) say("%s: %d setting(s) of %s invalid: their defaults apply", why, bad, gPlist);
  int absent = 0, failed = 0;
  for (int k = 0; k < PS_NPOLICY; ++k) {
    const int want = ps_sysctl_value(&s, k);
    int cur = -1;
    int err = sysctl_get(ps_sysctl_names[k], &cur);
    if (err == 0 && !ps_policy_write(&s, k, cur, gOwned >> k & 1u)) {
      s.v[k] = ps_policy_value(k, cur);   // the choice, or without one what is in force
      continue;
    }
    if (err == 0) err = sysctl_set(ps_sysctl_names[k], want);
    if (err == ENOENT) {
      ++absent;
      continue;
    }
    if (err) {
      ++failed;
      say("%s: %s = %d failed (errno %d)", why, ps_sysctl_names[k], want, err);
      continue;
    }
    say("%s: %s = %s: %s %d -> %d", why, ps_key_names[k], ps_value_name(k, s.v[k]), ps_sysctl_names[k], cur, want);
  }
  if (absent && (!gHaveSettings || gKernelOk))
    say("%s: the kernel has no %s (PianoPolicy absent or older: piano-policy=2 and the 2026-11-29 KC); asked again in %u s", why,
        absent == PS_NPOLICY ? "PianoPolicy choices" : "choice sysctl", gRetryMs / 1000);
  backlight_apply(why, &s);
  charge_apply(why, &s);
  if (!absent && !failed && !gBacklightPending) gOwned = 0;   // every default is back where a choice went away
  gOwned |= s.given;
  gSettings = s;
  gHaveSettings = 1;
  gKernelOk = !absent && !failed;
  arm_retry();
  return gKernelOk;
}

static void apply_soon(void)
{
  const unsigned gen = ++gGeneration;   // a burst of events (a write is several) is one apply
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), gQ, ^{
    if (gen == gGeneration) apply("plist changed");
  });
}

// A timer only while the kernel's sysctls are missing (PianoPolicy later, or an older KC), the brightness choice "off" waits for
// PianoBacklight, or the charge-limit choice waits for PianoPower. A plist that appears is noticed through
// the change notification (--set and the Mach service post it); one already there through its vnode watch.
static void watch_plist(void);
static void arm_retry(void)
{
  if (gKernelOk && !gBacklightPending && !gChargePending) {
    if (gRetry) {
      dispatch_source_cancel(gRetry);
      gRetry = NULL;
    }
    return;
  }
  if (gRetry) return;
  gRetry = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gQ);
  dispatch_source_set_timer(gRetry, dispatch_time(DISPATCH_TIME_NOW, (int64_t)gRetryMs * NSEC_PER_MSEC), (uint64_t)gRetryMs * NSEC_PER_MSEC,
                            (uint64_t)gRetryMs * NSEC_PER_MSEC / 10);
  dispatch_source_set_event_handler(gRetry, ^{
    if (!gWatch) watch_plist();
    apply("retry");
  });
  // (arm_retry is called again by apply: it cancels this timer once the kernel has the sysctls and nothing waits for PianoBacklight or PianoPower)
  dispatch_resume(gRetry);
}

// The plist's vnode: written (our own atomic write replaces the file: renamed over, deleted), then the watch is re-made.
static void watch_plist(void)
{
  if (gWatch) {
    dispatch_source_cancel(gWatch);
    gWatch = NULL;
  }
  const int fd = open(gPlist, O_EVTONLY);
  if (fd < 0) return;
  dispatch_source_t w = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, (uintptr_t)fd,
                                               DISPATCH_VNODE_WRITE | DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME |
                                                   DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_REVOKE,
                                               gQ);
  dispatch_source_set_event_handler(w, ^{
    const unsigned long flags = dispatch_source_get_data(w);
    if (flags & (DISPATCH_VNODE_DELETE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_REVOKE)) {
      watch_plist();   // the file was replaced: watch the new one (a retry while it is not there yet)
      arm_retry();
    }
    apply_soon();
  });
  dispatch_source_set_cancel_handler(w, ^{ close(fd); });
  gWatch = w;
  dispatch_resume(w);
}

// ----------------------------------------------------------------------------------------------------- display-off requests
static int console_uid(void)
{
  if (gConsoleUidFile) {
    FILE *f = fopen(gConsoleUidFile, "r");
    int v = 0;
    if (f && fscanf(f, "%d", &v) != 1) v = 0;
    if (f) fclose(f);
    return v;
  }
  struct stat st;
  return stat("/dev/console", &st) ? 0 : (int)st.st_uid;
}

// posix_spawn + wait (at most 8 s). Returns the exit status, or -1.
static int spawn_wait(char *const argv[])
{
  pid_t pid;
  if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ)) return -1;
  for (int i = 0; i < 400; ++i) {
    int status;
    const pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (r < 0 && errno != EINTR) return -1;
    usleep(20000);
  }
  kill(pid, SIGKILL);
  waitpid(pid, NULL, 0);
  return -1;
}

static int display_sleep_now(void)
{
  char *const argv[] = {(char *)gPmset, (char *)"displaysleepnow", NULL};
  int rc = spawn_wait(argv);
  if (rc == 0) return 0;
  say("%s displaysleepnow: status %d", gPmset, rc);
#ifndef PIANO_PS_HOST_TEST
  // The same call in the console user's session, in case SkyLight refuses it from the system domain.
  const int uid = console_uid();
  if (uid > 0) {
    char u[16];
    snprintf(u, sizeof u, "%d", uid);
    char *const argv2[] = {(char *)"/bin/launchctl", (char *)"asuser", u, (char *)gPmset, (char *)"displaysleepnow", NULL};
    rc = spawn_wait(argv2);
    say("launchctl asuser %d pmset displaysleepnow: status %d", uid, rc);
  }
#endif
  return rc;
}

// The request counter: PianoPolicy's registry property (host tests: a file). 0, or an errno.
static io_service_t gPolicyService;
static int requests_read(uint32_t *count)
{
  if (gRequestsFile) {
    FILE *f = fopen(gRequestsFile, "r");
    unsigned v = 0;
    const int ok = f && fscanf(f, "%u", &v) == 1;
    if (f) fclose(f);
    *count = v;
    return ok ? 0 : ENOENT;
  }
  if (!gPolicyService) return ENOENT;
  CFTypeRef p = IORegistryEntryCreateCFProperty(gPolicyService, CFSTR(PS_PROPERTY_REQUESTS), kCFAllocatorDefault, 0);
  if (!p) {
    *count = 0;   // PianoPolicy sets the property at its first request: before that it is 0
    return 0;
  }
  int64_t v = 0;
  const int ok = CFGetTypeID(p) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)p, kCFNumberSInt64Type, &v);
  CFRelease(p);
  *count = (uint32_t)v;
  return ok ? 0 : EINVAL;
}

static void serve_requests(void)
{
  for (int round = 0; round < 4; ++round) {
    uint32_t seen;
    if (requests_read(&seen)) return;
    if (!gBaselined) {   // the first reading is the baseline: a request that came before this daemon was there is not replayed
      gBaselined = 1;
      gHandled = seen;
      return;
    }
    const enum ps_serve what = ps_requests_decide(seen, gHandled);
    if (what == PS_SERVE_NONE) return;
    if (what == PS_SERVE_RESET) {
      say("display-off request counter went back (%u -> %u): PianoPolicy restarted; baseline reset", gHandled, seen);
      gHandled = seen;
      return;
    }
    gHandled = seen;
    const int rc = display_sleep_now();
    if (rc == 0) {
      const int err = sysctl_set(PS_SYSCTL_SERVED, (int)seen);
      say("display sleep requested (%u): pmset displaysleepnow rc 0%s", seen, err ? " (the served counter could not be written)" : "");
    } else {
      say("display sleep requested (%u): pmset displaysleepnow FAILED (rc %d): PianoPolicy sleeps the system instead", seen, rc);
    }
  }
}

static IONotificationPortRef gPort;
static void policy_message(void *refcon, io_service_t service, natural_t type, void *arg)
{
  (void)refcon;
  (void)service;
  (void)arg;
  if (type == kIOMessageServicePropertyChange) serve_requests();   // any property change of PianoPolicy: the counter read decides
}

static void policy_appeared(void *refcon, io_iterator_t it)
{
  (void)refcon;
  io_service_t s;
  while ((s = IOIteratorNext(it))) {
    if (gPolicyService) {
      IOObjectRelease(s);
      continue;
    }
    gPolicyService = s;   // kept for the daemon's life
    io_object_t notifier;
    const kern_return_t kr = IOServiceAddInterestNotification(gPort, s, kIOGeneralInterest, policy_message, NULL, &notifier);
    gBaselined = 0;
    serve_requests();   // the baseline
    say("watching PianoPolicy for display-off requests (interest %s, counter %u)", kr == KERN_SUCCESS ? "registered" : "FAILED", gHandled);
    if (kr == KERN_SUCCESS) apply("PianoPolicy appeared");   // its sysctls exist from its start: the choices go in at once
  }
}

static void start_requests(void)
{
#ifdef PIANO_PS_HOST_TEST
  if (gRequestsFile) {   // SIGUSR1 stands for the kernel's message
    signal(SIGUSR1, SIG_IGN);
    dispatch_source_t u = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGUSR1, 0, gQ);
    dispatch_source_set_event_handler(u, ^{ serve_requests(); });
    dispatch_resume(u);
    serve_requests();   // the baseline
    return;
  }
#endif
  gPort = IONotificationPortCreate(kIOMainPortDefault);
  IONotificationPortSetDispatchQueue(gPort, gQ);
  io_iterator_t it;
  const kern_return_t kr =
      IOServiceAddMatchingNotification(gPort, kIOFirstMatchNotification, IOServiceMatching("PianoPolicy"), policy_appeared, NULL, &it);
  if (kr != KERN_SUCCESS) {
    say("no match notification for PianoPolicy (kr %#x): display-off requests are not served", kr);
    return;
  }
  policy_appeared(NULL, it);   // arms the iterator (and takes PianoPolicy when it is there already)
}

// ----------------------------------------------------------------------------------------------------------------- the service
static int is_admin(uid_t uid)
{
  uuid_t user, group;
  int member = 0;
  if (!mbr_uid_to_uuid(uid, user) && !mbr_gid_to_uuid(gAdminGid, group) && !mbr_check_membership(user, group, &member)) return member;
  struct passwd *pw = getpwuid(uid);   // the directory service did not answer: the group list
  if (!pw) return 0;
  gid_t groups[64];
  int n = 64;
  if (getgrouplist(pw->pw_name, (int)pw->pw_gid, (int *)groups, &n) < 0) return 0;
  for (int i = 0; i < n; ++i)
    if (groups[i] == gAdminGid) return 1;
  return 0;
}

static void fill_state(xpc_object_t reply)
{
  for (int k = 0; k < PS_NKEYS; ++k) xpc_dictionary_set_string(reply, ps_key_names[k], ps_value_name(k, gSettings.v[k]));
  xpc_dictionary_set_bool(reply, "kernel", gKernelOk);
  xpc_dictionary_set_int64(reply, "backlight", backlight_requested());   // piano-backlight-auto-requested, -1 without automatic mode
  uint32_t requests = 0;
  int served = -1;
  requests_read(&requests);
  sysctl_get(PS_SYSCTL_SERVED, &served);
  xpc_dictionary_set_uint64(reply, "requests", requests);
  xpc_dictionary_set_int64(reply, "served", served);
  char status[1536];
  if (!sysctl_text(PS_SYSCTL_STATUS, status, sizeof status)) xpc_dictionary_set_string(reply, "policy", status);
  int bootflag = -1;
  bootflag_read(&bootflag);   // the raw byte (-1 when PianoDwc3 is absent); the UI decodes it
  xpc_dictionary_set_int64(reply, "bootflag", bootflag);
}

// Keep the one-shot in RAM until the orderly reboot path actually takes it.
// The selector byte has no Fastboot code. A failed launch must disarm the request.
static int restart_now(int fastboot)
{
  const char *name = "machdep.piano_next_fastboot";
  if (fastboot) {
    int err = sysctl_set(name, 1);
    if (err) return err;
  }
  char *const argv[] = {"/sbin/shutdown", "-r", "now", NULL};
  pid_t pid;
  int err = gSysctlDir ? 0 : posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
  if (err && fastboot) {
    int clear = sysctl_set(name, 0);
    if (clear) say("failed to cancel Fastboot after shutdown launch failed (%s)", strerror(clear));
  }
  return err;
}

// Runs piano-update with ARGV and waits: whether it did it, and its last line.
static bool update_tool(char *const argv[], char *line, size_t size)
{
  int pfd[2];
  if (pipe(pfd)) return false;
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addclose(&fa, pfd[0]);
  posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&fa, pfd[1]);
  pid_t pid = -1;
  const int err = posix_spawn(&pid, argv[0], &fa, NULL, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  close(pfd[1]);
  FILE *out = err ? NULL : fdopen(pfd[0], "r");
  if (!out) close(pfd[0]);
  char next[256];
  while (out && fgets(next, sizeof next, out)) {
    next[strcspn(next, "\r\n")] = 0;
    if (next[0]) strlcpy(line, next, size);
  }
  if (out) fclose(out);
  if (err) return false;
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// "piano-update stage-system" off the queue (pre-downloads release into hidden ESP and updates ESP before bootflag=11).
static void run_stage_update(xpc_connection_t peer, xpc_object_t reply, const char *version, int keep_shared)
{
  struct { char v[48]; int keep_shared; } req_box = {"", keep_shared};
  if (version && *version && ps_stage_version_ok(version)) strlcpy(req_box.v, version, sizeof req_box.v);
  xpc_retain(peer);
  xpc_retain(reply);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    char line[256] = "piano-update stage-system could not be started", vbuf[48];
    strlcpy(vbuf, req_box.v, sizeof vbuf);
    char *argv[6] = {(char *)gUpdate, (char *)"stage-system", NULL, NULL, NULL, NULL};
    int ac = 2;
    if (vbuf[0]) { argv[ac++] = (char *)"--version"; argv[ac++] = vbuf; }
    if (req_box.keep_shared == 1) argv[ac++] = (char *)"--keep-shared";
    else if (req_box.keep_shared == 0) argv[ac++] = (char *)"--merge-shared";
    const bool ok = !gSysctlDir && update_tool(argv, line, sizeof line);
    xpc_dictionary_set_bool(reply, "ok", ok);
    if (!ok) xpc_dictionary_set_string(reply, "error", line);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
    xpc_release(peer);
  });
}

// "piano-update install" off the queue (it asks the home server first), its last line as the answer when it did not work.
static void run_update(xpc_connection_t peer, xpc_object_t reply)
{
  xpc_retain(peer);
  xpc_retain(reply);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    char line[256] = "piano-update could not be started", next[256];
    FILE *out = gSysctlDir ? NULL : popen("/usr/local/bin/piano-update install 2>&1", "r");
    while (out && fgets(next, sizeof next, out)) {
      next[strcspn(next, "\n")] = 0;
      if (next[0]) strlcpy(line, next, sizeof line);
    }
    const bool ok = out && pclose(out) == 0;
    xpc_dictionary_set_bool(reply, "ok", ok);
    if (!ok) xpc_dictionary_set_string(reply, "error", line);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
    xpc_release(peer);
  });
}

// --------------------------------------------------------------------------------------------------------- the Dynamic Island
// Whether this boot has it: the device tree's word, as MobileGestalt reads it (1, 0; -1: no such node).
static int island_shown(void)
{
  if (gIslandFile) {
    FILE *f = fopen(gIslandFile, "r");
    int shown = -1;
    if (f && fscanf(f, "%d", &shown) != 1) shown = -1;
    if (f) fclose(f);
    return shown;
  }
  if (gSysctlDir) return -1;
  const io_registry_entry_t node = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/product");
  if (!node) return -1;
  CFTypeRef word = IORegistryEntryCreateCFProperty(node, CFSTR("partially-occluded-display"), kCFAllocatorDefault, 0);
  IOObjectRelease(node);
  if (word) CFRelease(word);
  return word != NULL;
}

// The boot menu gets the choice: 0, or -1 with the reason in LINE.
static int island_write(const char *why, int value, char *line, size_t size)
{
  strlcpy(line, "piano-update island could not be started", size);
  char *const argv[] = {(char *)gUpdate, (char *)"island", (char *)ps_value_name(PS_ISLAND, value), NULL};
  const bool ok = update_tool(argv, line, size);
  say("%s: DynamicIsland = %s: %s%s", why, ps_value_name(PS_ISLAND, value), ok ? "" : "FAILED: ", line);
  return ok ? 0 : -1;
}

static dispatch_queue_t island_queue(void)
{
  static dispatch_queue_t q;
  static dispatch_once_t once;
  dispatch_once(&once, ^{ q = dispatch_queue_create("com.unixnu.piano-power-settings.island", DISPATCH_QUEUE_SERIAL); });
  return q;
}

static void finish_set(xpc_connection_t peer, xpc_object_t reply, int key, int value, uid_t euid);

// A choice of the user: the menu first, which takes a second or more, so off the queue; then the plist, and the answer.
static void run_island(xpc_connection_t peer, xpc_object_t reply, int value, uid_t euid)
{
  xpc_retain(peer);
  xpc_retain(reply);
  dispatch_async(island_queue(), ^{
    char line[256];
    const int err = island_write("set", value, line, sizeof line);
    if (err) {
      xpc_dictionary_set_bool(reply, "ok", false);
      xpc_dictionary_set_string(reply, "error", line);
      xpc_connection_send_message(peer, reply);
    } else dispatch_sync(gQ, ^{ finish_set(peer, reply, PS_ISLAND, value, euid); });
    xpc_release(reply);
    xpc_release(peer);
  });
}

// At the start of the daemon, once a boot as a rule.
static void island_follow(void)
{
  const int value = gSettings.v[PS_ISLAND];
  if (!ps_island_again(&gSettings, island_shown())) return;
  dispatch_async(island_queue(), ^{
    char line[256];
    island_write("start: not as chosen", value, line, sizeof line);
  });
}

static void finish_set(xpc_connection_t peer, xpc_object_t reply, int key, int value, uid_t euid)
{
  const int err = ps_plist_set(gPlist, key, value);   // the file's other values stay as they are
  if (err) {
    xpc_dictionary_set_bool(reply, "ok", false);
    xpc_dictionary_set_string(reply, "error", strerror(-err));
    say("set %s=%s from uid %u: the plist could not be written (%s)", ps_key_names[key], ps_value_name(key, value), (unsigned)euid,
        strerror(-err));
  } else {
    say("set %s=%s from uid %u", ps_key_names[key], ps_value_name(key, value), (unsigned)euid);
    apply("set");
    watch_plist();   // a plist that did not exist before is watched now
    notify_post(PS_NOTIFY_CHANGED);
    xpc_dictionary_set_bool(reply, "ok", true);
    fill_state(reply);
  }
  xpc_connection_send_message(peer, reply);
}

static void handle(xpc_connection_t peer, xpc_object_t msg, uid_t euid)
{
  if (xpc_get_type(msg) != XPC_TYPE_DICTIONARY) return;
  xpc_object_t reply = xpc_dictionary_create_reply(msg);
  if (!reply) return;
  enum ps_request_status st;
  struct ps_request r = {PS_OP_NONE, -1, -1};
  if (!ps_peer_allowed(euid, euid == 0 ? 1 : is_admin(euid))) {
    st = PS_REQ_DENIED;
    say("request from uid %u refused: not root or an administrator", (unsigned)euid);
  } else {
    st = ps_request_parse(xpc_dictionary_get_string(msg, "op"), xpc_dictionary_get_string(msg, "key"),
                          xpc_dictionary_get_string(msg, "value"), &r);
    if (st != PS_REQ_OK) say("request from uid %u refused: %s", (unsigned)euid, ps_status_text(st));
  }
  if (st == PS_REQ_OK && r.op == PS_OP_SET) {
    if (r.key == PS_ISLAND) run_island(peer, reply, r.value, euid);
    else finish_set(peer, reply, r.key, r.value, euid);
    return;
  }
  if (st == PS_REQ_OK && r.op == PS_OP_BF_SET) {   // the OS switch: the whitelist first, then the sysctl write as root
    const enum ps_bootflag_status bs = r.value < 0 ? PS_BF_BAD_REQUEST : ps_bootflag_request_check(r.value);
    enum ps_bootflag_status outcome = bs;
    if (bs == PS_BF_OK) outcome = bootflag_write(r.value);
    xpc_dictionary_set_bool(reply, "ok", outcome == PS_BF_OK);
    xpc_dictionary_set_int64(reply, "bfstatus", outcome);
    int byte = -1;
    bootflag_read(&byte);   // the byte after the write (or the current one when it did not go in)
    xpc_dictionary_set_int64(reply, "bootflag", byte);
    if (outcome != PS_BF_OK) xpc_dictionary_set_string(reply, "error", ps_bootflag_status_text(outcome));
    say("bootflag request %d from uid %u: %s", r.value, (unsigned)euid,
        outcome == PS_BF_OK ? "written" : ps_bootflag_status_text(outcome));
    xpc_connection_send_message(peer, reply);
    return;
  }
  if (st == PS_REQ_OK && (r.op == PS_OP_RESTART || r.op == PS_OP_RESTART_FASTBOOT)) {
    int err = restart_now(r.op == PS_OP_RESTART_FASTBOOT);
    xpc_dictionary_set_bool(reply, "ok", err == 0);
    if (err) xpc_dictionary_set_string(reply, "error", strerror(err));
    xpc_connection_send_message(peer, reply);
    say("restart requested by uid %u: %s", (unsigned)euid, err ? strerror(err) : "accepted");
    return;
  }
  if (st == PS_REQ_OK && r.op == PS_OP_UPDATE) {
    say("update requested by uid %u", (unsigned)euid);
    run_update(peer, reply);
    return;
  }
  if (st == PS_REQ_OK && r.op == PS_OP_STAGE_UPDATE) {
    const char *ver = xpc_dictionary_get_string(msg, "value");
    say("stage-update (%s, keep_shared=%d) requested by uid %u", ver && *ver ? ver : "latest", r.key, (unsigned)euid);
    run_stage_update(peer, reply, ver, r.key);
    return;
  }
  if (st == PS_REQ_OK && (r.op == PS_OP_GET || r.op == PS_OP_BF_GET) && !gHaveSettings) apply("get");
  xpc_dictionary_set_bool(reply, "ok", st == PS_REQ_OK);
  if (st != PS_REQ_OK) xpc_dictionary_set_string(reply, "error", ps_status_text(st));
  else fill_state(reply);
  xpc_connection_send_message(peer, reply);
}

#ifdef PIANO_PS_HOST_TEST
// The host tests run this program as a launchd job of its own: it holds the Mach service itself.
static void serve_xpc(void)
{
  xpc_connection_t listener = xpc_connection_create_mach_service(gService, gQ, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_target_queue((xpc_connection_t)peer, gQ);
    xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t msg) {
      handle((xpc_connection_t)peer, msg, xpc_connection_get_euid((xpc_connection_t)peer));
    });
    xpc_connection_resume((xpc_connection_t)peer);
  });
  xpc_connection_resume(listener);
}
#else
// Hand the system service an endpoint of ours: it passes every request on with the sender's uid ("peer-euid"). Only the service has
// the endpoint. A restarted service starts this program again, so one registration per run is enough.
static void serve_xpc(void)
{
  xpc_connection_t listener = xpc_connection_create(NULL, gQ);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_target_queue((xpc_connection_t)peer, gQ);
    xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t msg) {
      if (xpc_get_type(msg) == XPC_TYPE_DICTIONARY && xpc_dictionary_get_value(msg, "peer-euid"))
        handle((xpc_connection_t)peer, msg, (uid_t)xpc_dictionary_get_uint64(msg, "peer-euid"));
    });
    xpc_connection_resume((xpc_connection_t)peer);
  });
  xpc_connection_resume(listener);
  xpc_connection_t service = xpc_connection_create_mach_service(gService, gQ, 0);
  xpc_connection_set_event_handler(service, ^(xpc_object_t event) {
    if (event == XPC_ERROR_CONNECTION_INVALID) say("the system service does not answer: no settings requests in this run");
  });
  xpc_connection_resume(service);
  xpc_object_t hello = xpc_dictionary_create(NULL, NULL, 0);
  xpc_object_t endpoint = (xpc_object_t)xpc_endpoint_create(listener);
  xpc_dictionary_set_string(hello, "op", "serve");
  xpc_dictionary_set_value(hello, "endpoint", endpoint);
  xpc_connection_send_message(service, hello);
  xpc_release(endpoint);
  xpc_release(hello);
}
#endif

// -------------------------------------------------------------------------------------------------------------- command line
static void print_settings(const struct ps_settings *s)
{
  for (int k = 0; k < PS_NKEYS; ++k) printf("%s=%s\n", ps_key_names[k], ps_value_name(k, s->v[k]));
}

static int cmd_check(void)
{
  enum ps_plist_state state;
  int bad;
  const struct ps_settings s = load_settings(&state, &bad);
  printf("plist=%s\n", state == PS_PLIST_ABSENT ? "absent (defaults)" : state == PS_PLIST_OK ? "present" : "unreadable (defaults)");
  printf("plist_invalid_values=%d\n", bad);
  print_settings(&s);
  int mismatch = 0, absent = 0;
  for (int k = 0; k < PS_NPOLICY; ++k) {
    int cur = -1;
    const int err = sysctl_get(ps_sysctl_names[k], &cur);
    const int want = ps_sysctl_value(&s, k);
    if (err) printf("sysctl.%s=absent (errno %d) wants %d\n", ps_sysctl_names[k], err, want), ++absent;
    else {
      const int wrong = ps_policy_write(&s, k, cur, 0);
      printf("sysctl.%s=%d wants %d%s\n", ps_sysctl_names[k], cur, want, wrong ? " MISMATCH" : cur != want ? " (no choice in the plist: left)" : "");
      mismatch += wrong;
    }
  }
  {
    // PianoBacklight's automatic mode: a mismatch only where the driver has automatic mode (without it "off" cannot apply: UNAVAILABLE)
    const int requested = backlight_requested();
    const int want = s.v[PS_AUTO_BRIGHTNESS] == PS_AUTO_ON;
    const enum ps_backlight_action a =
        ps_given(&s, PS_AUTO_BRIGHTNESS) ? ps_backlight_decide(s.v[PS_AUTO_BRIGHTNESS], requested) : PS_BL_NONE;
    if (requested < 0) printf("backlight.%s=absent wants %d%s\n", PS_BACKLIGHT_REQUESTED, want, a == PS_BL_UNAVAILABLE ? " UNAVAILABLE" : "");
    else printf("backlight.%s=%d wants %d%s\n", PS_BACKLIGHT_REQUESTED, requested, want,
                a == PS_BL_WRITE ? " MISMATCH" : requested != want ? " (no choice in the plist: left)" : "");
    mismatch += a == PS_BL_WRITE;
  }
  {
    // PianoPower's charge limit: the published PianoCharge state against the choice (absent matches "off": the kext's boot default
    // is the limit off, so a boot without PianoPower never makes --check inconsistent)
    struct ps_charge_state cs = {-1, -1, -1, -1, -1};
    const int ce = charge_state_read(&cs);
    const enum ps_charge_action a = ps_charge_decide(s.v[PS_CHARGE_LIMIT], &cs);
    const char *want = ps_value_name(PS_CHARGE_LIMIT, s.v[PS_CHARGE_LIMIT]);
    if (ce) printf("chargelimit.%s=absent wants %s%s\n", PS_CHARGE_DICT, want, a == PS_CHG_UNAVAILABLE ? " UNAVAILABLE" : "");
    else
      printf("chargelimit.%s=enabled=%d stop=%d resume=%d rev=%d wants %s%s\n", PS_CHARGE_DICT, cs.enabled, cs.stop, cs.resume, cs.revision,
             want, a == PS_CHG_NONE ? "" : " MISMATCH");
    mismatch += a != PS_CHG_NONE;
  }
  int served = -1;
  uint32_t requests = 0;
  const int e1 = sysctl_get(PS_SYSCTL_SERVED, &served);
  if (!gRequestsFile) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPolicy"));
    if (svc) {
      gPolicyService = svc;
      requests_read(&requests);
    }
    printf("pianopolicy_service=%s\n", svc ? "present" : "absent");
  } else {
    requests_read(&requests);
  }
  printf("display_sleep_requests=%u\ndisplay_sleep_served=%d\n", requests, e1 ? -1 : served);
  {
    // the OS switch's boot flag: the raw byte, what starts next, and whether the kext allows writes on this boot
    int byte = -1, once = -1, def = PS_BF_T_MACOS;
    const int be = bootflag_read(&byte);
    const int ours = !be && ps_bootflag_decode(byte, &once, &def) == 0;
    printf("bootflag=%d%s\n", be ? -1 : byte, ours ? "" : be ? " (absent)" : " (foreign)");
    if (ours)
      printf("bootflag_next=%s\nbootflag_default=%s\n",
             once < 0 ? "none" : once == PS_BF_T_ANDROID ? "HyperOS" : once == PS_BF_T_MACOS ? "macOS" : once == PS_BF_T_MAINT ? "maint" : "Ubuntu",
             def == PS_BF_T_ANDROID ? "HyperOS" : def == PS_BF_T_UBUNTU ? "Ubuntu" : "macOS");
    char arg[64];
    if (!sysctl_text("kern.bootargs", arg, sizeof arg) && strstr(arg, "piano-bootflag-write=1"))
      printf("bootflag_write=allowed\n");
  }
  char status[1536];
  if (!sysctl_text(PS_SYSCTL_STATUS, status, sizeof status)) {
    const char *c = strstr(status, "choices:");
    printf("policy_status=%s", c ? c : status);
    if (!c || c[strlen(c) - 1] != '\n') printf("\n");
  }
  printf("console_uid=%d\n", console_uid());   // information only: not part of the exit status (the Lock Screen setting is the owner's and is not read)
  {   // from the next start on, so a difference is not a mismatch
    const int shown = island_shown();
    printf("island.shown=%s\n", shown < 0 ? "unknown" : shown ? "on" : "off");
  }
  printf("consistent=%s\n", !absent && !mismatch ? "yes" : "no");
  return absent || mismatch ? 1 : 0;
}

static int cmd_set(const char *key, const char *value)
{
  if (geteuid() != 0
#ifdef PIANO_PS_HOST_TEST
      && !gSysctlDir
#endif
  ) {
    fprintf(stderr, "--set needs root\n");
    return 77;
  }
  struct ps_request r;
  const enum ps_request_status st = ps_request_parse("set", key, value, &r);
  if (st != PS_REQ_OK) {
    fprintf(stderr, "%s\n", ps_status_text(st));
    return 64;
  }
  char line[256];
  if (r.key == PS_ISLAND && island_write("--set", r.value, line, sizeof line)) return 1;
  const int err = ps_plist_set(gPlist, r.key, r.value);
  if (err) {
    fprintf(stderr, "the plist could not be written: %s\n", strerror(-err));
    return 74;
  }
  apply("--set");
  notify_post(PS_NOTIFY_CHANGED);   // the daemon watches the new plist and applies it (idempotent)
  print_settings(&gSettings);
  return gKernelOk ? 0 : 1;
}

int main(int argc, char **argv)
{
#ifdef PIANO_PS_HOST_TEST
  host_config();
#endif
  if (argc >= 2 && (!strcmp(argv[1], "--check") || !strcmp(argv[1], "--get") || !strcmp(argv[1], "--set"))) {
    gCli = 1;
    if (!strcmp(argv[1], "--check")) return cmd_check();
    if (!strcmp(argv[1], "--get")) {
      enum ps_plist_state state;
      int bad;
      const struct ps_settings s = load_settings(&state, &bad);
      print_settings(&s);
      return 0;
    }
    if (argc != 4) {
      fprintf(stderr, "usage: piano-power-settings --set KEY VALUE (KEY: LidCloseOnBattery, PowerKeyShortPress; VALUE: sleep, "
                      "displayOff | KEY: AutomaticBrightness, ChargeLimit, AutoDeepSleepOnDisplayOff or DynamicIsland; VALUE: on, off)\n");
      return 64;
    }
    return cmd_set(argv[2], argv[3]);
  }
  if (argc != 2 || strcmp(argv[1], "--run")) {
    fprintf(stderr, "usage: piano-power-settings --run | --check | --get | --set KEY VALUE\n");
    return 2;
  }
  openlog("piano-power-settings", LOG_PID, LOG_DAEMON);
  signal(SIGTERM, SIG_IGN);
  dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
  dispatch_source_set_event_handler(term, ^{
    say("stopped");
    exit(0);
  });
  dispatch_resume(term);
  gQ = dispatch_queue_create("com.unixnu.piano-power-settings", DISPATCH_QUEUE_SERIAL);
  dispatch_async(gQ, ^{
    say("start: plist %s, service %s", gPlist, gService);
    apply("start");
    island_follow();
    watch_plist();
    arm_retry();
    start_requests();
    serve_xpc();
    int token;
    const uint32_t nst = notify_register_dispatch(PS_NOTIFY_CHANGED, &token, gQ, ^(int t) {
      (void)t;
      say("change notification");
      apply("change notification");
      watch_plist();
    });
    if (nst != NOTIFY_STATUS_OK) say("notify_register_dispatch failed (%u)", nst);
  });
  dispatch_main();
}
