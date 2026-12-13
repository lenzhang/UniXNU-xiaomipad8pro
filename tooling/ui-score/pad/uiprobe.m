// SPDX-License-Identifier: MIT
// uiprobe: the pad-side helper of tooling/ui-score (desktop UI usability scorecard). Read-only towards the system: it reads
// clocks, the pointer position and the on-screen window list, and starts apps through /usr/bin/open (never AppleScript).
//
//   uiprobe clock                 "mach_us wall_us"  (mach_us is the flip ring's clock: mach_absolute_time in microseconds)
//   uiprobe clockd                one "mach_us wall_us" line per stdin line (host clock alignment over one ssh session)
//   uiprobe mouse                 "x y" pointer location in global points
//   uiprobe screen                "x y w h scale" of the main display in points
//   uiprobe wins OWNER            "pid x y w h layer" of OWNER's on-screen windows (no titles)
//   OWNER is a bundle identifier (contains a dot: matched by the pids of its running instances, so localized window owner
//   names do not matter) or a window owner name.
//   uiprobe front                 "pid owner" of the frontmost on-screen layer-0 window
//   uiprobe session               "locked=0|1 oncons=0|1 user=NAME" of the GUI session (CGSessionCopyCurrentDictionary)
//   uiprobe launch OWNER TIMEOUT_MS -- OPEN-ARGS...
//                                 runs /usr/bin/open OPEN-ARGS, then polls the window list every 5 ms until OWNER has an
//                                 on-screen layer-0 window of at least 200x150 points:
//                                 "launch owner=OWNER t0_mach_us=.. open_ms=.. pid_ms=.. window_ms=.. pid=.. result=ok|timeout"
//   uiprobe waitwin OWNER TIMEOUT_MS   the same poll without starting anything
//
// Must run in the console user's GUI session (launchctl asuser) for the window list and the pointer.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <Foundation/Foundation.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static uint64_t machUs(void)
{
  static mach_timebase_info_data_t tb;
  if (!tb.denom) mach_timebase_info(&tb);
  return (uint64_t)((__uint128_t)mach_absolute_time() * tb.numer / tb.denom / 1000u);
}

static uint64_t wallUs(void)
{
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return (uint64_t)tv.tv_sec * 1000000u + (uint64_t)tv.tv_usec;
}

typedef struct {
  int found;
  int pid;
  CGRect bounds;
} WinHit;

static int numberInt(CFDictionaryRef d, CFStringRef key, int fallback)
{
  CFNumberRef n = CFDictionaryGetValue(d, key);
  int v = fallback;
  if (n) CFNumberGetValue(n, kCFNumberIntType, &v);
  return v;
}

// Calls fn for each on-screen window (owner name, pid, layer, bounds); stops when fn returns 1.
static void eachWindow(int (^fn)(NSString *owner, int pid, int layer, CGRect bounds))
{
  CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
  if (!list) return;
  for (CFIndex i = 0; i < CFArrayGetCount(list); ++i) {
    CFDictionaryRef w = CFArrayGetValueAtIndex(list, i);
    CFStringRef ownerRef = CFDictionaryGetValue(w, kCGWindowOwnerName);
    NSString *owner = ownerRef ? (__bridge NSString *)ownerRef : @"";
    CGRect b = CGRectZero;
    CFDictionaryRef bd = CFDictionaryGetValue(w, kCGWindowBounds);
    if (bd) CGRectMakeWithDictionaryRepresentation(bd, &b);
    if (fn(owner, numberInt(w, kCGWindowOwnerPID, 0), numberInt(w, kCGWindowLayer, 0), b)) break;
  }
  CFRelease(list);
}

// The owner key: a bundle identifier (its running pids) or a window owner name.
static int ownerMatches(NSString *key, NSString *owner, int pid)
{
  if ([key rangeOfString:@"."].location == NSNotFound) return [owner isEqualToString:key];
  for (NSRunningApplication *app in [NSRunningApplication runningApplicationsWithBundleIdentifier:key])
    if (app.processIdentifier == pid) return 1;
  return 0;
}

static WinHit findWindow(NSString *owner)
{
  __block WinHit hit = {0, 0, CGRectZero};
  eachWindow(^int(NSString *o, int pid, int layer, CGRect b) {
    if (layer == 0 && b.size.width >= 200 && b.size.height >= 150 && ownerMatches(owner, o, pid)) {
      hit.found = 1;
      hit.pid = pid;
      hit.bounds = b;
      return 1;
    }
    return 0;
  });
  return hit;
}

static int ownerHasProcess(NSString *owner)
{
  if ([owner rangeOfString:@"."].location != NSNotFound) {
    NSArray<NSRunningApplication *> *apps = [NSRunningApplication runningApplicationsWithBundleIdentifier:owner];
    return apps.count ? apps.firstObject.processIdentifier : 0;
  }
  __block int pid = 0;
  eachWindow(^int(NSString *o, int p, int layer, CGRect b) {
    (void)layer;
    (void)b;
    if ([o isEqualToString:owner]) {
      pid = p;
      return 1;
    }
    return 0;
  });
  return pid;
}

