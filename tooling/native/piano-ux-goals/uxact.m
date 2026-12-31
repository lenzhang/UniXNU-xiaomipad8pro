// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// uxact: the half of piano-ux-goals (README.md) that works in the user's session: it opens apps and windows of its own, sends scroll,
// click and key events, and prints when (marks for uxtrace, mach_absolute_time in ms). It never reads a window's name or contents.
// What it opened it closes, also on SIGTERM. An app of the list that is open already is asked to quit when no window of it says that it
// holds unsaved work; its path goes out as "R PATH", and the script opens it again at the end.
//   uxact check                                   may it send events, is the screen locked, the panel's rate
//   uxact apps LABEL=APP-PATH ...                 each started twice (LABEL finder: a folder, a new Finder window)
//   uxact scroll LABEL APP-PATH FILE|- SPEED RANGE SECONDS    SPEED points an event, 120 events a second; RANGE points to scroll in.
//                                                 SPEED 0: the window stays open so long and nothing is sent (piano-energy's still page)
//   uxact animations ROUNDS
//   uxact menus ROUNDS FOLDER
//   uxact touch SECONDS [finger]                  a window that changes its colour at each touch
//   uxact pointer SAMPLES                         the same window with posted clicks: the way without the touch driver
//   uxact unlock SECONDS                          waits for somebody to unlock the screen
// Events need the entitlement in uxact.entitlements (the file's CDHash in the trust cache) or an Accessibility grant.
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread/qos.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/proc_info.h>
#include <time.h>
#include <unistd.h>

extern AXError _AXUIElementGetWindow(AXUIElementRef, CGWindowID *) __attribute__((weak_import));

static double nowMs(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static void sleepMs(double ms) { if (ms > 0) usleep((useconds_t)(ms * 1000)); }
static void markAt(double t, const char *verb, const char *label, const char *text)
{
    printf("M %.3f %s %s %s\n", t, verb, label, text);
    fflush(stdout);
}
static void mark(const char *verb, const char *label) { markAt(nowMs(), verb, label, ""); }
static void voided(const char *label, const char *format, ...)
{
    char why[90];
    va_list ap;
    va_start(ap, format);
    vsnprintf(why, sizeof why, format, ap);
    va_end(ap);
    printf("V %s %s\n", label, why);
    fflush(stdout);
}

// ---- windows

typedef struct { CGWindowID id; pid_t pid; int layer; CGRect at; } Win;
typedef struct { Win w[512]; int n; } Wins;

static int number(CFDictionaryRef d, CFStringRef key)
{
    int v = 0;
    CFNumberRef n = CFDictionaryGetValue(d, key);
    if (n) CFNumberGetValue(n, kCFNumberIntType, &v);
    return v;
}

static void listWindows(Wins *out)
{
    out->n = 0;
    CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID);
    for (CFIndex i = 0; list && i < CFArrayGetCount(list) && out->n < 512; i++) {
        CFDictionaryRef d = CFArrayGetValueAtIndex(list, i), b = CFDictionaryGetValue(d, kCGWindowBounds);
        Win w = {(CGWindowID)number(d, kCGWindowNumber), number(d, kCGWindowOwnerPID), number(d, kCGWindowLayer), CGRectZero};
        if (b) CGRectMakeWithDictionaryRepresentation(b, &w.at);
        out->w[out->n++] = w;
    }
    if (list) CFRelease(list);
}

static BOOL has(const Wins *l, CGWindowID id)
{
    for (int i = 0; i < l->n; i++) if (l->w[i].id == id) return YES;
    return NO;
}

// The first window that was not there before, of this process (0: any), at a layer from..to and at least w x h. t: when it was seen.
static BOOL newWindow(const Wins *before, pid_t pid, int from, int to, double w, double h, double ms, Win *out, double *t)
{
    static Wins now;
    const double end = nowMs() + ms;
    do {
        listWindows(&now);
        const double at = nowMs();
        for (int i = 0; i < now.n; i++) {
            const Win *x = &now.w[i];
            if (x->layer < from || x->layer > to || x->at.size.width < w || x->at.size.height < h || (pid && x->pid != pid) || has(before, x->id)) continue;
            *out = *x;
            *t = at;
            return YES;
        }
        sleepMs(4);
    } while (nowMs() < end);
    return NO;
}

static BOOL waitGone(CGWindowID id, double ms)
{
    static Wins now;
    const double end = nowMs() + ms;
    do {
        listWindows(&now);
        if (!has(&now, id)) return YES;
        sleepMs(20);
    } while (nowMs() < end);
    return NO;
}

// ---- processes

