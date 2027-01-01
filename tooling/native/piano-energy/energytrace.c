// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// energytrace: root's half of piano-energy (README.md). It reads counters the drivers and the kernel keep anyway: no stacks, no ktrace, no
// kperf, no powermetrics. It writes nothing but its own files and, with `auto`, PianoBacklight's automatic brightness.
//   energytrace battery                  one line: external=0 soc=85 mah=7000 ma=-800 mv=3900 temp=26.4 at=UPTIME-MS
//   energytrace auto [0|1]               PianoBacklight's automatic brightness: prints it (-1: none), or sets it
//   energytrace sample SECONDS FILE      one scene's raw readings: every counter at both ends, the gauge and the GPU's level every second
//   energytrace row NAME FILE [MIN-PICTURES]   the scene's line; with fewer pictures a second than that it is VOID
//   energytrace slept NAME SECONDS FILE  the line of a system sleep, by the gauges' remaining charge
// FILE holds one reading a line (tests/test_energy.py makes some): T time, K a number, R a cluster's milliseconds at each clock, I a CPU's
// interrupts and ticks, P a process, G a gauge reading, U a look at the GPU, F the pictures.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "../piano-ux-goals/ux_trace.h"

static double nowMs(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static volatile sig_atomic_t gStop;
static void onStop(int sig) { (void)sig; gStop = 1; }

// ---- reading

// A sysctl's text. With ENERGY_STUBS (the host tests) the file of that name in that folder.
static char *readText(const char *name)
{
    const char *stubs = getenv("ENERGY_STUBS");
    size_t size = 0;
    char *text;
    if (stubs) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s.txt", stubs, name);
        FILE *f = fopen(path, "r");
        if (!f) return NULL;
        text = calloc(1, 1 << 20);
        if (text) (void)!fread(text, 1, (1 << 20) - 1, f);
        fclose(f);
        return text;
    }
    if (sysctlbyname(name, NULL, &size, NULL, 0) || !size) return NULL;
    size += size / 4 + 1024;
    text = calloc(1, size + 1);
    if (text && sysctlbyname(name, text, &size, NULL, 0)) { free(text); return NULL; }
    return text;
}

// The number after a key that starts a word: "mhz=" is not in "now_mhz=". NAN: not there.
static double after(const char *text, const char *key)
{
    const char *at = text;
    while (at && (at = strstr(at, key))) {
        const char c = at == text ? ' ' : at[-1];
        const char *v = at + strlen(key);
        if (strchr(" |:;,\n\t", c)) {
            char *end;
            const double d = strtod(v, &end);
            return end == v ? NAN : d;
        }
        at = v;
    }
    return NAN;
}

typedef struct { double at, ma, avg, mv, mah, external, temp, soc; } Gauge;   // at: the uptime in ms at which the driver read both gauges

static int property(io_registry_entry_t e, CFStringRef key, double *out)
{
    CFTypeRef v = IORegistryEntrySearchCFProperty(e, kIOServicePlane, key, kCFAllocatorDefault, kIORegistryIterateParents | kIORegistryIterateRecursively);
    int64_t n = 0;
    int ok = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) ok = CFNumberGetValue(v, kCFNumberSInt64Type, &n);
    else if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) { n = CFBooleanGetValue(v); ok = 1; }
    if (v) CFRelease(v);
    // A 32-bit number that was put into the registry unsigned.
    if (ok) *out = n > INT32_MAX && n <= UINT32_MAX ? (double)(int32_t)(uint32_t)n : (double)n;
    return ok;
}

static int readGauge(Gauge *g)
{
    if (getenv("ENERGY_STUBS")) {
        char *t = readText("gauge");
        const int n = t ? sscanf(t, "%lf %lf %lf %lf %lf %lf %lf %lf", &g->at, &g->ma, &g->avg, &g->mv, &g->mah, &g->external, &g->temp, &g->soc) : 0;
        free(t);
        return n == 8;
    }
    const io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!s) return 0;
    int ok = property(s, CFSTR("InstantAmperage"), &g->ma) && property(s, CFSTR("Voltage"), &g->mv);
    ok = ok && property(s, CFSTR("AppleRawCurrentCapacity"), &g->mah) && property(s, CFSTR("ExternalConnected"), &g->external);
    if (!property(s, CFSTR("Amperage"), &g->avg)) g->avg = NAN;
    if (!property(s, CFSTR("Temperature"), &g->temp)) g->temp = NAN;
    if (!property(s, CFSTR("CurrentCapacity"), &g->soc)) g->soc = NAN;
    g->temp /= 100;
    // The driver says when it read the packs. Without that, or while a pack did not answer, there is no reading to count.
    ok = ok && property(s, CFSTR("LastValidSampleUptimeMS"), &g->at);
    IOObjectRelease(s);
    return ok;
}