static int pollWindow(NSString *owner, uint64_t t0, uint64_t timeoutMs, const char *openMs)
{
  uint64_t pidAt = 0;
  for (;;) {
    const uint64_t now = machUs();
    if (!pidAt && ownerHasProcess(owner)) pidAt = now;
    WinHit h = findWindow(owner);
    if (h.found) {
      printf("launch owner=%s t0_mach_us=%llu open_ms=%s pid_ms=%.1f window_ms=%.1f t1_mach_us=%llu pid=%d result=ok\n", owner.UTF8String,
             (unsigned long long)t0, openMs, pidAt ? (pidAt - t0) / 1000.0 : (now - t0) / 1000.0, (now - t0) / 1000.0,
             (unsigned long long)now, h.pid);
      return 0;
    }
    if (now - t0 > timeoutMs * 1000u) {
      printf("launch owner=%s t0_mach_us=%llu open_ms=%s pid_ms=%.1f window_ms=-1 t1_mach_us=%llu pid=0 result=timeout\n", owner.UTF8String,
             (unsigned long long)t0, openMs, pidAt ? (pidAt - t0) / 1000.0 : -1.0, (unsigned long long)now);
      return 3;
    }
    usleep(5000);
  }
}

int main(int argc, char **argv)
{
  @autoreleasepool {
    if (argc < 2) {
      fprintf(stderr, "usage: uiprobe clock|clockd|mouse|screen|wins OWNER|front|launch OWNER TIMEOUT_MS -- ARGS|waitwin OWNER TIMEOUT_MS\n");
      return 2;
    }
    const char *cmd = argv[1];
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(cmd, "clock")) {
      printf("%llu %llu\n", (unsigned long long)machUs(), (unsigned long long)wallUs());
      return 0;
    }
    if (!strcmp(cmd, "clockd")) {
      char line[64];
      while (fgets(line, sizeof line, stdin)) {
        if (line[0] == 'q') break;
        printf("%llu %llu\n", (unsigned long long)machUs(), (unsigned long long)wallUs());
        fflush(stdout);
      }
      return 0;
    }
    if (!strcmp(cmd, "mouse")) {
      CGEventRef e = CGEventCreate(NULL);
      if (!e) return 1;
      CGPoint p = CGEventGetLocation(e);
      CFRelease(e);
      printf("%.1f %.1f\n", p.x, p.y);
      return 0;
    }
    if (!strcmp(cmd, "screen")) {
      CGDirectDisplayID d = CGMainDisplayID();
      CGRect b = CGDisplayBounds(d);
      size_t pw = CGDisplayPixelsWide(d);
      CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
      double hz = m ? CGDisplayModeGetRefreshRate(m) : 0;
      size_t mpw = m ? CGDisplayModeGetPixelWidth(m) : pw;
      if (m) CGDisplayModeRelease(m);
      printf("%.0f %.0f %.0f %.0f %.2f %.3f\n", b.origin.x, b.origin.y, b.size.width, b.size.height,
             b.size.width > 0 ? (double)mpw / b.size.width : 0, hz);
      return 0;
    }
    if (!strcmp(cmd, "wins") && argc >= 3) {
      NSString *owner = [NSString stringWithUTF8String:argv[2]];
      eachWindow(^int(NSString *o, int pid, int layer, CGRect b) {
        if (ownerMatches(owner, o, pid))
          printf("%d %.0f %.0f %.0f %.0f %d\n", pid, b.origin.x, b.origin.y, b.size.width, b.size.height, layer);
        return 0;
      });
      return 0;
    }
    if (!strcmp(cmd, "session")) {
      CFDictionaryRef d = CGSessionCopyCurrentDictionary();
      if (!d) {
        printf("locked=-1 oncons=-1 user=none\n");
        return 1;
      }
      NSDictionary *nd = (__bridge NSDictionary *)d;
      NSNumber *locked = nd[@"CGSSessionScreenIsLocked"];
      NSNumber *oncons = nd[(__bridge NSString *)kCGSessionOnConsoleKey];
      NSString *user = nd[(__bridge NSString *)kCGSessionUserNameKey];
      printf("locked=%d oncons=%d user=%s\n", locked.intValue, oncons.intValue, user ? user.UTF8String : "none");
      CFRelease(d);
      return 0;
    }
    if (!strcmp(cmd, "front")) {
      eachWindow(^int(NSString *o, int pid, int layer, CGRect b) {
        if (layer == 0 && b.size.width >= 100) {
          printf("%d %s\n", pid, o.UTF8String);
          return 1;
        }
        return 0;
      });
      return 0;
    }
    if (!strcmp(cmd, "waitwin") && argc >= 4) {
      return pollWindow([NSString stringWithUTF8String:argv[2]], machUs(), strtoull(argv[3], NULL, 10), "0");
    }
    if (!strcmp(cmd, "launch") && argc >= 6 && !strcmp(argv[4], "--")) {
      NSString *owner = [NSString stringWithUTF8String:argv[2]];
      const uint64_t timeoutMs = strtoull(argv[3], NULL, 10);
      const int n = argc - 5;
      char **args = calloc((size_t)n + 2, sizeof(char *));
      args[0] = "/usr/bin/open";
      for (int i = 0; i < n; ++i) args[i + 1] = argv[5 + i];
      const uint64_t t0 = machUs();
      pid_t child = 0;
      if (posix_spawn(&child, "/usr/bin/open", NULL, NULL, args, environ) != 0) {
        printf("launch owner=%s result=spawn-failed\n", owner.UTF8String);
        return 1;
      }
      int status = 0;
      waitpid(child, &status, 0);
      char openMs[32];
      snprintf(openMs, sizeof openMs, "%.1f", (machUs() - t0) / 1000.0);
      free(args);
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("launch owner=%s t0_mach_us=%llu open_ms=%s result=open-failed status=%d\n", owner.UTF8String, (unsigned long long)t0,
               openMs, status);
        return 1;
      }
      return pollWindow(owner, t0, timeoutMs, openMs);
    }
    fprintf(stderr, "uiprobe: bad command\n");
    return 2;
  }
}
