// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// uxtrace: the root half of piano-ux-goals (README.md). It reads the display driver's flip trace while a scene runs, turns the display
// off and on, plays injected touches, and grades. It changes nothing that stays.
//   uxtrace record FILE                    until SIGTERM; FILE.ready once the first reading is in
//   uxtrace import READINGS FILE           the same from saved readings of the sysctl, one after the other (the first is the start)
//   uxtrace mark VERB LABEL [TEXT]         one mark, now
//   uxtrace wake CYCLES                    display off, on, off ...: marks
//   uxtrace touch SAMPLES X Y              one drag each through machdep.piano_touch_inject: marks
//   uxtrace report MARKS                   until SIGTERM: what a finger does to the clocks, for each posted event in this growing file
//   uxtrace grade rate|anim NAME MIN MAXGAP HZ FILE MARKS [SPAN]
//   uxtrace grade delay NAME MEDIAN P95 FILE MARKS [still|once]
//   uxtrace grade wake NAME MAX FILE MARKS
//   uxtrace grade app NAME SECOND FIRST FILE MARKS [boot]      seconds; boot: the first start is the first since the tablet's start
//   uxtrace cpu NAME BEFORE AFTER          two readings of machdep.piano_cpufreq_state: how fast the processor ran between them
// A grade is one line: scene, value and target, OK, MISS or VOID, and where the time went. VOID is what was not measured.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ux_trace.h"

#define TRACE "machdep.native_gop_flip_trace"
#define INJECT "machdep.piano_touch_inject"
extern char **environ;

static double nowMs(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static void sleepMs(double ms) { if (ms > 0) usleep((useconds_t)(ms * 1000)); }
static void mark(double t, const char *verb, const char *label)
{
    printf("M %.3f %s %s\n", t, verb, label);
    fflush(stdout);
}

static char *readText(const char *name)
{
    size_t size = 0;
    if (sysctlbyname(name, NULL, &size, NULL, 0) || !size) return NULL;
    size += size / 4 + 1024;
    char *text = malloc(size + 1);
    if (text && sysctlbyname(name, text, &size, NULL, 0)) { free(text); return NULL; }
    if (text) text[size] = 0;
    return text;
}

// ---- the trace

static void feed(UxTrace *tr, char *text)
{
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) uxLine(tr, line);
}

// What the first reading holds is from before the scene: only its newest entry stays, as the start.
static void keepNewest(UxTrace *tr)
{
    if (!tr->n) return;
    const UxPresent last = tr->p[tr->n - 1];
    const uint64_t seq = tr->first + tr->n - 1;
    memset(tr->p, 0, tr->n * sizeof *tr->p);
    tr->p[0] = last;
    tr->first = seq;
    tr->n = 1;
}

static int save(const UxTrace *tr, const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) return 1;
    for (size_t i = 0; i < tr->n; i++) {
        const UxPresent *e = &tr->p[i];
        if (e->there)
            fprintf(f, "P %llu %.3f %.3f %.3f %u %u %d %d\n", (unsigned long long)(tr->first + i), e->t, e->done, e->latch, e->frame,
                    e->swap, e->base, e->latched);
    }
    return fclose(f) != 0;
}

static int load(UxTrace *tr, const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    if (!f) return 1;
    while (fgets(line, sizeof line, f)) {
        unsigned long long seq;
        UxPresent e = {.there = 1};
        int base, latched;
        if (sscanf(line, "P %llu %lf %lf %lf %u %u %d %d", &seq, &e.t, &e.done, &e.latch, &e.frame, &e.swap, &base, &latched) != 8) continue;
        e.base = (char)base;
        e.latched = (char)latched;
        UxPresent *slot = uxSlot(tr, seq);
        if (slot) *slot = e;
    }
    fclose(f);
    return 0;
}

static volatile sig_atomic_t gStop;
static void onStop(int sig) { (void)sig; gStop = 1; }