// ---- one scene

static const struct { const char *name, *sysctl, *key; } kNumbers[] = {
    {"skin_mC", "machdep.piano_cpufreq_state", "skin_mC="},
    {"profile", "machdep.piano_cpufreq_state", "profile="},
    {"launch_ms", "machdep.piano_cpufreq_state", "launch_boost_ms="},
    {"input_ms", "machdep.piano_cpufreq_state", "input_boost_ms="},
    {"cpuidle", "machdep.piano_cpuidle_level", ""},
    {"gpu_busy_us", "machdep.piano_gpu_busy", "busy_us "},
    {"gpu_submits", "machdep.piano_gpu_busy", "submits "},
    {"gpu_ifpc_ms", "machdep.piano_gpu_ifpc", "residency_ms_min "},
    {"gpu_slept_ms", "machdep.piano_gpu_idle_p1_state", "slept_ms="},
    {"wifi_irqs", "machdep.piano_wifi_msix_state", "irqs="},
    {"bt_turns", "machdep.piano_bt_poll_state", "turns="},
    {"touch_irqs", "machdep.piano_touch_native", "irq_events="},
    {"hz", "machdep.piano_dpu_idle_state", "hz="},
};

static void numbers(FILE *f, char side)
{
    char *text = NULL;
    const char *held = NULL;
    for (size_t i = 0; i < sizeof kNumbers / sizeof *kNumbers; i++) {
        if (!held || strcmp(held, kNumbers[i].sysctl)) { free(text); text = readText(held = kNumbers[i].sysctl); }
        if (!text) continue;
        double v = NAN;
        if (*kNumbers[i].key) v = after(text, kNumbers[i].key);
        else if (getenv("ENERGY_STUBS")) v = atof(text);
        else { int n; memcpy(&n, text, sizeof n); v = n; }
        if (!isnan(v)) fprintf(f, "K %c %s %.0f\n", side, kNumbers[i].name, v);
        if (i == 0) {                      // the two clusters' milliseconds at each clock since the start
            const char *at = text;
            for (int c = 0; c < 2 && (at = strstr(at, " res_ms=")); c++) {
                at += 8;
                fprintf(f, "R %c %d %.*s\n", side, c, (int)strcspn(at, " \n"), at);
            }
        }
        if (!strcmp(kNumbers[i].name, "gpu_busy_us")) {   // the GPU's, if the driver gives them (W-497)
            const char *at = strstr(text, "levels_ms ");
            if (at) fprintf(f, "R %c 2 %.*s\n", side, (int)strcspn(at + 10, " \n"), at + 10);
        }
    }
    free(text);
}

static void processors(FILE *f, char side)
{
    natural_t n = 0, m = 0;
    processor_info_array_t load = NULL, stat = NULL;
    mach_msg_type_number_t nl = 0, ns = 0;
    const mach_port_t host = mach_host_self();
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &n, &load, &nl)) return;
    if (host_processor_info(host, PROCESSOR_CPU_STAT64, &m, &stat, &ns)) m = 0;
    for (natural_t i = 0; i < n; i++) {
        const unsigned *l = (const unsigned *)load + i * CPU_STATE_MAX;
        processor_cpu_stat64_data_t s = {0};
        if (i < m) memcpy(&s, stat + i * PROCESSOR_CPU_STAT64_COUNT, sizeof s);
        fprintf(f, "I %c %u %llu %llu %llu %u %u\n", side, i, s.irq_ex_cnt, s.ipi_cnt, s.timer_cnt,
                l[CPU_STATE_USER] + l[CPU_STATE_SYSTEM] + l[CPU_STATE_NICE], l[CPU_STATE_IDLE]);
    }
    vm_deallocate(mach_task_self(), (vm_address_t)load, nl * sizeof(integer_t));
    if (m) vm_deallocate(mach_task_self(), (vm_address_t)stat, ns * sizeof(integer_t));
}

