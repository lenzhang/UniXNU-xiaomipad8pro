// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027, Leo Zhang. All rights reserved.
// New memory, fork and program start after k27 0236 and 0237 (W-456).
//   newmem rows [ROUNDS=60]                 what they cost, in cycles of the CPU
//   newmem check [SECONDS=35] [LIMIT_MB]    is memory right: writes, forks, writes again, compares, while memory is short
//   newmem broken                           the check with one word changed behind its back: must say FAIL
// The clock moves between 2.4 and 4.1 GHz, so each sample is taken between two looks at the clock (a chain of additions, one a cycle).
// Exit: 0 PASS, 1 FAIL, 2 usage or no result, 3 nothing was wrong but memory never got short.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
enum { USER = 16384, SUB = 4096, SUBS = USER / SUB, WORDS = SUB / 8, PAGES = 128, PIECES = PAGES * SUBS, AGED = 24 };

static uint64_t ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint64_t next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; return *s ^= *s << 17; }

// ---- rows ----

static double ghz(void) {
    uint64_t n = 4000000, x = 1, start = ns();
    __asm__ volatile("1: add %1,%1,#1\n add %1,%1,#1\n add %1,%1,#1\n add %1,%1,#1\n add %1,%1,#1\n add %1,%1,#1\n add %1,%1,#1\n"
                     "add %1,%1,#1\n subs %0,%0,#8\n b.ne 1b\n" : "+r"(n), "+r"(x) : : "cc");
    return 4000000.0 / (double)(ns() - start);
}

static long faults(void) {
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_minflt;
}

enum { FILL, TOUCH, FORK, START, CALL, ROWS };
static const struct { const char *name; int times; } row[ROWS] = {
    {"new memory, 16 KiB written", 2000}, {"new memory, 1 byte in 16 KiB", 2000}, {"fork + exit + wait", 15},
    {"program start (/usr/bin/true)", 10}, {"getppid (for comparison)", 20000},
};

static bool work(int kind, long *taken) {
    if (kind == FILL || kind == TOUCH) {
        size_t bytes = (size_t)row[kind].times * USER;
        long before = faults();
        char *m = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) return false;
        if (kind == FILL) memset(m, 1, bytes);
        else for (size_t i = 0; i < bytes; i += USER) m[i] = 1;
        __asm__ volatile("" : : "r"(m) : "memory");
        *taken += faults() - before;
        return !munmap(m, bytes);
    }
    for (int i = 0; i < row[kind].times; i++) {
        if (kind == CALL) { (void)getppid(); continue; }
        static char *const argv[] = {"true", NULL};
        pid_t pid = -1;
        int status;
        if (kind == FORK) { if (!(pid = fork())) _exit(0); }
        else if (posix_spawn(&pid, "/usr/bin/true", NULL, NULL, argv, environ)) return false;
        if (pid < 0 || waitpid(pid, &status, 0) != pid || status) return false;
    }
    return true;
}