static int record(const char *path)
{
    UxTrace tr = {0};
    char ready[1024];
    signal(SIGTERM, onStop);
    signal(SIGINT, onStop);
    const pid_t parent = getppid();
    for (int first = 1, last = 0; !last; first = 0) {
        last = gStop || getppid() != parent;       // one more reading once the scene is over
        char *text = readText(TRACE);
        if (!text) { fprintf(stderr, "uxtrace: %s: %s\n", TRACE, strerror(errno)); return 1; }
        feed(&tr, text);
        free(text);
        if (first) {
            keepNewest(&tr);
            snprintf(ready, sizeof ready, "%s.ready", path);
            FILE *f = fopen(ready, "w");
            if (!f) return 1;
            fclose(f);
        }
        // The ring keeps 256 presents, 1.8 s at 144 Hz.
        for (int i = 0; i < 10 && !gStop && !last; i++) sleepMs(40);
    }
    return save(&tr, path);
}

static int import(const char *readings, const char *path)
{
    FILE *f = fopen(readings, "r");
    char line[1200];
    UxTrace tr = {0};
    int heads = 0;
    if (!f) return 1;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "flip trace:", 11) && ++heads == 2) keepNewest(&tr);
        else uxLine(&tr, line);
    }
    fclose(f);
    return save(&tr, path);
}

// ---- the display off and on

// A Boolean of the first service of this class: -1 without it. PianoBacklight publishes under Apple's class name (WindowServer's
// sandbox asks for it: package/PianoBacklight/PianoBacklightClient.h), and sets the flag in the pass that wrote the chips' enable bits.
static int serviceFlag(const char *class, CFStringRef key)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(class));
    if (!s) return -1;
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
    const int on = v && CFGetTypeID(v) == CFBooleanGetTypeID() ? CFBooleanGetValue(v) : -1;
    if (v) CFRelease(v);
    IOObjectRelease(s);
    return on;
}
static int lit(void) { return serviceFlag("AppleARMBacklight", CFSTR("piano-backlight-lit")); }
static int waitLit(int want, double ms)
{
    const double end = nowMs() + ms;
    while (nowMs() < end) { if (lit() == want) return 1; sleepMs(4); }
    return 0;
}

static IOPMAssertionID gActive;
static void displayOn(void) { IOPMAssertionDeclareUserActivity(CFSTR("piano-ux-goals"), kIOPMUserActiveLocal, &gActive); }

static int wake(int cycles)
{
    signal(SIGTERM, onStop);
    signal(SIGINT, onStop);
    if (lit() < 0) { puts("V wake the backlight driver does not say whether it is lit"); return 0; }
    for (int i = 0; i < cycles && !gStop; i++) {
        pid_t pid;
        char *const args[] = {"pmset", "displaysleepnow", NULL};
        if (posix_spawn(&pid, "/usr/bin/pmset", NULL, NULL, args, environ) || waitpid(pid, NULL, 0) < 0) return 1;
        const int dark = waitLit(0, 6000);
        if (!dark) puts("V wake the display did not go dark");
        else {
            sleepMs(2500);
            int ms = 150;      // the power key: PianoInput asks for the display when it is let go
            const int key = !sysctlbyname("machdep.piano_input_sim", NULL, NULL, &ms, sizeof ms);
            double t = nowMs() + (key ? ms : 0);
            if (!key) displayOn();
            printf("M %.3f event wake %s\n", t, key ? "power-key" : "user-activity");
            if (waitLit(1, 5000)) mark(nowMs(), "lit", "wake");
        }
        displayOn();
        if (!dark) return 0;
        sleepMs(1800);
    }
    displayOn();
    return 0;
}

// ---- injected touches

static int injected(unsigned long long *played, uint64_t *moved)
{
    char *text = readText(INJECT);
    if (!text) return 1;
    const char *p = strstr(text, " played="), *m = strstr(text, "move_abs=");
    const int bad = !p;
    if (p) *played = strtoull(p + 8, NULL, 10);
    if (moved) *moved = m ? strtoull(m + 9, NULL, 10) : 0;
    free(text);
    return bad;
}