static void processes(FILE *f, char side)
{
    static pid_t pids[8192];
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    const int n = proc_listallpids(pids, sizeof pids);
    for (int i = -1; i < n; i++) {
        const pid_t pid = i < 0 ? 0 : pids[i];
        if (i >= 0 && !pid) continue;
        struct rusage_info_v4 r;
        struct proc_taskinfo t;
        char name[64] = "kernel_task";
        double ticks, wakes = 0;
        if (!proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&r)) {
            ticks = (double)(r.ri_user_time + r.ri_system_time);
            wakes = (double)(r.ri_interrupt_wkups + r.ri_pkg_idle_wkups);
        } else if (proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &t, sizeof t) == sizeof t) ticks = (double)(t.pti_total_user + t.pti_total_system);
        else continue;
        if (pid && proc_name(pid, name, sizeof name) <= 0) continue;
        fprintf(f, "P %c %d %.0f %.0f %s\n", side, pid, ticks * tb.numer / tb.denom / 1000, wakes, name);
    }
}

static void snapshot(FILE *f, char side)
{
    fprintf(f, "T %c %.1f\n", side, nowMs());
    numbers(f, side);
    processors(f, side);
    processes(f, side);
}

static void feed(UxTrace *tr, int first)
{
    char *text = readText("machdep.native_gop_flip_trace"), *save = NULL;
    if (!text) return;
    for (char *line = strtok_r(text, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) uxLine(tr, line);
    free(text);
    if (first && tr->n) {                  // what was shown before the scene is not its own; its newest entry keeps the numbering
        const uint64_t seq = tr->first + tr->n - 1;
        const UxPresent last = tr->p[tr->n - 1];
        memset(tr->p, 0, tr->n * sizeof *tr->p);
        tr->p[0] = last;
        tr->first = seq;
        tr->n = 1;
    }
}

static int sample(double seconds, const char *path)
{
    UxTrace tr = {0};
    double last = -1;
    char ready[1024];
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "energytrace: %s: %s\n", path, strerror(errno)); return 1; }
    signal(SIGTERM, onStop);
    signal(SIGINT, onStop);
    const pid_t parent = getppid();
    feed(&tr, 1);
    snapshot(f, 'A');
    const double t0 = nowMs();
    snprintf(ready, sizeof ready, "%s.ready", path);
    FILE *r = fopen(ready, "w");
    if (r) fclose(r);
    double now = t0;
    for (int i = 1; !gStop && getppid() == parent; i++) {
        const double next = fmin(t0 + i * 1000.0, t0 + seconds * 1000);
        while (!gStop && (now = nowMs()) < next) usleep((useconds_t)((next - now) * 1000) + 100);
        Gauge g;
        // Current() is the gauge's mean of the second before it was read: a reading of the scene's first second has the settling in it.
        if (readGauge(&g) && g.at != last && g.at > t0 + 1000) {
            last = g.at;
            fprintf(f, "G %.0f %.0f %.0f %.0f %.0f %.0f %.2f\n", g.at, g.ma, g.avg, g.mv, g.mah, g.external, g.temp);
        }
        char *gpu = readText("machdep.piano_gpu_state");
        if (gpu && !isnan(after(gpu, "mhz="))) fprintf(f, "U %.0f\n", after(gpu, "mhz="));
        free(gpu);
        feed(&tr, 0);                      // the ring keeps 256 presents, 1.8 s at 144 Hz
        if (now >= t0 + seconds * 1000) break;
    }
    snapshot(f, 'B');
    unsigned pictures = 0;
    for (size_t i = 0; i < tr.n; i++) pictures += tr.p[i].t > t0 && tr.p[i].t <= now && uxPicture(&tr.p[i]);
    if (tr.begun) fprintf(f, "F %u %u %.3f\n", pictures, uxLost(&tr, t0, now), (now - t0) / 1000);
    if (gStop) fprintf(f, "V it was stopped after %.0f s\n", (now - t0) / 1000);
    return fclose(f) != 0;
}

// ---- the line

