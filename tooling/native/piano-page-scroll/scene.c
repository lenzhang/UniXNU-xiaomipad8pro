// SPDX-License-Identifier: GPL-2.0-or-later
// What page-scroll.sh needs from the window server, as the user at the screen.
//   scene hold W H HZ      the display at that size (points) and rate until standard input ends; then the size from before, whatever ended
//   scene spot PID OTHER   a place in PID's largest window that no window of OTHER in front of it covers: "X TOP BOTTOM free|covered" in
//                          the touch screen's pixels; then every ordinary window, front to back: process, x, y, width, height
#include <ApplicationServices/ApplicationServices.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { kPanelWidth = 3200, kPanelHeight = 2136, kMost = 64 };

static void say(const char *what, CGDisplayModeRef m)
{
  printf("%s %zux%zu, %zux%zu pixels, %.0f Hz\n", what, CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m), CGDisplayModeGetPixelWidth(m),
         CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m));
  fflush(stdout);
}

static CGError turn(CGDirectDisplayID d, CGDisplayModeRef m)
{
  CGDisplayConfigRef c;
  CGError e = CGBeginDisplayConfiguration(&c);
  if (e) return e;
  e = CGConfigureDisplayWithDisplayMode(c, d, m, NULL);
  if (e) { CGCancelDisplayConfiguration(c); return e; }
  return CGCompleteDisplayConfiguration(c, kCGConfigureForSession);
}

static int hold(size_t w, size_t h, int hz)
{
  signal(SIGHUP, SIG_IGN); signal(SIGINT, SIG_IGN); signal(SIGTERM, SIG_IGN); signal(SIGPIPE, SIG_IGN);
  const CGDirectDisplayID d = CGMainDisplayID();
  const CGDisplayModeRef before = CGDisplayCopyDisplayMode(d);
  if (!before) { puts("no display"); return 1; }
  say("before", before);
  const void *k[] = {kCGDisplayShowDuplicateLowResolutionModes}, *v[] = {kCFBooleanTrue};
  CFDictionaryRef all = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, all);
  CGDisplayModeRef want = NULL;
  for (CFIndex i = 0; modes && i < CFArrayGetCount(modes) && !want; i++) {
    CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
    if (CGDisplayModeGetWidth(m) == w && CGDisplayModeGetHeight(m) == h && CGDisplayModeGetPixelWidth(m) > w &&
        (int)(CGDisplayModeGetRefreshRate(m) + .5) == hz) want = m;
  }
  if (!want) { puts("no such size"); return 1; }
  const CGError e = turn(d, want);
  if (e) { printf("refused: %d\n", e); return 1; }
  const CGDisplayModeRef now = CGDisplayCopyDisplayMode(d);
  if (now) say("now", now);
  char c[64];
  while (read(0, c, sizeof c) > 0) {}
  return turn(d, before) != 0;
}

typedef struct { int pid; CGRect at; } Window;

static int number(CFDictionaryRef w, CFStringRef key)
{
  int n = -1;
  CFNumberRef v = CFDictionaryGetValue(w, key);
  if (v) CFNumberGetValue(v, kCFNumberIntType, &n);
  return n;
}

static int spot(int page, int other)
{
  const CGRect screen = CGDisplayBounds(CGMainDisplayID());
  CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
  if (!list || screen.size.width <= 0) { puts("no windows"); return 1; }
  Window all[kMost];
  int n = 0, mine = -1;
  for (CFIndex i = 0; i < CFArrayGetCount(list) && n < kMost; i++) {
    CFDictionaryRef w = CFArrayGetValueAtIndex(list, i), b = CFDictionaryGetValue(w, kCGWindowBounds);
    CGRect r;
    if (number(w, kCGWindowLayer) != 0 || !b || !CGRectMakeWithDictionaryRepresentation(b, &r)) continue;
    r = CGRectIntersection(r, screen);
    if (CGRectIsEmpty(r)) continue;
    all[n] = (Window){number(w, kCGWindowOwnerPID), r};
    if (all[n].pid == page && (mine < 0 || r.size.width * r.size.height > all[mine].at.size.width * all[mine].at.size.height)) mine = n;
    n++;
  }
  if (mine < 0) { puts("no page window"); return 1; }
  const CGRect p = all[mine].at;
  // The free strips left and right of OTHER's window: the right one if a finger has room in it (a sidebar would be left).
  double left = CGRectGetMinX(p), right = CGRectGetMaxX(p);
  const char *how = "free";
  for (int i = 0; i < mine; i++) if (all[i].pid == other && CGRectIntersectsRect(all[i].at, p)) {
    const double l = CGRectGetMinX(all[i].at) - CGRectGetMinX(p), r = CGRectGetMaxX(p) - CGRectGetMaxX(all[i].at);
    if (l < 60 && r < 60) how = "covered";
    else if (r < 120 && l > r) right = CGRectGetMinX(all[i].at);
    else left = CGRectGetMaxX(all[i].at);
    break;   // the front one of them
  }
  const double sx = kPanelWidth / screen.size.width, sy = kPanelHeight / screen.size.height, x = (left + right) / 2 - screen.origin.x;
  const double top = CGRectGetMinY(p) - screen.origin.y, high = p.size.height;
  printf("%d %d %d %s\n", (int)(x * sx), (int)((top + high * .3) * sy), (int)((top + high * .85) * sy), how);
  for (int i = 0; i < n; i++)
    printf("%d %.0f %.0f %.0f %.0f\n", all[i].pid, all[i].at.origin.x, all[i].at.origin.y, all[i].at.size.width, all[i].at.size.height);
  return 0;
}

int main(int c, char **v)
{
  if (c == 5 && !strcmp(v[1], "hold")) return hold(strtoul(v[2], NULL, 10), strtoul(v[3], NULL, 10), atoi(v[4]));
  if (c == 4 && !strcmp(v[1], "spot")) return spot(atoi(v[2]), atoi(v[3]));
  fputs("scene hold W H HZ | scene spot PID OTHER\n", stderr);
  return 2;
}