static int ascending(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static int rows(int rounds) {
    double *cycles[ROWS], *clock = calloc((size_t)rounds * ROWS, sizeof *clock);
    long taken[ROWS] = {0};
    for (int k = 0; k < ROWS; k++) cycles[k] = calloc((size_t)rounds, sizeof(double));
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (int r = 0; r < rounds; r++) {
        for (int k = 0; k < ROWS; k++) {
            double before = ghz();
            uint64_t start = ns();
            if (!work(k, &taken[k])) { fprintf(stderr, "%s: %s\n", row[k].name, strerror(errno)); return 2; }
            double each = (double)(ns() - start) / row[k].times, after = ghz();
            clock[r * ROWS + k] = (before + after) / 2;
            cycles[k][r] = each * (before + after) / 2;
        }
    }
    qsort(clock, (size_t)rounds * ROWS, sizeof *clock, ascending);
    printf("clock %.2f GHz (%.2f to %.2f), %d rounds\n", clock[rounds * ROWS / 2], clock[0], clock[rounds * ROWS - 1], rounds);
    printf("%-34s %10s %10s %10s\n", "cycles each", "middle", "quarter", "3 quarters");
    for (int k = 0; k < ROWS; k++) {
        qsort(cycles[k], (size_t)rounds, sizeof(double), ascending);
        printf("%-34s %10.0f %10.0f %10.0f\n", row[k].name, cycles[k][rounds / 2], cycles[k][rounds / 4], cycles[k][rounds * 3 / 4]);
    }
    // The count does not depend on the clock: 4 without 0236, 1 with it and on a Mac.
    printf("%-34s %10.2f\n", "faults for 16 KiB written", (double)taken[FILL] / rounds / row[FILL].times);
    return 0;
}

// ---- check ----

static bool breaks;
static int wrong;

static void bad(const char *what, const void *at, uint64_t is, uint64_t should) {
    if (wrong++ < 4) fprintf(stderr, "WRONG %s at %p: %llx, not %llx (pid %d)\n", what, at, (unsigned long long)is, (unsigned long long)should, getpid());
}

// A piece of memory and what each of its kernel pages should hold: 0 is all zeros, anything else a pattern of that number.
struct piece { uint64_t *m; uint64_t tag[PIECES]; };

static uint64_t word(uint64_t tag, unsigned i) { return tag ? (tag + i) * 0x9e3779b97f4a7c15ull | 1 : 0; }

static void put(struct piece *p, unsigned sub, uint64_t tag) {
    uint64_t *w = p->m + (size_t)sub * WORDS;
    for (unsigned i = 0; i < WORDS; i++) w[i] = word(tag, i);
    p->tag[sub] = tag;
}

static void compare(const char *what, const struct piece *p) {
    for (unsigned s = 0; s < PIECES; s++) {
        const uint64_t *w = p->m + (size_t)s * WORDS;
        for (unsigned i = 0; i < WORDS; i++) {
            if (w[i] != word(p->tag[s], i)) { bad(what, w + i, w[i], word(p->tag[s], i)); break; }
        }
    }
}

// Runs of one to six kernel pages from anywhere: what the kernel fills beside them has to read as zeros.
static void scribble(struct piece *p, uint64_t *s, unsigned runs) {
    while (runs--) {
        unsigned at = (unsigned)(next(s) % PIECES), n = 1 + (unsigned)(next(s) % 6);
        for (; n-- && at < PIECES; at++) put(p, at, next(s) >> 1 | 1);
    }
}

static bool fresh(struct piece *p) {
    memset(p->tag, 0, sizeof p->tag);
    p->m = mmap(NULL, (size_t)PAGES * USER, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p->m == MAP_FAILED) { p->m = NULL; bad("mmap", NULL, (uint64_t)errno, 0); }
    return p->m;
}
static void drop(struct piece *p) { if (p->m) munmap(p->m, (size_t)PAGES * USER); p->m = NULL; }

// Four threads write the four kernel pages of the same new program pages at the same moment.
struct racer { struct piece *p; unsigned k; uint64_t tag; atomic_int *go; };
static void *race(void *x) {
    struct racer *r = x;
    atomic_fetch_add(r->go, 1);
    while (atomic_load(r->go) < SUBS) {}
    for (unsigned s = r->k; s < PIECES; s += SUBS) put(r->p, s, r->tag + s);
    return NULL;
}
static void races(struct piece *p, uint64_t *s) {
    atomic_int go = 0;
    pthread_t t[SUBS];
    struct racer r[SUBS];
    for (unsigned k = 0; k < SUBS; k++) {
        r[k] = (struct racer){p, k, next(s) >> 8 | 1, &go};
        if (pthread_create(&t[k], NULL, race, &r[k])) { fprintf(stderr, "no thread: %s\n", strerror(errno)); _exit(2); }
    }
    for (unsigned k = 0; k < SUBS; k++) pthread_join(t[k], NULL);
}

// Both sides write after the fork, at the same time; each must see the state of the fork and its own writes, nothing else.
static void forks(struct piece *p, uint64_t *s) {
    uint64_t mine = next(s);
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        wrong = 0;
        scribble(p, &mine, 60);
        compare("in the child", p);
        _exit(wrong != 0);
    }
    if (pid < 0) return;    // no process to be had while memory is short: not an error of memory
    scribble(p, s, 60);
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || (WIFEXITED(status) && WEXITSTATUS(status))) bad("the child's result", p->m, (uint64_t)status, 0);
    compare("in the parent after a fork", p);
}

// A hole next to written pages: a fill that runs over the end of a mapping would show in what is mapped there next.
static void holes(struct piece *p, uint64_t *s) {
    unsigned page = (unsigned)(next(s) % PAGES);
    void *at = p->m + (size_t)page * SUBS * WORDS;
    if (mprotect(at, USER, PROT_READ)) bad("mprotect", at, (uint64_t)errno, 0);
    if (mmap(at, USER, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != at) { bad("map again", at, (uint64_t)errno, 0); return; }
    for (unsigned k = 0; k < SUBS; k++) p->tag[page * SUBS + k] = 0;
    if (page) { put(p, page * SUBS - 2, next(s) | 1); put(p, page * SUBS - 1, next(s) | 1); }
}

static int worker(uint64_t seed, uint64_t end) {
    static struct piece aged[AGED], p;
    uint64_t s = seed * 0x9e3779b97f4a7c15ull | 1;
    unsigned long done = 0;
    while (ns() < end && !wrong) {
        if (!fresh(&p)) break;
        if (done % 4 == 3) races(&p, &s);
        else scribble(&p, &s, done % 4 == 2 ? 400 : 40);
        compare("new memory", &p);
        if (breaks && seed == 1) p.m[next(&s) % (PIECES * WORDS)] ^= 1;
        forks(&p, &s);
        holes(&p, &s);
        compare("beside a hole", &p);
        // Kept for a while, so that the compressor takes it and gives it back.
        struct piece *old = &aged[done++ % AGED];
        if (old->m) { compare("after a while", old); scribble(old, &s, 20); forks(old, &s); drop(old); }
        *old = p;
    }
    for (unsigned i = 0; i < AGED; i++) if (aged[i].m) { compare("at the end", &aged[i]); drop(&aged[i]); }
    printf("%lu ", done);
    fflush(stdout);
    return wrong != 0;
}

static int64_t footprint(void) {
    task_vm_info_data_t info;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) ? -1 : (int64_t)info.phys_footprint;
}