static int touch(int samples, int x, int y)
{
    unsigned long long before, after;
    uint64_t moved = 0;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    if (injected(&before, NULL)) { puts("V touch no injection in this PianoTouch: use --finger"); return 0; }
    signal(SIGTERM, onStop);
    for (int i = 0; i < samples && !gStop; i++) {
        char script[128];
        // Down, still for 200 ms so that its own picture is over, then a movement: move_abs is its first frame on the way to HID.
        snprintf(script, sizeof script, "0:%d,%d 200:%d,%d 40:%d,%d 30:", x, y, x, y, x + 200, y);
        injected(&before, NULL);
        if (sysctlbyname(INJECT, NULL, NULL, script, strlen(script))) { printf("V touch the injection was refused: %s\n", strerror(errno)); return 0; }
        const double end = nowMs() + 1500;
        after = before;
        while (nowMs() < end && after <= before) { sleepMs(10); injected(&after, &moved); }
        if (after > before && moved) mark((double)(moved * tb.numer / tb.denom) / 1e6, "event", "touch");
        sleepMs(120);
    }
    return 0;
}

// Posted events pass by the drivers, whose HID reports raise the processor's clocks for 200 ms and end a still picture's 30 Hz. This sends
// the same notice (PianoTouch, the word "report") every 8 ms while a hand would: a click 100 ms, the fingers of a swipe 400 ms.
static int report(const char *path)
{
    char line[400], word[] = "report";
    double until = 0;
    int c;
    size_t n = 0;
    FILE *f = fopen(path, "r");
    if (!f) return 1;
    signal(SIGTERM, onStop);
    signal(SIGINT, onStop);
    const pid_t parent = getppid();
    for (double sent = 0; !gStop && getppid() == parent; sleepMs(2)) {
        for (clearerr(f); (c = fgetc(f)) != EOF;) {
            if (c != '\n') { if (n < sizeof line - 1) line[n++] = (char)c; continue; }
            line[n] = 0;
            n = 0;
            double t;
            char verb[16];
            if (sscanf(line, "M %lf %15s", &t, verb) != 2) continue;
            const double hold = !strcmp(verb, "begin") ? 400 : !strcmp(verb, "event") || !strcmp(verb, "go") || !strcmp(verb, "open") ? 100 : 0;
            until = fmax(until, hold > 0 ? t + hold : 0);
        }
        const double now = nowMs();
        if (now > until || now - sent < 8) continue;
        if (sysctlbyname(INJECT, NULL, NULL, word, strlen(word))) return 1;
        sent = now;
    }
    return 0;
}

// ---- how fast the processor ran

static double after(const char *text, const char *key)
{
    const char *at = text ? strstr(text, key) : NULL;
    return at ? atof(at + strlen(key)) : NAN;
}

// "res_ms=MHz:ms,MHz:ms ..." since the start, one list a cluster.
static double meanMhz(const char *before, const char *later, double *top)
{
    const char *a = before ? strstr(before, " res_ms=") : NULL, *b = later ? strstr(later, " res_ms=") : NULL;
    double all = 0, work = 0;
    if (!a || !b) return NAN;
    for (a += 8, b += 8; *a && *b && *a != ' ' && *b != ' ';) {
        char *ea, *eb;
        const double mhz = strtod(a, &ea), then = *ea == ':' ? strtod(ea + 1, &ea) : 0;
        const double same = strtod(b, &eb), now = *eb == ':' ? strtod(eb + 1, &eb) : 0;
        if (ea == a || eb == b || mhz != same) return NAN;
        all += now - then;
        work += mhz * (now - then);
        *top = mhz;
        a = ea + (*ea == ',');
        b = eb + (*eb == ',');
    }
    return all > 0 ? work / all : NAN;
}

static char *readFile(const char *path)
{
    FILE *f = fopen(path, "r");
    char *text = calloc(1, 65536);
    if (f && text) (void)!fread(text, 1, 65535, f);
    if (f) fclose(f);
    return text;
}