// The newest process whose path ends like this and that started at `since` (epoch seconds) or later.
static pid_t findPid(const char *end, double since)
{
    static pid_t pids[8192];
    const int n = proc_listallpids(pids, sizeof pids);
    pid_t best = 0;
    double newest = since;
    for (int i = 0; i < n && i < 8192; i++) {
        char p[PROC_PIDPATHINFO_MAXSIZE];
        struct proc_bsdinfo bi;
        if (pids[i] <= 0 || proc_pidpath(pids[i], p, sizeof p) <= 0 || strlen(p) < strlen(end) || strcmp(p + strlen(p) - strlen(end), end)) continue;
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &bi, sizeof bi) != (int)sizeof bi) continue;
        const double start = (double)bi.pbi_start_tvsec + (double)bi.pbi_start_tvusec / 1e6;
        if (start >= newest) { best = pids[i]; newest = start; }
    }
    return best;
}

static double epoch(void) { return NSDate.date.timeIntervalSince1970; }
// "/Safari.app/Contents/MacOS/Safari": the folder before it is another one for a process from a cryptex.
static const char *executable(NSString *app)
{
    NSString *name = [NSBundle bundleWithPath:app].executablePath.lastPathComponent;
    return name ? strdup([NSString stringWithFormat:@"/%@/Contents/MacOS/%@", app.lastPathComponent, name].fileSystemRepresentation) : NULL;
}

static pid_t gStarted[16];      // what has to be quit again
static CGPoint gPointer;
static BOOL gPointerMoved;

static void started(pid_t pid) { for (int i = 0; i < 16; i++) if (!gStarted[i]) { gStarted[i] = pid; return; } }
static BOOL alive(pid_t pid) { return kill(pid, 0) == 0; }

// Asks as Command-Q does; SIGTERM when a sheet of the app refuses. NO: it still runs.
static BOOL quit(pid_t pid)
{
    [[NSRunningApplication runningApplicationWithProcessIdentifier:pid] terminate];
    for (int i = 0; i < 100 && alive(pid); i++) sleepMs(50);
    if (alive(pid)) kill(pid, SIGTERM);
    for (int i = 0; i < 60 && alive(pid); i++) sleepMs(50);
    const BOOL gone = !alive(pid);
    for (int i = 0; i < 16; i++) if (gStarted[i] == pid) gStarted[i] = 0;
    return gone;
}

static void cleanup(void)
{
    for (int i = 0; i < 16; i++) if (gStarted[i]) kill(gStarted[i], SIGTERM);
    if (gPointerMoved) CGWarpMouseCursorPosition(gPointer);
}

// ---- Accessibility: only positions, window ids, scroll bars and whether a window is edited

static id ax(id element, CFStringRef name)
{
    CFTypeRef v = NULL;
    if (!element || AXUIElementCopyAttributeValue((__bridge AXUIElementRef)element, name, &v) != kAXErrorSuccess) return nil;
    return CFBridgingRelease(v);
}
static id axApp(pid_t pid, float timeout)
{
    id app = CFBridgingRelease(AXUIElementCreateApplication(pid));
    AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)app, timeout);
    return app;
}
static id axWindow(pid_t pid, CGWindowID id_)
{
    for (id w in ax(axApp(pid, 1), kAXWindowsAttribute)) {
        CGWindowID n = 0;
        if (_AXUIElementGetWindow && !_AXUIElementGetWindow((__bridge AXUIElementRef)w, &n) && n == id_) return w;
    }
    return nil;
}

// Does this test run in that process, as in Terminal?
static BOOL runsUs(pid_t pid)
{
    struct proc_bsdinfo bi;
    for (pid_t p = getppid(); p > 1; p = (pid_t)bi.pbi_ppid) {
        if (p == pid) return YES;
        if (proc_pidinfo(p, PROC_PIDTBSDINFO, 0, &bi, sizeof bi) != (int)sizeof bi) break;
    }
    return NO;
}

// Unsaved work in a window: AppKit says so at the window's close button (the dot in it).
static BOOL edited(pid_t pid)
{
    for (id w in ax(axApp(pid, 1.5), kAXWindowsAttribute))
        if ([ax(w, CFSTR("AXEdited")) boolValue] || [ax(ax(w, kAXCloseButtonAttribute), CFSTR("AXEdited")) boolValue]) return YES;
    return NO;
}

