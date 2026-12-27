// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// piano-power-settings itself (included): the preference store is a plist in a scratch directory, PianoPolicy's sysctls and the drivers'
// states are files there, IOKit is mock_iokit.c, and its queue never runs (no watch, timer, service or notification). Run by run-desktop4-host.sh, which
// also builds it against an older tree to show what failed there.
#include "mock_iokit.h"
#include <notify.h>
#include <xpc/xpc.h>
static xpc_object_t gReply;
#define notify_post(name) ((void)(name))
#define xpc_dictionary_create_reply(message) ((void)(message), xpc_dictionary_create(NULL, NULL, 0))
#define xpc_connection_send_message(peer, message) ((void)(peer), (void)(gReply = (message)))
#define main piano_power_settings_main
#include "piano-power-settings.c"
#undef main

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static char gDir[512], gPath[600], gLight[600], gCharge[600];
static void put(const char *path, const char *text)
{
  FILE *f = fopen(path, "w");
  if (!f) abort();
  fputs(text, f);
  fclose(f);
}
static void prefs(const char *body)   // NULL: no plist
{
  char all[2000];
  if (!body) {
    unlink(gPath);
    return;
  }
  snprintf(all, sizeof all, "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>%s</dict></plist>", body);
  put(gPath, all);
}
#define KEY(k, v) "<key>" k "</key><string>" v "</string>"

static void kernel(int battery, int ac, int key)
{
  sysctl_set(ps_sysctl_names[PS_LID_BATTERY], battery);
  sysctl_set(ps_sysctl_names[PS_LID_POWER], ac);
  sysctl_set(ps_sysctl_names[PS_POWER_KEY], key);
}
static int is(int battery, int ac, int key)
{
  int v[PS_NPOLICY] = {-1, -1, -1};
  for (int k = 0; k < PS_NPOLICY; ++k) sysctl_get(ps_sysctl_names[k], &v[k]);
  if (v[0] != battery || v[1] != ac || v[2] != key) printf("  kernel: battery %d, power %d, key %d\n", v[0], v[1], v[2]);
  return v[0] == battery && v[1] == ac && v[2] == key;
}
static void new_run(void)   // the daemon starts (a boot, an upgrade, a restart by launchd)
{
  gHaveSettings = gKernelOk = gBacklightPending = gChargePending = 0;
#ifndef DESKTOP4_BASE
  gOwned = 0;
#endif
  apply("start");
}
static const char *stored(const char *key)
{
  static char text[64];
  enum ps_plist_state state;
  CFMutableDictionaryRef d = ps_plist_read(gPath, &state);
  CFStringRef k = ps_cf(key);
  CFTypeRef v = CFDictionaryGetValue(d, k);
  text[0] = 0;
  if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, text, sizeof text, kCFStringEncodingUTF8);
  CFRelease(k);
  CFRelease(d);
  return text;
}
static const char *ask(const char *op, const char *key, const char *value, uid_t uid, const char *field)
{
  xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_string(m, "op", op);
  if (key) xpc_dictionary_set_string(m, "key", key);
  if (value) xpc_dictionary_set_string(m, "value", value);
  handle(NULL, m, uid);
  const char *v = xpc_dictionary_get_string(gReply, field);
  return v ? v : "";
}
static void light(const char *requested) { put(gLight, requested); }
static int lit(void) { return backlight_requested(); }