static int cpu(const char *name, const char *before, const char *later)
{
    char *a = readFile(before), *b = readFile(later), mode[32] = "";
    double top[2] = {0, 0};
    if (!a || !b || !*a || !*b) { printf("%-18s INFO  no machdep.piano_cpufreq_state\n", name); return 0; }
    const char *state = strstr(b, " power_state=");
    if (state) sscanf(state, " power_state=%31s", mode);
    const double profile = after(b, " profile=");
    printf("%-18s INFO  %s, %s, skin %.0f C;", name, mode, profile == 3 ? "High Power" : profile == 1 ? "Low Power" : "Automatic", after(b, " skin_mC=") / 1000);
    const char *ca = a, *cb = b;
    for (int c = 0; c < 2; c++) {
        char key[8];
        snprintf(key, sizeof key, " | c%d ", c);
        ca = ca ? strstr(ca, key) : NULL;
        cb = cb ? strstr(cb, key) : NULL;
        const double mean = meanMhz(ca, cb, &top[c]);
        printf(" cpu%s mean %.0f of %.0f MHz, allowed at the end %.0f;", c ? "6-7" : "0-5", mean, top[c], after(cb, " ceil_mhz="));
    }
    printf(" raised for app starts %.1f s, for input %.1f s\n", (after(b, " launch_boost_ms=") - after(a, " launch_boost_ms=")) / 1000,
           (after(b, " input_boost_ms=") - after(a, " input_boost_ms=")) / 1000);
    free(a);
    free(b);
    return 0;
}

// ---- the grades

static const UxMarks *gMarks;
static int result(const char *name, const char *status, const char *value, const char *format, ...)
{
    char why[600];
    va_list ap;
    va_start(ap, format);
    vsnprintf(why, sizeof why, format, ap);
    va_end(ap);
    printf("%-18s %-5s %s%s%s", name, status, value, *value && *why ? " | " : "", why);
    for (size_t i = 0; gMarks && i < gMarks->n; i++)
        if (!strcmp(gMarks->m[i].verb, "note") && !strcmp(gMarks->m[i].label, name)) printf("; %s", gMarks->m[i].text);
    putchar('\n');
    return 0;
}

static const char *whyVoid(const UxMarks *ms, const char *name)
{
    for (size_t i = 0; i < ms->n; i++) if (!strcmp(ms->m[i].verb, "void") && !strcmp(ms->m[i].label, name)) return ms->m[i].text;
    return NULL;
}

// Which part of the way holds the pictures back: the rule of w203b-measure.sh (W-203).
static void rateCause(const UxRate *r, char *out, size_t size)
{
    const double hz = uxPanelHz(r), all = r->every[0] + r->every[1] + r->every[2] + r->every[3];
    const double ready = r->known ? 100.0 * r->ready / r->known : -1;
    size_t n = 0;
#define ADD(...) do { if (n < size) n += (size_t)snprintf(out + n, size - n, __VA_ARGS__); } while (0)
    ADD("panel %.0f Hz; a picture at every refresh %.0f %%, every 2nd %.0f %%, 3rd %.0f %%, later %.0f %%", hz, 100 * r->every[0] / fmax(all, 1),
        100 * r->every[1] / fmax(all, 1), 100 * r->every[2] / fmax(all, 1), 100 * r->every[3] / fmax(all, 1));
    if (r->pauses) ADD("; %u gaps take %.0f %% of the time", r->pauses, 100 * r->paused / r->time);
    if (r->known >= 20)
        ADD("; %s (%.0f %% waited for the driver)", ready >= 50 ? "the display driver holds the next picture" :
            ready <= 20 ? "WindowServer or the app had no next picture" : "the driver and WindowServer share it", ready);
#undef ADD
}