// An app that is open already: asked to quit, never forced. NO: the scene is VOID.
static BOOL makeRoom(const char *label, NSString *path, const char *exec)
{
    const pid_t pid = findPid(exec, 0);
    if (!pid) return YES;
    if (runsUs(pid)) { voided(label, "this test runs in that app"); return NO; }
    if (!AXIsProcessTrusted()) { voided(label, "the app is open, maybe with unsaved work (--trust can tell): quit it first"); return NO; }
    if (edited(pid)) { voided(label, "the app is open with unsaved work"); return NO; }
    printf("R %s\n", path.fileSystemRepresentation);
    fflush(stdout);
    [[NSRunningApplication runningApplicationWithProcessIdentifier:pid] terminate];
    for (int i = 0; i < 200 && alive(pid); i++) sleepMs(50);
    if (alive(pid)) { voided(label, "the app is open and did not quit when it was asked"); return NO; }
    markAt(nowMs(), "note", label, "it was open and was quit for this");
    return YES;
}

static void openWith(NSString *app, NSString *file)
{
    NSWorkspaceOpenConfiguration *how = [NSWorkspaceOpenConfiguration configuration];
    how.addsToRecentItems = NO;
    NSURL *url = [NSURL fileURLWithPath:app];
    if (file) [NSWorkspace.sharedWorkspace openURLs:@[[NSURL fileURLWithPath:file]] withApplicationAtURL:url configuration:how completionHandler:nil];
    else [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:how completionHandler:nil];
}

// ---- events

static void movePointer(CGPoint p)
{
    if (!gPointerMoved) {
        CGEventRef e = CGEventCreate(NULL);
        gPointer = CGEventGetLocation(e);
        CFRelease(e);
        gPointerMoved = YES;
    }
    CGWarpMouseCursorPosition(p);
    CGAssociateMouseAndMouseCursorPosition(true);
}

static double mouse(CGEventType type, CGPoint p, CGMouseButton button)
{
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, button);
    const double t = nowMs();
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
    return t;
}

static void key(CGKeyCode code, CGEventFlags flags)
{
    for (int down = 1; down >= 0; down--) {
        CGEventRef e = CGEventCreateKeyboardEvent(NULL, code, down);
        CGEventSetFlags(e, flags);
        CGEventPost(kCGHIDEventTap, e);
        CFRelease(e);
        sleepMs(20);
    }
}

static void waitUntil(double ms)
{
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    mach_wait_until((uint64_t)(ms * 1e6 * tb.denom / tb.numer));
}

// How far the content under p is scrolled, 0..1; -1: nothing there says so.
static double scrolled(pid_t pid, CGPoint p)
{
    AXUIElementRef found = NULL;
    id app = axApp(pid, 1);
    if (AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)app, (float)p.x, (float)p.y, &found)) return -1;
    id node = CFBridgingRelease(found);
    for (int i = 0; node && i < 40; i++, node = ax(node, kAXParentAttribute)) {
        id value = ax(ax(node, kAXVerticalScrollBarAttribute), kAXValueAttribute);
        if ([value isKindOfClass:NSNumber.class]) return [value doubleValue];
    }
    return -1;
}

// Closes one Finder window of ours: Command-W, and only while that window has the focus.
static void closeFinderWindow(pid_t finder, CGWindowID id_)
{
    CGWindowID focus = 0;
    id w = axWindow(finder, id_), front = ax(axApp(finder, 1), kAXFocusedWindowAttribute);
    if (w && _AXUIElementGetWindow && front) _AXUIElementGetWindow((__bridge AXUIElementRef)front, &focus);
    if (focus == id_ && NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == finder) key(13, kCGEventFlagMaskCommand);
    else if (w) {
        id button = ax(w, kAXCloseButtonAttribute);
        if (button) AXUIElementPerformAction((__bridge AXUIElementRef)button, kAXPressAction);
    }
    if (!waitGone(id_, 2500)) voided("left-open", "one Finder window of the test folder could not be closed");
}

// ---- app start

// When the app's main thread answers again after its window: requests every 20 ms for a second; the end of the last slow one.
static void markInput(const char *label, pid_t pid)
{
    if (!AXIsProcessTrusted()) return;
    id app = axApp(pid, 1.5);
    double ready = 0;
    const double end = nowMs() + 1000;
    while (nowMs() < end) {
        const double t = nowMs();
        const BOOL ok = ax(app, kAXRoleAttribute) != nil;
        const double took = nowMs() - t;
        if (ok && (!ready || took > 50)) ready = nowMs();
        sleepMs(20 - took);
    }
    if (ready) markAt(ready, "input", label, "");
}

// The processor time all processes together took since the start, in seconds.
static double busySeconds(void)
{
    host_cpu_load_info_data_t v;
    mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&v, &n)) return 0;
    return (double)((uint64_t)v.cpu_ticks[CPU_STATE_USER] + v.cpu_ticks[CPU_STATE_SYSTEM] + v.cpu_ticks[CPU_STATE_NICE]) / (double)sysconf(_SC_CLK_TCK);
}