enum { MAX_CLOCKS = 40, MAX_CPUS = 16, MAX_PROCESSES = 4096, MAX_READINGS = 4096 };
typedef struct { int pid; double us, wakes; char name[64]; } Proc;
typedef struct {
    double t[2], number[sizeof kNumbers / sizeof *kNumbers][2];
    char clocks[3][2][1200];            // cpu0-5, cpu6-7, the GPU
    double cpu[MAX_CPUS][2][5];            // interrupts, IPIs, timer, busy and idle ticks
    Proc proc[2][MAX_PROCESSES];
    int procs[2], cpus, gauges, looks;
    Gauge g[MAX_READINGS];
    double mhz[MAX_READINGS];
    double pictures, lost, shown;
    char why[200];
} Scene;

static int readScene(const char *path, Scene *s)
{
    FILE *f = fopen(path, "r");
    char line[2048];
    if (!f) return 0;
    for (size_t i = 0; i < sizeof kNumbers / sizeof *kNumbers; i++) s->number[i][0] = s->number[i][1] = NAN;
    s->pictures = NAN;
    while (fgets(line, sizeof line, f)) {
        char side = 0, name[64];
        int c, pid;
        double v[6];
        line[strcspn(line, "\n")] = 0;
        const int b = line[0] && line[1] && line[2] == 'B';
        if (sscanf(line, "T %c %lf", &side, &v[0]) == 2) s->t[b] = v[0];
        else if (sscanf(line, "K %c %63s %lf", &side, name, &v[0]) == 3) {
            for (size_t i = 0; i < sizeof kNumbers / sizeof *kNumbers; i++) if (!strcmp(name, kNumbers[i].name)) s->number[i][b] = v[0];
        } else if (sscanf(line, "R %c %d", &side, &c) == 2 && c >= 0 && c < 3) snprintf(s->clocks[c][b], sizeof s->clocks[c][b], "%s", line + 6);
        else if (sscanf(line, "I %c %d %lf %lf %lf %lf %lf", &side, &c, &v[0], &v[1], &v[2], &v[3], &v[4]) == 7 && c >= 0 && c < MAX_CPUS) {
            memcpy(s->cpu[c][b], v, sizeof s->cpu[c][b]);
            if (c >= s->cpus) s->cpus = c + 1;
        } else if (sscanf(line, "P %c %d %lf %lf %63[^\n]", &side, &pid, &v[0], &v[1], name) == 5 && s->procs[b] < MAX_PROCESSES) {
            Proc *p = &s->proc[b][s->procs[b]++];
            *p = (Proc){.pid = pid, .us = v[0], .wakes = v[1]};
            snprintf(p->name, sizeof p->name, "%s", name);
        } else if (line[0] == 'G' && s->gauges < MAX_READINGS) {
            Gauge *g = &s->g[s->gauges];
            s->gauges += sscanf(line, "G %lf %lf %lf %lf %lf %lf %lf", &g->at, &g->ma, &g->avg, &g->mv, &g->mah, &g->external, &g->temp) == 7;
        } else if (sscanf(line, "U %lf", &v[0]) == 1 && s->looks < MAX_READINGS) s->mhz[s->looks++] = v[0];
        else if (sscanf(line, "F %lf %lf %lf", &v[0], &v[1], &v[2]) == 3) { s->pictures = v[0]; s->lost = v[1]; s->shown = v[2]; }
        else if (line[0] == 'V' && line[1] == ' ') snprintf(s->why, sizeof s->why, "%s", line + 2);
    }
    fclose(f);
    return 1;
}

static double moved(const Scene *s, const char *name)
{
    for (size_t i = 0; i < sizeof kNumbers / sizeof *kNumbers; i++) if (!strcmp(name, kNumbers[i].name)) return s->number[i][1] - s->number[i][0];
    return NAN;
}
static double last(const Scene *s, const char *name)
{
    for (size_t i = 0; i < sizeof kNumbers / sizeof *kNumbers; i++) if (!strcmp(name, kNumbers[i].name)) return s->number[i][1];
    return NAN;
}

typedef struct { double value, share; } Share;
static int byShare(const void *a, const void *b) { const double x = ((const Share *)a)->share, y = ((const Share *)b)->share; return x < y ? 1 : x > y ? -1 : 0; }