static int gradeRate(const char *mode, const char *name, double min, double maxGap, double hz, const UxTrace *tr, const UxMarks *ms, double span)
{
    UxRate r = {0};
    char value[160], why[500];
    unsigned windows = 0, still = 0;
    UxSet starts = {0};
    double late = 0, gapAt = 0;
    unsigned lateIn = 0, gapIn = 0;
    const char *none = whyVoid(ms, name);
    if (none) return result(name, "VOID", "", "%s", none);
    for (size_t i = 0; i < ms->n; i++) {
        const UxMark *m = &ms->m[i], *end;
        double a, b;
        if (strcmp(m->label, name)) continue;
        if (!strcmp(mode, "rate") && !strcmp(m->verb, "begin")) {
            if (!(end = uxFind(ms, i + 1, "end", name, "begin"))) continue;
            a = m->t;
            b = end->t;
        } else if (!strcmp(mode, "anim") && !strcmp(m->verb, "go")) {
            if (!uxAnimation(tr, m->t, span, maxGap, &a, &b)) { still++; windows++; continue; }
        } else continue;
        windows++;
        const double gap = r.gap, start = !strcmp(mode, "rate") ? uxStart(tr, a, b) : 0;
        if (start > 0) {
            const double wait = start - a;
            uxPut(&starts, wait);
            if (wait > late) { late = wait; lateIn = windows; }
            if (wait > UX_HEAD_MS) { r.time += wait; uxGap(&r, wait, maxGap); }
            r.lost += uxLost(tr, a, start - 0.002);
        }
        uxAdd(&r, tr, start > 0 ? start - 0.001 : a, b, maxGap);
        if (r.gap > gap) { gapAt = uxGapAt(tr, a, b, r.gap); gapIn = windows; }
    }
    const UxMark *moved = uxFind(ms, 0, "moved", name, NULL);
    if (!windows) return result(name, "VOID", "", "the scene did not run");
    if (moved && !strcmp(moved->text, "no")) return result(name, "VOID", "", "nothing moved: the events did not arrive");
    if (r.lost) return result(name, "VOID", "", "%u presents were missed between two readings", r.lost);
    if (still) return result(name, "VOID", "", "%u of %u movements brought no picture", still, windows);
    if (r.pictures < 10 && !(moved && !strcmp(moved->text, "yes")))
        return result(name, "VOID", "", "only %u pictures: the screen stood still", r.pictures);
    if (hz < min) return result(name, "VOID", "", "the panel is set to %.0f Hz: choose 120", hz);
    const double rate = uxPerSecond(&r);
    snprintf(value, sizeof value, "%.1f pictures/s (>= %.0f), longest gap %.0f ms (< %.0f)", rate, min, r.gap, maxGap);
    rateCause(&r, why, sizeof why);
    size_t used = strlen(why);
    if (r.gap >= maxGap / 2 && r.gap > 20) used += (size_t)snprintf(why + used, sizeof why - used, "; the longest gap %.2f s into movement %u of %u", gapAt / 1000, gapIn, windows);
    if (windows > 1 && starts.n && used < sizeof why)
        snprintf(why + used, sizeof why - used, "; first moved after %.0f ms (median), slowest %.0f ms in movement %u", uxRank(&starts, 50), late, lateIn);
    return result(name, rate >= min && r.gap < maxGap ? "OK" : "MISS", value, "%s", why);
}

static int gradeDelay(const char *name, double median, double p95, const UxTrace *tr, const UxMarks *ms, int still, int once)
{
    UxSet all = {0}, handled = {0}, shown = {0};
    unsigned events = 0, moving = 0, unseen = 0, dark = 0, lost = 0;
    char value[160];
    const char *none = whyVoid(ms, name);
    for (size_t i = 0; i < ms->n; i++) {
        const UxMark *m = &ms->m[i];
        if (strcmp(m->label, name) || strcmp(m->verb, "event")) continue;
        events++;
        // The window or the app's handler that belongs to it: the marks of two processes, so by time.
        const UxMark *seen = NULL;
        for (size_t k = 0; k < ms->n; k++)
            if (!strcmp(ms->m[k].label, name) && !strcmp(ms->m[k].verb, "seen") && ms->m[k].t >= m->t && (!seen || ms->m[k].t < seen->t)) seen = &ms->m[k];
        if (!seen || seen->t > m->t + 1500) { unseen++; continue; }
        const UxPresent *before = uxNext(tr, m->t - 100, 0), *e = uxNext(tr, seen->t, 0);
        if (still && before && before->t <= m->t) { moving++; continue; }
        if (!e || e->t > seen->t + 1500) { dark++; continue; }
        if (uxLost(tr, m->t, e->t)) { lost++; continue; }
        uxPut(&all, e->t - m->t);
        uxPut(&handled, seen->t - m->t);
        uxPut(&shown, e->t - seen->t);
    }
    if (none && !all.n) return result(name, "VOID", "", "%s", none);
    if (!events) return result(name, "VOID", "", "the scene did not run");
    const unsigned need = once ? 1 : p95 > 0 ? 20 : 3;
    if (all.n < need || all.n * 2 < events)
        return result(name, "VOID", "", "%u of %u usable, %u needed: %u without an answer, %u without a picture, %u on a moving screen, %u with missed presents",
                      all.n, events, need, unseen, dark, moving, lost);
    const double m = uxRank(&all, 50), p = uxRank(&all, 95);
    if (p95 > 0) snprintf(value, sizeof value, "median %.0f ms (<= %.0f), p95 %.0f ms (<= %.0f)", m, median, p, p95);
    else snprintf(value, sizeof value, "median %.0f ms (<= %.0f), slowest %.0f ms", m, median, uxRank(&all, 100));
    return result(name, m <= median && (p95 <= 0 || p <= p95) ? "OK" : "MISS", value,
                  "%u samples; until the app or its window answers %.0f ms, from there to the picture %.0f ms", all.n, uxRank(&handled, 50), uxRank(&shown, 50));
}

