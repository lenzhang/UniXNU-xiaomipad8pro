// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// piano-cpu-hold: what the CPU clock lease does (machdep.piano_cpufreq_hold_ms, docs/drivers/thermal.md). Any user.
//   piano-cpu-hold turns [SECONDS]   the work of a program that waits for the NPU: every thread sleeps 60 ms, then does a fixed count of
//                                    dependent additions (one a cycle). Without and with the lease in turns of 2 s, 12 s in all:
//                                    per cluster the clock over the first 0.2 million additions and over all 8 million, medians
//   piano-cpu-hold power [SECONDS]   the battery's power at rest without and with the lease, 24 s each: the charger must be out
//   piano-cpu-hold hold SECONDS      only keeps the lease, for another meter (piano-energy)
// Build: clang -O2 -arch arm64 -mmacosx-version-min=14.0 -framework CoreFoundation -framework IOKit -o piano-cpu-hold piano-cpu-hold.c
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

enum { kThreads = 8, kTurns = 4096, kFirst = 200000, kAll = 8000000, kIdleUs = 60000, kBlockMs = 2000, kLeaseMs = 1000 };
typedef struct { int held, cluster; double first, all; } Turn;
static Turn gTurns[kThreads][kTurns];
static int gCount[kThreads];
static volatile int gStop, gHeld = -1;   // -1: between two blocks, a turn that touches it does not count

static double nowMs(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static int lease(int ms) { return sysctlbyname("machdep.piano_cpufreq_hold_ms", NULL, NULL, &ms, sizeof ms); }
static void giveBack(int s) { (void)s; lease(0); _exit(1); }

static uint64_t add(uint64_t n)
{
    uint64_t x = 0;
    __asm__ volatile("1: add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n add %0, %0, #1\n"
                     " add %0, %0, #1\n add %0, %0, #1\n subs %1, %1, #8\n b.ne 1b" : "+r"(x), "+r"(n) : : "cc");
    return x;
}

static void *work(void *arg)
{
    const int me = (int)(intptr_t)arg;
    while (!gStop && gCount[me] < kTurns) {
        const int held = gHeld;
        usleep(kIdleUs);
        size_t a = 0, b = 0;
        pthread_cpu_number_np(&a);
        const double t0 = nowMs();
        add(kFirst);
        const double t1 = nowMs();
        add(kAll - kFirst);
        const double t2 = nowMs();
        pthread_cpu_number_np(&b);
        if (held < 0 || held != gHeld || (a >= 6) != (b >= 6)) continue;
        gTurns[me][gCount[me]++] = (Turn){held, a >= 6, kFirst / (t1 - t0) / 1e3, kAll / (t2 - t0) / 1e3};
    }
    return NULL;
}

static int order(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double median(double *v, int n) { qsort(v, (size_t)n, sizeof *v, order); return n ? v[n / 2] : 0; }

static int turns(int seconds)
{
    pthread_t t[kThreads];
    for (int i = 0; i < kThreads; ++i) pthread_create(&t[i], NULL, work, (void *)(intptr_t)i);
    const double end = nowMs() + seconds * 1e3;
    for (int held = 0; nowMs() < end; held = !held) {
        if (lease(held ? kLeaseMs : 0)) return perror("piano_cpufreq_hold_ms"), 1;
        usleep(20000);
        gHeld = held;
        for (const double stop = nowMs() + kBlockMs; nowMs() < stop; usleep(200000))
            if (held) lease(kLeaseMs);
        gHeld = -1;
    }
    gStop = 1;
    for (int i = 0; i < kThreads; ++i) pthread_join(t[i], NULL);
    lease(0);
    static double first[kThreads * kTurns], all[kThreads * kTurns];
    for (int c = 0; c < 2; ++c)
        for (int held = 0; held < 2; ++held) {
            int n = 0;
            for (int i = 0; i < kThreads; ++i)
                for (int k = 0; k < gCount[i]; ++k)
                    if (gTurns[i][k].cluster == c && gTurns[i][k].held == held) first[n] = gTurns[i][k].first, all[n++] = gTurns[i][k].all;
            const double whole = median(all, n);
            printf("cluster=%d lease=%d turns=%d first_mhz=%.0f mhz=%.0f ms=%.2f\n", c, held, n, median(first, n), whole, n ? kAll / whole / 1e3 : 0);
        }
    return 0;
}

static long long number(io_service_t s, CFStringRef key)
{
    long long v = -1;
    CFTypeRef p = IORegistryEntryCreateCFProperty(s, key, NULL, 0);
    if (p && CFGetTypeID(p) == CFNumberGetTypeID()) CFNumberGetValue(p, kCFNumberLongLongType, &v);
    if (p && CFGetTypeID(p) == CFBooleanGetTypeID()) v = CFBooleanGetValue(p);
    if (p) CFRelease(p);
    return v;
}

static int power(int seconds)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSmartBattery"));
    if (!s || number(s, CFSTR("ExternalConnected")) != 0) return fprintf(stderr, "no battery, or the charger is in\n"), 1;
    for (int held = 0; held < 2; ++held) {
        double sum = 0, low = 1e9, high = -1e9;
        int n = 0;
        if (lease(held ? kLeaseMs * 2 : 0)) return perror("piano_cpufreq_hold_ms"), 1;
        // A reading counts when it is new and began after the clocks had settled.
        long long seen = number(s, CFSTR("LastValidSampleUptimeMS"));
        const double begin = nowMs();
        for (double t = begin; t < begin + seconds * 1e3; t = nowMs()) {
            if (held) lease(kLeaseMs * 2);
            sleep(1);
            const long long at = number(s, CFSTR("LastValidSampleUptimeMS"));
            if (at == seen) continue;
            seen = at;
            if (nowMs() - begin < 3000) continue;
            const double mw = -(double)number(s, CFSTR("InstantAmperage")) * (double)number(s, CFSTR("Voltage")) / 1e3;
            sum += mw;
            if (mw < low) low = mw;
            if (mw > high) high = mw;
            ++n;
        }
        printf("lease=%d readings=%d mw=%.0f min=%.0f max=%.0f\n", held, n, n ? sum / n : 0, n ? low : 0, n ? high : 0);
        fflush(stdout);
    }
    lease(0);
    return 0;
}

int main(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    const int seconds = argc > 2 ? atoi(argv[2]) : 0;
    signal(SIGINT, giveBack);
    signal(SIGTERM, giveBack);
    if (!strcmp(what, "turns")) return turns(seconds > 0 ? seconds : 12);
    if (!strcmp(what, "power")) return power(seconds > 0 ? seconds : 24);
    if (!strcmp(what, "hold") && seconds > 0) {
        for (const double end = nowMs() + seconds * 1e3; nowMs() < end; sleep(1))
            if (lease(kLeaseMs * 2)) return perror("piano_cpufreq_hold_ms"), 1;
        return lease(0);
    }
    return fprintf(stderr, "usage: piano-cpu-hold turns [SECONDS] | power [SECONDS] | hold SECONDS\n"), 2;
}