// What the start cost until the window: is the app itself at work, does it wait, or are others in its way?
static void markCost(const char *label, pid_t pid, double busyBefore)
{
    struct rusage_info_v4 r;
    static mach_timebase_info_data_t tb;
    char text[200];
    const double all = busySeconds() - busyBefore;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&r)) return;
    if (!tb.denom) mach_timebase_info(&tb);
    const double own = (double)(r.ri_user_time + r.ri_system_time) * tb.numer / tb.denom / 1e9;
    int n = snprintf(text, sizeof text, "the app used %.2f s of processor time", own);
    if (own > 0 && r.ri_cycles) n += snprintf(text + n, sizeof text - (size_t)n, " at %.1f GHz", (double)r.ri_cycles / own / 1e9);
    snprintf(text + n, sizeof text - (size_t)n, " and read %.0f MB, all others used %.2f s", (double)r.ri_diskio_bytesread / 1e6, fmax(0, all - own));
    markAt(nowMs(), "cost", label, text);
}

static void startApp(const char *label, NSString *path)
{
    static Wins before;
    const char *exec = executable(path);
    if (!exec) { voided(label, "not installed"); return; }
    if (!makeRoom(label, path, exec)) return;
    for (int i = 0; i < 2; i++) {
        Win w;
        double seen;
        pid_t pid = 0;
        sleepMs(700);
        listWindows(&before);
        const double since = epoch() - 0.05, busy = busySeconds(), t = nowMs();
        markAt(t, "open", label, "");
        openWith(path, nil);
        while (!pid && nowMs() < t + 10000) { if (!(pid = findPid(exec, since))) sleepMs(4); }
        if (!pid) { voided(label, "no process within 10 s"); return; }
        started(pid);
        mark("pid", label);
        if (newWindow(&before, pid, 0, 3, 200, 200, 12000, &w, &seen)) {
            markAt(seen, "seen", label, "");
            markCost(label, pid, busy);
            markInput(label, pid);
            sleepMs(300);
        }
        if (!quit(pid)) { voided(label, "it did not quit, so there is no second start"); return; }
    }
}

static pid_t finderPid(void)
{
    return [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.finder"].firstObject.processIdentifier;
}

static void startFinder(const char *label, NSString *folder)
{
    static Wins before;
    const pid_t pid = finderPid();
    if (!pid) { voided(label, "Finder does not run"); return; }
    for (int i = 0; i < 2; i++) {
        Win w;
        double seen;
        sleepMs(700);
        listWindows(&before);
        mark("open", label);
        [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:folder]];
        if (!newWindow(&before, pid, 0, 3, 200, 200, 8000, &w, &seen)) { voided(label, "no new Finder window: it may open folders in tabs"); return; }
        markAt(seen, "seen", label, "");
        markInput(label, pid);
        closeFinderWindow(pid, w.id);
    }
}

// ---- scrolling

static double gScrolledTo, gScrollRange;

static void scrollEvent(CGPoint p, double dy, int phase, int momentum)
{
    CGEventRef e = CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 1, (int32_t)lround(-dy), 0, 0);
    CGEventSetLocation(e, p);
    CGEventSetIntegerValueField(e, kCGScrollWheelEventIsContinuous, 1);
    CGEventSetIntegerValueField(e, kCGScrollWheelEventScrollPhase, phase);
    CGEventSetIntegerValueField(e, kCGScrollWheelEventMomentumPhase, momentum);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

// One swipe: two fingers for 0.4 s, then the momentum macOS makes of it, until it moves less than 2.5 points an event. Below that not
// every refresh has something new to show, so it is not measured. label NULL: not measured at all.
static void swipe(const char *label, CGPoint p, double speed)
{
    const int fingers = 48;
    const double step = 1000.0 / 120, decay = 0.97, way = speed * (fingers - 4) + (speed - 2.5) / (1 - decay);
    const double sign = gScrolledTo + way > gScrollRange && gScrolledTo > 0 ? -1 : 1;
    double t = nowMs() + 5, v = speed;
    int i = 0;
    if (label) markAt(t, "begin", label, "");
    for (; i < fingers; i++, t += step) {
        waitUntil(t);
        scrollEvent(p, sign * speed * fmin(1, (i + 1) / 8.0), i ? 2 : 1, 0);
    }
    scrollEvent(p, 0, 4, 0);
    for (i = 0; v > 2.5; i++, v *= decay, t += step) {
        waitUntil(t);
        scrollEvent(p, sign * v, 0, i ? 2 : 1);
    }
    if (label) markAt(t, "end", label, "");
    scrollEvent(p, 0, 0, 3);
    gScrolledTo = fmax(0, gScrolledTo + sign * way);
}