// "384 MHz 61 %, 1785 MHz 22 %": the largest, at least 5 %, at most four.
static void shares(Share *v, int n, double all)
{
    int shown = 0;
    qsort(v, (size_t)n, sizeof *v, byShare);
    for (int i = 0; i < n && i < 4 && all > 0 && v[i].share / all >= 0.05; i++, shown++)
        printf("%s%.0f MHz %.0f %%", shown ? ", " : " ", v[i].value, v[i].share / all * 100);
    if (!shown) printf(" clocks unknown");
}

static int spent(const Scene *s, int c, Share *v, double *all)
{
    int n = 0;
    const char *a = s->clocks[c][0], *b = s->clocks[c][1];
    while (n < MAX_CLOCKS && *a && *b) {
        int la = 0, lb = 0;
        double ma, mb, ta, tb;
        if (sscanf(a, "%lf:%lf%n", &ma, &ta, &la) != 2 || sscanf(b, "%lf:%lf%n", &mb, &tb, &lb) != 2 || ma != mb) break;
        v[n++] = (Share){ma, tb - ta};
        *all += tb - ta;
        a += la + (a[la] == ',');
        b += lb + (b[lb] == ',');
    }
    return n;
}

static void clocks(const Scene *s, int c, int from, int to)
{
    Share v[MAX_CLOCKS];
    double all = 0, busy = 0, idle = 0;
    const int n = spent(s, c, v, &all);
    for (int i = from; i <= to && i < s->cpus; i++) { busy += s->cpu[i][1][3] - s->cpu[i][0][3]; idle += s->cpu[i][1][4] - s->cpu[i][0][4]; }
    printf(" | cpu%d-%d", from, to);
    if (busy + idle > 0) printf(" idle %.0f %%,", idle / (busy + idle) * 100);
    shares(v, n, all);
}

static int byUse(const void *a, const void *b) { const double x = ((const Proc *)a)->us, y = ((const Proc *)b)->us; return x < y ? 1 : x > y ? -1 : 0; }
static int byWakes(const void *a, const void *b) { const double x = ((const Proc *)a)->wakes, y = ((const Proc *)b)->wakes; return x < y ? 1 : x > y ? -1 : 0; }

static void top(Scene *s, double seconds)
{
    static Proc used[MAX_PROCESSES];
    int n = 0;
    double wakes = 0;
    for (int i = 0; i < s->procs[1]; i++) {
        Proc p = s->proc[1][i];
        for (int k = 0; k < s->procs[0]; k++)
            if (s->proc[0][k].pid == p.pid && !strcmp(s->proc[0][k].name, p.name)) { p.us -= s->proc[0][k].us; p.wakes -= s->proc[0][k].wakes; break; }
        wakes += p.wakes;
        used[n++] = p;
    }
    if (!n) return;
    qsort(used, (size_t)n, sizeof *used, byWakes);
    printf(" | wakeups %.0f/s:", wakes / seconds);
    for (int i = 0; i < n && i < 5 && used[i].wakes / seconds >= 1; i++) printf("%s %s %.0f", i ? "," : "", used[i].name, used[i].wakes / seconds);
    qsort(used, (size_t)n, sizeof *used, byUse);
    printf(" | most CPU:");
    for (int i = 0; i < n && i < 5; i++) printf("%s %s %.1f %%", i ? "," : "", used[i].name, used[i].us / seconds / 1e4);
}

static int voidLine(const char *name, const char *why) { printf("%-16s VOID  %s\n", name, why); return 0; }