static int gradeWake(const char *name, double max, const UxTrace *tr, const UxMarks *ms)
{
    UxSet all = {0}, picture = {0}, light = {0};
    unsigned events = 0;
    const char *none = whyVoid(ms, name), *how = "";
    char value[160];
    for (size_t i = 0; i < ms->n; i++) {
        const UxMark *m = &ms->m[i];
        if (strcmp(m->label, name) || strcmp(m->verb, "event")) continue;
        events++;
        how = m->text;
        const UxMark *lit = uxFind(ms, i + 1, "lit", name, "event");
        const UxPresent *e = uxNext(tr, m->t, 1);
        if (!lit || !e || e->t > m->t + 5000 || uxLost(tr, m->t, e->t)) continue;
        uxPut(&all, fmax(e->t, lit->t) - m->t);
        uxPut(&picture, e->t - m->t);
        uxPut(&light, lit->t - m->t);
    }
    if (none) return result(name, "VOID", "", "%s", none);
    if (!all.n || all.n < events) return result(name, "VOID", "", "%u of %u wakes had a picture and a lit panel in the capture", all.n, events);
    const double worst = uxRank(&all, 100);
    snprintf(value, sizeof value, "slowest %.0f ms (<= %.0f), median %.0f ms", worst, max, uxRank(&all, 50));
    return result(name, worst <= max ? "OK" : "MISS", value, "%u wakes by %s; first picture %.0f ms, backlight reported lit %.0f ms", all.n, how,
                  uxRank(&picture, 50), uxRank(&light, 50));
}

static int gradeApp(const char *name, double second, double first, const UxTrace *tr, const UxMarks *ms, int boot)
{
    double took[2] = {-1, -1};
    char parts[2][380] = {"", ""}, value[160];
    int n = 0;
    const char *none = whyVoid(ms, name);
    for (size_t i = 0; i < ms->n && n < 2; i++) {
        const UxMark *m = &ms->m[i];
        if (strcmp(m->label, name) || strcmp(m->verb, "open")) continue;
        const UxMark *pid = uxFind(ms, i + 1, "pid", name, "open"), *seen = uxFind(ms, i + 1, "seen", name, "open");
        const UxMark *input = uxFind(ms, i + 1, "input", name, "open");
        const UxPresent *e = seen ? uxNext(tr, seen->t, 0) : NULL;
        if (e && e->t < seen->t + 2000 && !uxLost(tr, m->t, e->t)) {
            took[n] = (e->t - m->t) / 1000;
            const double own = seen->t - (pid ? pid->t : m->t);
            int used = pid ? snprintf(parts[n], sizeof parts[n], "until the process runs %.2f, ", (pid->t - m->t) / 1000) : 0;
            used += snprintf(parts[n] + used, sizeof parts[n] - (size_t)used, "until its window %.2f, until the picture %.2f", own / 1000, (e->t - seen->t) / 1000);
            if (input) used += snprintf(parts[n] + used, sizeof parts[n] - (size_t)used, "; answers input %.2f s after the request", (input->t - m->t) / 1000);
            const UxMark *cost = uxFind(ms, i + 1, "cost", name, "open");
            if (cost && used < (int)sizeof parts[n]) snprintf(parts[n] + used, sizeof parts[n] - (size_t)used, "; %s", cost->text);
        }
        n++;
    }
    if (!n) return result(name, "VOID", "", "%s", none ? none : "the scene did not run");
    char label[48];
    snprintf(label, sizeof label, "%s-first", name);
    if (boot) {
        if (took[0] < 0) result(label, "VOID", "", "no window or no picture in the capture");
        else {
            snprintf(value, sizeof value, "%.2f s (<= %.1f)", took[0], first);
            result(label, took[0] <= first ? "OK" : "MISS", value, "%s", parts[0]);
        }
    }
    if (n < 2 || took[1] < 0) return result(name, "VOID", "", "%s", none ? none : n < 2 ? "it was not started twice" : "no window or no picture in the capture");
    char before[48] = "";
    if (!boot && took[0] >= 0) snprintf(before, sizeof before, "; the start before it %.2f s (no target)", took[0]);
    snprintf(value, sizeof value, "%.2f s (<= %.1f)", took[1], second);
    return result(name, took[1] <= second ? "OK" : "MISS", value, "%s%s", parts[1], before);
}