static void scroll(const char *label, NSString *path, NSString *file, double speed, double range, double seconds)
{
    static Wins before;
    Win w = {0};
    double seen = 0;
    const char *exec = executable(path);
    if (speed > 0 && !CGPreflightPostEventAccess()) { voided(label, "uxact may not send events (--trust)"); return; }
    if (!exec) { voided(label, "not installed"); return; }
    const BOOL finder = [path.lastPathComponent isEqual:@"Finder.app"];
    pid_t pid = finder ? finderPid() : 0;
    if (!finder && !makeRoom(label, path, exec)) return;
    listWindows(&before);
    const double since = epoch() - 0.05, t = nowMs();
    if (finder) [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:file]];
    else openWith(path, file);
    while (!pid && nowMs() < t + 10000) { if (!(pid = findPid(exec, since))) sleepMs(20); }
    if (!pid) { voided(label, "no process within 10 s"); return; }
    if (!finder) started(pid);
    if (!newWindow(&before, pid, 0, 3, 400, 300, 12000, &w, &seen)) voided(label, "no window");
    else if (speed <= 0) { mark("begin", label); sleepMs(seconds * 1000); mark("end", label); }
    else {
        sleepMs(1800);                                        // loaded and still
        if (finder && NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier == pid) key(19, kCGEventFlagMaskCommand);   // as a list
        static Wins now;                                      // a window may still have grown
        listWindows(&now);
        for (int i = 0; i < now.n; i++) if (now.w[i].id == w.id) w.at = now.w[i].at;
        // System Settings has its long list on the left.
        const CGPoint p = CGPointMake(w.at.origin.x + (file ? w.at.size.width * 0.6 : 110), CGRectGetMidY(w.at) + 40);
        movePointer(p);
        sleepMs(500);
        gScrolledTo = 0;
        gScrollRange = range;
        const double end = nowMs() + seconds * 1000;
        while (nowMs() < end) { swipe(label, p, speed); sleepMs(150); }
        if (gScrolledTo < 100) swipe(NULL, p, speed);         // not at the top, where a scroll bar reads 0 whatever happened
        sleepMs(300);
        // Asked only now: an app that serves Accessibility scrolls slower.
        const double at = scrolled(pid, p);
        if (at > 0.999) voided(label, "the list ended before the swipe did");
        markAt(nowMs(), "moved", label, at > 0.001 ? "yes" : at >= 0 ? "no" : "unknown");
    }
    if (finder) { if (seen > 0) closeFinderWindow(pid, w.id); }
    else if (!quit(pid)) voided("left-open", "an app started for scrolling did not quit");
}

// ---- windows of our own

static id onMain(id (^work)(void))
{
    __block id result;
    dispatch_sync(dispatch_get_main_queue(), ^{ result = work(); });
    return result;
}

static double gFinger;     // 1: real fingers: each touch is an event by itself, at the time the driver reported it
@interface UxView : NSView
@end
@implementation UxView { BOOL _on; }
- (BOOL)isOpaque { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { (void)e; return YES; }
- (void)drawRect:(NSRect)r { [(_on ? NSColor.systemTealColor : NSColor.systemOrangeColor) setFill]; NSRectFill(r); }
- (void)flip:(NSEvent *)e down:(BOOL)down
{
    if (gFinger && down) markAt(e.timestamp * 1000, "event", "touch", "");
    if (!gFinger || down) mark("seen", "touch");
    _on = !_on;
    self.needsDisplay = YES;
}
- (void)touchesBeganWithEvent:(NSEvent *)e { [self flip:e down:YES]; }
- (void)touchesMovedWithEvent:(NSEvent *)e { [self flip:e down:NO]; }
- (void)mouseDown:(NSEvent *)e { if (!gFinger) [self flip:e down:YES]; }
- (void)mouseDragged:(NSEvent *)e { if (!gFinger) [self flip:e down:NO]; }
@end

static NSWindow *ownWindow(double w, double h, NSView *view)
{
    const NSRect screen = NSScreen.mainScreen.frame;
    NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMidX(screen) - w / 2, NSMidY(screen) - h / 2, w, h)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    win.title = @"piano-ux-goals";
    win.releasedWhenClosed = NO;
    win.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    win.contentView = view;
    [NSApp activateIgnoringOtherApps:YES];
    [win makeKeyAndOrderFront:nil];
    [win orderFrontRegardless];
    return win;
}

static void touchWindow(double seconds, BOOL finger)
{
    gFinger = finger;
    NSWindow *win = onMain(^id {
        UxView *v = [UxView new];
        v.allowedTouchTypes = NSTouchTypeMaskDirect;
        NSWindow *w = ownWindow(900, 600, v);
        w.level = NSFloatingWindowLevel;
        return w;
    });
    if (finger) fprintf(stderr, "tap the coloured window with a finger, about twice a second, for %.0f s\n", seconds);
    sleepMs(seconds * 1000);
    onMain(^id { [win close]; return nil; });
}