static int row(const char *name, const char *path, double least)
{
    static Scene s;
    char why[200];
    if (!readScene(path, &s)) return voidLine(name, "no readings");
    if (*s.why) return voidLine(name, s.why);
    const double seconds = (s.t[1] - s.t[0]) / 1000;
    if (seconds <= 0) return voidLine(name, "the scene was not finished");
    double sum = 0, squares = 0, temp = NAN;
    const int n = s.gauges;
    for (int i = 0; i < n; i++) {
        if (s.g[i].external) return voidLine(name, "the charger was plugged in during it: the battery gave only a part of the power");
        const double mw = -s.g[i].ma * s.g[i].mv / 1000;
        sum += mw;
        squares += mw * mw;
        if (!isnan(s.g[i].temp)) temp = s.g[i].temp;
    }
    if (n < 6) { snprintf(why, sizeof why, "%d readings of the gauge in %.0f s, 6 needed", n, seconds); return voidLine(name, why); }
    const double rate = s.shown > 0 ? s.pictures / s.shown : NAN;
    if (least > 0 && isnan(rate)) return voidLine(name, "no flip trace: nothing says that the screen moved");
    if (least > 0 && rate < least) { snprintf(why, sizeof why, "%.1f pictures/s: the screen did not do what the scene asks for", rate); return voidLine(name, why); }
    // 95 % of the mean's scatter: Student's factor (1.96 + 2.37/f + 2.82/f^2 is within 1 % of the table from f = 5 on).
    const double mean = sum / n, f = n - 1, sd = sqrt(fmax(0, (squares - n * mean * mean) / f));
    const double error = (1.96 + 2.37 / f + 2.82 / f / f) * sd / sqrt(n);
    printf("%-16s %.0f mW +-%.0f | %d readings in %.0f s", name, mean, error, n, seconds);
    if (n > 1) printf(", charge %.0f mAh (+-2)", s.g[0].mah - s.g[n - 1].mah);
    if (s.cpus > 7) { clocks(&s, 0, 0, 5); clocks(&s, 1, 6, 7); }
    const double level = last(&s, "cpuidle");
    if (!isnan(level)) printf(" | idle state %s", level > 0 ? "ret (cpu6-7), WFI (cpu0-5)" : "WFI on all");
    Share v[MAX_CLOCKS];
    double all = 0;
    int levels = spent(&s, 2, v, &all);
    if (all <= 0) levels = 0;
    const int looked = levels == 0;        // an older driver: one look a second, which beats with what is drawn once a second
    for (int i = 0; looked && i < s.looks; i++) {
        int k = 0;
        while (k < levels && v[k].value != s.mhz[i]) k++;
        if (k == levels) { if (levels == MAX_CLOCKS) continue; v[levels++] = (Share){s.mhz[i], 0}; }
        v[k].share++;
    }
    printf(" | GPU");
    shares(v, levels, looked ? s.looks : all);
    const double busy = moved(&s, "gpu_busy_us"), ifpc = moved(&s, "gpu_ifpc_ms"), slept = moved(&s, "gpu_slept_ms"), submits = moved(&s, "gpu_submits");
    if (busy >= 0) printf(", busy %.0f %%", busy / seconds / 1e4);
    if (ifpc >= 0) printf(", off between frames %.0f %%", ifpc / seconds / 10);
    if (slept >= 0) printf(", asleep %.0f %%", slept / seconds / 10);
    if (submits >= 0) printf(", %.0f jobs/s", submits / seconds);
    if (!isnan(last(&s, "hz"))) printf(" | panel %.0f Hz", last(&s, "hz"));
    if (!isnan(rate)) { printf(", %.1f pictures/s", rate); if (s.lost > 0) printf(" (%.0f presents not read)", s.lost); }
    double irq = 0, ipi = 0, timer = 0;
    for (int i = 0; i < s.cpus; i++) {
        irq += s.cpu[i][1][0] - s.cpu[i][0][0];
        ipi += s.cpu[i][1][1] - s.cpu[i][0][1];
        timer += s.cpu[i][1][2] - s.cpu[i][0][2];
    }
    // irq_ex_cnt has the timer's and the IPIs in it (powermetrics on tablet 1, 2026-12-03: 885 = 146 + 608 + the devices' 131).
    if (irq + ipi + timer > 0) {
        printf(" | interrupts/s: timer %.0f, between CPUs %.0f", timer / seconds, ipi / seconds);
        if (irq >= ipi + timer) printf(", devices %.0f", (irq - ipi - timer) / seconds);
        const double wifi = moved(&s, "wifi_irqs"), touch = moved(&s, "touch_irqs"), bt = moved(&s, "bt_turns");
        if (wifi >= 0) printf(", Wi-Fi %.0f", wifi / seconds);
        if (touch >= 0) printf(", touch %.0f", touch / seconds);
        if (bt >= 0) printf(", Bluetooth looks %.0f", bt / seconds);
    }
    top(&s, seconds);
    printf(" | skin %.1f C, battery %.1f C", last(&s, "skin_mC") / 1000, temp);
    if (moved(&s, "launch_ms") > 0) printf(" | clocks raised for an app start for %.0f ms", moved(&s, "launch_ms"));
    printf("\n");
    return 0;
}