static int grade(int c, char **v)
{
    // v: mode name a b [hz] FILE MARKS [extra]
    const char *mode = v[0], *name = v[1];
    const int rate = !strcmp(mode, "rate") || !strcmp(mode, "anim"), at = rate ? 5 : !strcmp(mode, "wake") ? 3 : 4;
    UxTrace tr = {0};
    UxMarks ms = {0};
    char line[400];
    if (c < at + 2) return 64;
    FILE *f = fopen(v[at + 1], "r");
    if (!f) return result(name, "VOID", "", "no marks");
    while (fgets(line, sizeof line, f)) uxMarkLine(&ms, line);
    fclose(f);
    gMarks = &ms;
    const char *none = whyVoid(&ms, name);
    if (load(&tr, v[at]) || !tr.n) return result(name, "VOID", "", "%s", none ? none : "no flip trace: the kernel has none, or it could not be read");
    const char *extra = c > at + 2 ? v[at + 2] : NULL;
    if (rate) return gradeRate(mode, name, atof(v[2]), atof(v[3]), atof(v[4]), &tr, &ms, extra ? atof(extra) : 2000);
    if (!strcmp(mode, "delay")) return gradeDelay(name, atof(v[2]), atof(v[3]), &tr, &ms, extra && !strcmp(extra, "still"), extra && !strcmp(extra, "once"));
    if (!strcmp(mode, "wake")) return gradeWake(name, atof(v[2]), &tr, &ms);
    if (!strcmp(mode, "app")) return gradeApp(name, atof(v[2]), atof(v[3]), &tr, &ms, extra && !strcmp(extra, "boot"));
    return 64;
}

int main(int c, char **v)
{
    if (c == 3 && !strcmp(v[1], "record")) return record(v[2]);
    if (c == 4 && !strcmp(v[1], "import")) return import(v[2], v[3]);
    if (c >= 4 && !strcmp(v[1], "mark")) { printf("M %.3f %s %s %s\n", nowMs(), v[2], v[3], c > 4 ? v[4] : ""); return 0; }
    if (c == 3 && !strcmp(v[1], "wake")) return wake(atoi(v[2]));
    if (c == 5 && !strcmp(v[1], "touch")) return touch(atoi(v[2]), atoi(v[3]), atoi(v[4]));
    if (c == 3 && !strcmp(v[1], "report")) return report(v[2]);
    if (c == 5 && !strcmp(v[1], "cpu")) return cpu(v[2], v[3], v[4]);
    if (c >= 7 && !strcmp(v[1], "grade")) {
        const int rc = grade(c - 2, v + 2);
        if (rc != 64) return rc;
    }
    fprintf(stderr, "usage: see the head of uxtrace.c\n");
    return 64;
}