static void pointerWindow(int samples)
{
    if (!CGPreflightPostEventAccess()) { voided("pointer", "uxact may not send events (--trust)"); return; }
    NSWindow *win = onMain(^id {
        NSWindow *w = ownWindow(900, 600, [UxView new]);
        w.level = NSFloatingWindowLevel;
        return w;
    });
    const CGRect screen = CGDisplayBounds(CGMainDisplayID());
    const CGPoint p = CGPointMake(CGRectGetMidX(screen), CGRectGetMidY(screen));
    movePointer(p);
    sleepMs(800);
    for (int i = 0; i < samples; i++) {
        markAt(mouse(kCGEventLeftMouseDown, p, kCGMouseButtonLeft), "event", "touch", "");
        sleepMs(60);
        mouse(kCGEventLeftMouseUp, p, kCGMouseButtonLeft);
        sleepMs(240);
    }
    onMain(^id { [win close]; return nil; });
}

// ---- animations

static BOOL waitFor(double ms, BOOL (^now)(void))
{
    const double end = nowMs() + ms;
    while (nowMs() < end) {
        if ([onMain(^id { return @(now()); }) boolValue]) return YES;
        sleepMs(20);
    }
    return NO;
}

// Our own window is in front, so an Escape that Mission Control does not take does nothing.
static void missionControl(int rounds)
{
    static Wins rest, now;
    const char *in = "anim:mission-in", *out = "anim:mission-out";
    const BOOL events = CGPreflightPostEventAccess();
    NSURL *url = [NSURL fileURLWithPath:@"/System/Applications/Mission Control.app"];
    for (int i = 0; i < rounds; i++) {
        listWindows(&rest);
        mark("go", in);
        [NSWorkspace.sharedWorkspace openURL:url];
        sleepMs(1600);
        // It brings windows of its own. Without them, and without a key to close it, a second request could open it instead.
        listWindows(&now);
        int own = 0;
        for (int k = 0; k < now.n; k++) own += !has(&rest, now.w[k].id);
        if (!own && !events) { voided(in, "it brought no window"); voided(out, "Mission Control was not seen open"); return; }
        markAt(nowMs(), "moved", in, own ? "yes" : "unknown");
        mark("go", out);
        if (events) key(53, 0);
        else [NSWorkspace.sharedWorkspace openURL:url];
        sleepMs(1600);
        listWindows(&now);
        int left = 0;
        for (int k = 0; k < now.n; k++) left += !has(&rest, now.w[k].id);
        if (own && left >= own) { voided(out, "it did not close"); voided("left-open", "Mission Control"); return; }
    }
}

static void animations(int rounds)
{
    onMain(^id { [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular]; return nil; });
    NSWindow *win = onMain(^id {
        NSTextView *text = [[NSTextView alloc] initWithFrame:NSMakeRect(0, 0, 900, 600)];
        NSMutableString *s = [NSMutableString string];
        for (int i = 0; i < 60; i++) [s appendString:@"A window of the speed test. It goes to the Dock, comes back and fills the screen.\n"];
        text.string = s;
        text.editable = NO;
        return ownWindow(900, 600, text);
    });
    sleepMs(1200);
    missionControl(rounds);
    struct { const char *label; BOOL (^done)(void); void (^start)(void); } step[] = {
        {"anim:minimise", ^{ return win.miniaturized; }, ^{ [win miniaturize:nil]; }},
        {"anim:restore", ^BOOL { return !win.miniaturized; }, ^{ [win deminiaturize:nil]; }},
        {"anim:full-in", ^BOOL { return (win.styleMask & NSWindowStyleMaskFullScreen) != 0; }, ^{ [win toggleFullScreen:nil]; }},
        {"anim:full-out", ^BOOL { return !(win.styleMask & NSWindowStyleMaskFullScreen); }, ^{ [win toggleFullScreen:nil]; }},
    };
    for (int pair = 0; pair < 2; pair++) {
        for (int i = 0; i < rounds * 2; i++) {
            const int k = pair * 2 + i % 2;
            void (^start)(void) = step[k].start;
            mark("go", step[k].label);
            onMain(^id { start(); return nil; });
            const BOOL done = waitFor(3000, step[k].done);
            sleepMs(pair ? 1500 : 1100);
            if (!done) { voided(step[k].label, "the window did not get there"); break; }
        }
    }
    onMain(^id { [win close]; return nil; });
    sleepMs(300);
}

// ---- menus

static int gPanels;     // the Monitor's panel, seen opened and closed