int main(int argc, char **argv)
{
  if (argc != 2) return 2;
  snprintf(gDir, sizeof gDir, "%s", argv[1]);
  snprintf(gPath, sizeof gPath, "%s/com.unixnu.piano.plist", gDir);
  snprintf(gLight, sizeof gLight, "%s/backlight", gDir);
  snprintf(gCharge, sizeof gCharge, "%s/charge", gDir);
  gPlist = gPath, gSysctlDir = gDir, gBacklightFile = gLight, gChargeFile = gCharge, gCli = 1;
  gRequestsFile = gPath, gConsoleUidFile = gPath;
  gQ = dispatch_queue_create("desktop4", DISPATCH_QUEUE_SERIAL);
  dispatch_suspend(gQ);
  const char *names[] = {ps_sysctl_names[0], ps_sysctl_names[1], ps_sysctl_names[2], PS_SYSCTL_SERVED, PS_BF_SYSCTL};
  for (unsigned i = 0; i < sizeof names / sizeof *names; ++i) {
    char p[700];
    snprintf(p, sizeof p, "%s/%s", gDir, names[i]);
    put(p, "0\n");
  }
  light("1\n");
  put(gCharge, "0 80 75 1\n");

  printf("no preference, the kernel at its own defaults: the daily behaviour, nothing stored\n");
  kernel(1, 0, 0);
  new_run();
  CHECK(is(1, 0, 1) && lit() == 1 && access(gPath, F_OK));

  printf("no preference, a cover choice from the boot arguments or sysctl: left alone and shown\n");
  kernel(0, 1, 1);
  new_run();
  CHECK(is(0, 1, 1));
  CHECK(!strcmp(ask("get", NULL, NULL, 0, "LidCloseOnBattery"), "displayOff"));
  CHECK(!strcmp(ask("get", NULL, NULL, 0, "LidCloseOnPower"), "sleep"));
  CHECK(cmd_check() == 0);

  printf("no preference, automatic brightness switched off with a tool: left off\n");
  light("0\n");
  apply("change notification");
  CHECK(lit() == 0 && !strcmp(ask("get", NULL, NULL, 0, "AutomaticBrightness"), "off"));

  printf("one choice made: only that one is stored and only that one changes\n");
  CHECK(!strcmp(ask("set", "LidCloseOnBattery", "sleep", 0, "LidCloseOnBattery"), "sleep"));
  CHECK(is(1, 1, 1) && lit() == 0);
  CHECK(!strcmp(stored("LidCloseOnBattery"), "sleep"));
  CHECK(!*stored("LidCloseOnPower") && !*stored("PowerKeyShortPress") && !*stored("AutomaticBrightness") && !*stored("ChargeLimit"));
  CHECK(cmd_set("PowerKeyShortPress", "sleep") == 0 && is(1, 1, 0) && !*stored("LidCloseOnPower"));

  printf("explicit choices win over whatever the kernel holds, at every start\n");
  prefs(KEY("LidCloseOnBattery", "displayOff") KEY("LidCloseOnPower", "sleep") KEY("PowerKeyShortPress", "sleep")
        KEY("AutomaticBrightness", "off"));
  for (int i = 0; i < 2; ++i) {
    kernel(1, 0, 0);
    light("1\n");
    new_run();
    CHECK(is(0, 1, 0) && lit() == 0);
  }

  printf("a choice taken out while the daemon runs: its default comes back\n");
  prefs(KEY("PowerKeyShortPress", "sleep"));
  apply("plist changed");
  CHECK(is(1, 0, 0) && lit() == 1);
  prefs(NULL);
  apply("plist changed");
  CHECK(is(1, 0, 1));

  printf("a store from another release: an unknown value and unknown keys survive a change of another key\n");
  prefs(KEY("LidCloseOnPower", "hibernate") KEY("LidOpen", "wake") KEY("PowerKeyShortPress", "sleep"));
  kernel(1, 0, 0);
  new_run();
  CHECK(is(1, 0, 0));
  ask("set", "LidCloseOnBattery", "displayOff", 0, "LidCloseOnBattery");
  CHECK(!strcmp(stored("LidCloseOnPower"), "hibernate") && !strcmp(stored("LidOpen"), "wake") && is(0, 0, 0));

  printf("a store of the old daemon (every key written): all of it still applies\n");
  prefs(KEY("LidCloseOnBattery", "displayOff") KEY("LidCloseOnPower", "displayOff") KEY("PowerKeyShortPress", "displayOff")
        KEY("AutomaticBrightness", "on") KEY("ChargeLimit", "off"));
  kernel(1, 1, 0);
  light("0\n");
  new_run();
  CHECK(is(0, 0, 1) && lit() == 1);

  printf("the reserved boot targets stay reserved, other users stay out\n");
  sysctl_set(PS_BF_SYSCTL, 0);
  CHECK(strstr(ask("bootflag-set", NULL, "9", 0, "error"), "reserved") && strstr(ask("bootflag-set", NULL, "10", 0, "error"), "reserved"));
  int byte = -1;
  CHECK(!sysctl_get(PS_BF_SYSCTL, &byte) && byte == 0);
  CHECK(strstr(ask("set", "LidCloseOnBattery", "sleep", (uid_t)-2, "error"), "not allowed") && is(0, 0, 1));

  struct ps_charge_state charge;
  CHECK(!charge_state_read(&charge) && charge.revision == 1);   // no charging transaction in any of this
  CHECK(gMock.registry_writes == 0);
  printf("%d of %d checks passed\n", checks - failures, checks);
  return failures != 0;
}
