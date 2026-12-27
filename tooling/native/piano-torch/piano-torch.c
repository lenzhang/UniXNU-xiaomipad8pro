// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Upstream portions above, local portions below. See UPSTREAM.
// SPDX-License-Identifier: GPL-2.0-or-later
// piano-torch: the rear torch from the tablet's macOS. Talks to the PianoTorch kext through its IORegistry properties; the kext
// checks the caller is root or the console user and does every hardware check itself (limits, read-back, time limit, the module's faults).
//   piano-torch on [MA [SECONDS]]   on at MA mA (default: 400 mA total) for SECONDS s (default: until turned off)
//   piano-torch off
//   piano-torch toggle
//   piano-torch status              (also without arguments)
// Exit status 0 when the state after the request is the one asked for, 1 otherwise, 2 on a usage error or no PianoTorch service.
// Build on the Mac (arm64, ad-hoc signed by the linker):
//   cc -O2 -Wall -Wextra -o piano-torch piano-torch.c -framework IOKit -framework CoreFoundation
#include <CoreFoundation/CoreFoundation.h>
#include "piano-torch-client.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "piano-torch-args.h"

static int property(io_service_t s, const char *key, char *out, size_t size)
{
  CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
  CFTypeRef v = IORegistryEntryCreateCFProperty(s, k, kCFAllocatorDefault, 0);
  CFRelease(k);
  out[0] = 0;
  if (!v) return 0;
  int ok = 0;
  if (CFGetTypeID(v) == CFStringGetTypeID()) ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)size, kCFStringEncodingUTF8);
  else if (CFGetTypeID(v) == CFBooleanGetTypeID()) ok = snprintf(out, size, "%s", CFBooleanGetValue((CFBooleanRef)v) ? "true" : "false") > 0;
  else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
    long long n = 0;
    CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n);
    ok = snprintf(out, size, "%lld", n) > 0;
  }
  CFRelease(v);
  return ok;
}

static int lit(io_service_t s)
{
  char v[16];
  return property(s, "piano-torch-lit", v, sizeof v) && strcmp(v, "true") == 0;
}

static int reached(io_service_t s, int want, long long ma)
{
  if (lit(s) != want) return 0;
  // A level change starts with lit already true. Wait for the two 5 mA steps to read back.
  if (want) return pianoTorchLevel(s) == (ma < 0 ? 400 : ma < 10 ? 10 : ma / 10 * 10);
  char state[160];
  return property(s, "piano-torch-state", state, sizeof state) &&
         (strcmp(state, "off") == 0 || strncmp(state, "off (", 5) == 0);
}

static void show(io_service_t s)
{
  char level[16], state[160], survey[240];
  property(s, "piano-torch", level, sizeof level);
  property(s, "piano-torch-state", state, sizeof state);
  property(s, "piano-torch-survey", survey, sizeof survey);
  printf("level %s: %s\n", level[0] ? level : "?", state[0] ? state : "(no state yet)");
  if (survey[0]) printf("survey: %s\n", survey);
}

int main(int argc, char **argv)
{
  const char *prog = torch_program_name(argc > 0 ? argv[0] : NULL);
  struct arguments args;
  if (!parse_arguments(argc, argv, &args)) {
    fprintf(stderr, "usage: %s [on [MA [SECONDS]] | off | toggle | status]\n", prog);
    return 2;
  }
  io_service_t s = pianoTorchOpen();
  if (!s) {
    fprintf(stderr, "%s: no PianoTorch service\n", prog);
    return 2;
  }
  const int want = args.command == STATUS ? -1 : args.command == TOGGLE ? !lit(s) : args.command == ON;
  if (want >= 0) {
    const kern_return_t r = pianoTorchSet(s, want ? args.ma : 0, args.seconds);
    if (r != KERN_SUCCESS) {
      fprintf(stderr, "%s: the kext refused the request: %#x%s\n", prog, r,
              r == kIOReturnNotPrivileged ? " (only root and the console user control it)"
              : r == kIOReturnUnsupported ? " (piano-torch=1: read-only)"
              : r == kIOReturnNotReady ? " (control is not up: see the status)" : "");
      IOObjectRelease(s);
      return 1;
    }
    for (int i = 0; i < 20 && !reached(s, want, args.ma); ++i) usleep(100000);
  }
  show(s);
  const int ok = want < 0 || reached(s, want, args.ma);
  IOObjectRelease(s);
  return ok ? 0 : 1;
}