// pid 0: a menu, whoever draws it, else a panel of that process. press: opened by this element's own action, without a click.
static void menuSamples(const char *label, int rounds, CGPoint p, BOOL right, pid_t pid, id press)
{
    static Wins before;
    if (!press) movePointer(p);
    sleepMs(500);
    for (int i = 0; i < rounds; i++) {
        Win w;
        double seen;
        listWindows(&before);
        if (press) {
            mark("event", label);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ AXUIElementPerformAction((__bridge AXUIElementRef)press, kAXPressAction); });
        } else
            markAt(mouse(right ? kCGEventRightMouseDown : kCGEventLeftMouseDown, p, right ? kCGMouseButtonRight : kCGMouseButtonLeft), "event", label, "");
        // Menus and the Monitor's button act at the press. The panel is over 100 points high from the first step of its animation; the
        // Monitor's own notices (78) are not it.
        const BOOL open = newWindow(&before, pid, pid ? 0 : 20, 2000, 80, pid ? 100 : 40, 1500, &w, &seen);
        if (open) markAt(seen, "seen", label, "");
        if (!press) mouse(right ? kCGEventRightMouseUp : kCGEventLeftMouseUp, p, right ? kCGMouseButtonRight : kCGMouseButtonLeft);
        sleepMs(500);
        if (!open) {
            if (press || !pid) voided(label, "the %s opened no window", press ? "button's action" : "click");
            return;
        }
        key(53, 0);                                           // Escape: a menu or panel of ours is open
        if (!waitGone(w.id, 1500) && pid) {
            if (press) AXUIElementPerformAction((__bridge AXUIElementRef)press, kAXPressAction);
            else {
                mouse(kCGEventLeftMouseDown, p, kCGMouseButtonLeft);
                mouse(kCGEventLeftMouseUp, p, kCGMouseButtonLeft);
            }
            if (!waitGone(w.id, 1500)) { voided("left-open", "the Monitor panel did not close"); return; }
        }
        gPanels += pid != 0;
        sleepMs(350);
    }
}

static void menus(int rounds, NSString *folder)
{
    static Wins before;
    if (!CGPreflightPostEventAccess()) {
        voided("menu:bar", "uxact may not send events (--trust)");
        voided("menu:context", "uxact may not send events (--trust)");
        voided("menu:monitor", "uxact may not send events (--trust)");
        return;
    }
    // Our Finder window: its menu bar is the one that is clicked, its empty folder has the context menu.
    const pid_t finder = finderPid();
    Win w;
    double seen;
    listWindows(&before);
    [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:folder]];
    if (newWindow(&before, finder, 0, 3, 200, 200, 8000, &w, &seen)) {
        sleepMs(1200);
        const CGRect screen = CGDisplayBounds(CGMainDisplayID());
        menuSamples("menu:bar", rounds, CGPointMake(screen.origin.x + 24, screen.origin.y + 12), NO, 0, nil);
        menuSamples("menu:context", rounds, CGPointMake(w.at.origin.x + w.at.size.width * 0.65, CGRectGetMidY(w.at) + 60), YES, 0, nil);
        closeFinderWindow(finder, w.id);
    } else {
        voided("menu:bar", "no new Finder window");
        voided("menu:context", "no new Finder window");
    }
    NSRunningApplication *monitor = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.unixnu.piano-monitor"].firstObject;
    if (!monitor) { voided("menu:monitor", "Piano Monitor does not run"); return; }
    const pid_t pid = monitor.processIdentifier;
    // Its items in the menu bar can also be switches: a click there would change a setting. Only this one opens the panel.
    id item = nil;
    for (id each in ax(ax(axApp(pid, 1.5), CFSTR("AXExtrasMenuBar")), kAXChildrenAttribute))
        if ([ax(each, CFSTR("AXIdentifier")) isEqual:@"bar.monitor"]) item = each;
    if (!item) { voided("menu:monitor", "its item in the menu bar is not there (bar.monitor)"); return; }
    id at = ax(item, kAXPositionAttribute), size = ax(item, kAXSizeAttribute);
    CGPoint o;
    CGSize s;
    if (!at || !size || !AXValueGetValue((__bridge AXValueRef)at, kAXValueTypeCGPoint, &o) || !AXValueGetValue((__bridge AXValueRef)size, kAXValueTypeCGSize, &s) ||
        s.width < 1) {
        voided("menu:monitor", "its place in the menu bar could not be read");
        return;
    }
    const CGPoint p = CGPointMake(o.x + s.width / 2, o.y + s.height / 2);
    // An item that did not fit into the menu bar has a place, but nothing of it is there to click.
    AXUIElementRef hit = NULL;
    id all = CFBridgingRelease(AXUIElementCreateSystemWide());
    pid_t there = 0;
    if (!AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)all, (float)p.x, (float)p.y, &hit) && hit) {
        AXUIElementGetPid(hit, &there);
        CFRelease(hit);
    }
    if (there == pid) menuSamples("menu:monitor", rounds, p, NO, pid, nil);
    if (!gPanels) {
        char why[160];
        snprintf(why, sizeof why, "opened by its button's action, because %s at %.0f,%.0f of %.0f points; the click's own way is not in it",
                 there == pid ? "a click did nothing" : "something else is", p.x, p.y, CGDisplayBounds(CGMainDisplayID()).size.width);
        markAt(nowMs(), "note", "menu:monitor", why);
        menuSamples("menu:monitor", rounds, p, NO, pid, item);
    }
}