// The accounts: written memory counts once for each page, and nothing stays behind.
static void accounts(void) {
    const int64_t size = 64 << 20, slack = 1 << 20;
    int64_t base = footprint();
    for (int i = 0; i < 20; i++) {
        char *m = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) { bad("mmap", NULL, (uint64_t)errno, 0); return; }
        memset(m, 1, (size_t)size);
        int64_t full = footprint() - base;
        munmap(m, (size_t)size);
        int64_t left = footprint() - base;
        if (llabs(full - size) > slack) bad("footprint of 64 MiB", m, (uint64_t)full, (uint64_t)size);
        if (llabs(left) > slack) bad("footprint after it is gone", m, (uint64_t)left, 0);
    }
}

static int pressure(void) {
    int level = 0;
    size_t n = sizeof level;
    return sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &n, NULL, 0) ? 0 : level;
}

static uint64_t compressed(void) {
    vm_statistics64_data_t vm;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    return host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &n) ? 0 : vm.compressions;
}

// Takes memory that does not compress until the system says it is short (level 2, not 4), up to the limit. Gone with its parent.
static void hog(uint64_t limit, uint64_t end) {
    const size_t step = 32 << 20;
    uint64_t s = 88172645463325252ull, held = 0;
    while (ns() < end && getppid() != 1) {
        if (pressure() >= 2 || held + step > limit) { usleep(50000); continue; }
        uint64_t *m = mmap(NULL, step, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (m == MAP_FAILED) { usleep(50000); continue; }
        for (size_t i = 0; i < step / 8; i++) m[i] = next(&s);
        held += step;
    }
    _exit(0);
}

static int check(int seconds, uint64_t limit) {
    accounts();
    int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t start = ns(), end = start + (uint64_t)seconds * 1000000000ull, before = compressed();
    pid_t eater = -1, pid[64];
    int n = cpus < 1 ? 1 : cpus > 64 ? 64 : cpus, level = 0, failed = 0;
    printf("pieces of memory by each of %d processes: ", n);
    fflush(stdout);
    if (limit && !(eater = fork())) hog(limit, end);
    for (int i = 0; i < n; i++) {
        if (!(pid[i] = fork())) exit(worker((uint64_t)i + 1, end));
        if (pid[i] < 0) { fprintf(stderr, "fork: %s\n", strerror(errno)); failed++; }
    }
    while (ns() < end) { int now = pressure(); if (now > level) level = now; usleep(100000); }
    for (int i = 0; i < n; i++) {
        int status = 0;
        if (pid[i] > 0 && (waitpid(pid[i], &status, 0) != pid[i] || status)) {
            if (WIFSIGNALED(status)) fprintf(stderr, "WRONG process %d ended by signal %d\n", pid[i], WTERMSIG(status));
            failed++;
        }
    }
    uint64_t mb = (compressed() - before) * vm_kernel_page_size >> 20;
    if (eater > 0) { kill(eater, SIGKILL); waitpid(eater, NULL, 0); }
    bool is_short = level >= 2 || mb >= 256;
    printf("\nmemory: pressure level %d, %llu MiB compressed%s\n", level, (unsigned long long)mb, is_short ? "" : ": it never got short");
    if (failed || wrong) { printf("FAIL: %d processes, %d accounts\n", failed, wrong); return 1; }
    if (!is_short) { printf("NOT COMPLETE: nothing wrong, but not under memory pressure\n"); return 3; }
    printf("PASS\n");
    return 0;
}

int main(int argc, char **argv) {
    if (getpagesize() != USER) { fprintf(stderr, "built for pages of %d bytes\n", USER); return 2; }
    const char *what = argc > 1 ? argv[1] : "";
    int n = argc > 2 ? atoi(argv[2]) : 0;
    if (!strcmp(what, "rows") && n >= 0 && n <= 1000) return rows(n ? n : 60);
    if (!strcmp(what, "broken")) { breaks = true; return check(3, 0); }
    if (!strcmp(what, "check") && n >= 0 && n <= 3600) {
        uint64_t memory = 0;
        size_t size = sizeof memory;
        sysctlbyname("hw.memsize", &memory, &size, NULL, 0);
        return check(n ? n : 35, argc > 3 ? strtoull(argv[3], NULL, 10) << 20 : memory / 4 * 3);
    }
    fprintf(stderr, "usage: %s rows [ROUNDS] | check [SECONDS] [LIMIT_MB] | broken\n", argv[0]);
    return 2;
}