// FILE: one line before and one after: `battery`'s, then wall=SECONDS suspends=N asleep_ms=MS cxsd=ENTRIES from machdep.piano_sleep.
// The remaining charge is good to 2 mAh; its last reading before and the first after are up to 5 s off the sleep, which is 1 mAh more.
static int slept(const char *name, double asked, const char *path)
{
    static const char *const keys[] = {"mah=", "mv=", "external=", "wall=", "suspends=", "asleep_ms=", "cxsd="};
    enum { MAH, MV, EXTERNAL, WALL, SUSPENDS, ASLEEP, CX, KEYS };
    FILE *f = fopen(path, "r");
    char line[600], why[200];
    double v[2][KEYS], by[KEYS];
    int lines = 0;
    while (f && lines < 2 && fgets(line, sizeof line, f)) {
        for (int k = 0; k < KEYS; k++) v[lines][k] = after(line, keys[k]);
        lines++;
    }
    if (f) fclose(f);
    if (lines < 2) return voidLine(name, "no readings before and after");
    for (int k = 0; k < KEYS; k++) if (isnan(by[k] = v[1][k] - v[0][k])) { snprintf(why, sizeof why, "no %s before or after", keys[k]); return voidLine(name, why); }
    if (v[0][EXTERNAL] || v[1][EXTERNAL]) return voidLine(name, "the charger was plugged in: the numbers are void");
    const double s = by[ASLEEP] / 1000, volts = (v[0][MV] + v[1][MV]) / 2000;
    if (by[SUSPENDS] < 1 || s < 0.8 * asked) {
        snprintf(why, sizeof why, "asleep for %.0f of %.0f s in %.0f suspends", s, asked, by[SUSPENDS]);
        return voidLine(name, why);
    }
    const double mah = v[0][MAH] - v[1][MAH];
    printf("%-16s %.0f mW +-%.0f | charge %.0f mAh (+-3) in %.0f s asleep, %.0f suspends, awake around them for %.0f s (in the number), CX off %.0f times\n", name,
           mah * volts * 3600 / s, 3 * volts * 3600 / s, mah, s, by[SUSPENDS], fmax(0, by[WALL] - s), by[CX]);
    return 0;
}

// ---- small things for the script

static int battery(void)
{
    Gauge g = {0};
    if (!readGauge(&g)) { fprintf(stderr, "energytrace: no complete reading of the two gauges\n"); return 1; }
    printf("external=%.0f soc=%.0f mah=%.0f ma=%.0f mv=%.0f temp=%.1f at=%.0f\n", g.external, g.soc, g.mah, g.ma, g.mv, g.temp, g.at);
    return 0;
}

static int automatic(const char *want)
{
    // PianoBacklight publishes under Apple's class name; its own name is an older build's.
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoBacklight"));
    if (!s) s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleARMBacklight"));
    double now = -1;
    if (s && !property(s, CFSTR("piano-backlight-auto-requested"), &now)) now = -1;
    int rc = 0;
    if (!want) printf("%.0f\n", now);
    else if (s) {
        const int v = atoi(want) != 0;
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &v);
        const void *k[] = {CFSTR("piano-backlight-auto")}, *x[] = {n};
        CFDictionaryRef d = CFDictionaryCreate(NULL, k, x, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        rc = IORegistryEntrySetCFProperties(s, d) != KERN_SUCCESS;
        CFRelease(d);
        CFRelease(n);
    } else rc = 1;
    if (s) IOObjectRelease(s);
    return rc;
}

int main(int c, char **v)
{
    const char *op = c > 1 ? v[1] : "";
    if (!strcmp(op, "battery") && c == 2) return battery();
    if (!strcmp(op, "auto") && c <= 3) return automatic(c == 3 ? v[2] : NULL);
    if (!strcmp(op, "sample") && c == 4 && atof(v[2]) > 0) return sample(atof(v[2]), v[3]);
    if (!strcmp(op, "row") && (c == 4 || c == 5)) return row(v[2], v[3], c == 5 ? atof(v[4]) : 0);
    if (!strcmp(op, "slept") && c == 5) return slept(v[2], atof(v[3]), v[4]);
    fprintf(stderr, "usage: see the head of energytrace.c\n");
    return 64;
}