// ---- unlock

static BOOL locked(void)
{
    NSDictionary *s = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    return [s[@"CGSSessionScreenIsLocked"] boolValue];
}

// Is a window of the login window over the desktop?
static BOOL shielded(void)
{
    static Wins now;
    char path[PROC_PIDPATHINFO_MAXSIZE];
    listWindows(&now);
    for (int i = 0; i < now.n; i++)
        if (now.w[i].layer > 100 && now.w[i].at.size.width > 600 && proc_pidpath(now.w[i].pid, path, sizeof path) > 0 && strstr(path, "/loginwindow")) return YES;
    return NO;
}

static void unlock(double seconds)
{
    const double end = nowMs() + seconds * 1000;
    if (!locked()) { voided("unlock", "the screen is not locked: lock it, start this, unlock it within %.0f s", seconds); return; }
    while (locked()) {
        if (nowMs() > end) { voided("unlock", "nobody unlocked it within %.0f s", seconds); return; }
        sleepMs(3);
    }
    const double t = nowMs();
    if (!shielded()) { voided("unlock", "the lock screen was gone before the session said unlocked"); return; }
    markAt(t, "event", "unlock", "");
    while (shielded() && nowMs() < t + 5000) sleepMs(3);
    mark("seen", "unlock");
    sleepMs(1500);
}

// ----

static int run(NSArray<NSString *> *a)
{
    NSString *op = a.count > 1 ? a[1] : @"";
    const NSUInteger n = a.count;
    if ([op isEqual:@"check"]) {
        CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
        printf("check post=%d ax=%d locked=%d hz=%.0f\n", CGPreflightPostEventAccess(), AXIsProcessTrusted(), locked(), m ? CGDisplayModeGetRefreshRate(m) : 0);
        if (m) CFRelease(m);
    } else if ([op isEqual:@"apps"]) {
        for (NSUInteger i = 2; i < n; i++) {
            const NSRange eq = [a[i] rangeOfString:@"="];
            if (eq.location == NSNotFound) return 64;
            NSString *label = [a[i] substringToIndex:eq.location], *path = [a[i] substringFromIndex:eq.location + 1];
            if ([label hasSuffix:@"finder"]) startFinder(label.UTF8String, path);
            else startApp(label.UTF8String, path);
        }
    } else if ([op isEqual:@"scroll"] && n == 8)
        scroll(a[2].UTF8String, a[3], [a[4] isEqual:@"-"] ? nil : a[4], a[5].doubleValue, a[6].doubleValue, a[7].doubleValue);
    else if ([op isEqual:@"animations"] && n == 3) animations(a[2].intValue);
    else if ([op isEqual:@"menus"] && n == 4) menus(a[2].intValue, a[3]);
    else if ([op isEqual:@"touch"] && n >= 3) touchWindow(a[2].doubleValue, n > 3);
    else if ([op isEqual:@"pointer"] && n == 3) pointerWindow(a[2].intValue);
    else if ([op isEqual:@"unlock"] && n == 3) unlock(a[2].doubleValue);
    else return 64;
    return 0;
}

int main(void)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        dispatch_source_t stop[3];
        const int signals[3] = {SIGTERM, SIGINT, SIGHUP};
        for (int i = 0; i < 3; i++) {
            signal(signals[i], SIG_IGN);
            stop[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)signals[i], 0, dispatch_get_main_queue());
            dispatch_source_set_event_handler(stop[i], ^{ cleanup(); _exit(143); });
            dispatch_resume(stop[i]);
        }
        NSThread *work = [[NSThread alloc] initWithBlock:^{
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
            int rc;
            @autoreleasepool { rc = run(NSProcessInfo.processInfo.arguments); }
            if (rc == 64) fprintf(stderr, "usage: see the head of uxact.m\n");
            dispatch_async(dispatch_get_main_queue(), ^{ cleanup(); fflush(stdout); _exit(rc); });
        }];
        work.stackSize = 1 << 20;
        [work start];
        [NSApp run];
    }
    return 0;
}
