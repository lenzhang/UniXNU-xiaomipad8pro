// SPDX-License-Identifier: GPL-2.0-or-later
// Darwin arm64. New pthreads, ordinary private mappings and clock reads only.
#include <errno.h>
#include <limits.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { BLOCKS = 1024, WORKERS = 3, CALLS = 32768 };
static double ns_per_tick;
static bool piano, trace_parent;

static void check(int error, const char *op)
{
    if (error) {
        fprintf(stderr, "%s failed (%d)\n", op, error);
        exit(1);
    }
}

static int cpu(void)
{
    size_t n;
    return pthread_cpu_number_np(&n) || n > INT_MAX ? -1 : (int)n;
}

static int cluster(int n)
{
    return piano && n >= 0 && n < 8 ? n >= 6 : -1;
}

struct transition {
    int block, cpu;
    uint64_t tick;
};

struct burst {
    struct transition runs[BLOCKS + 1];
    uint64_t tid, end, work;
    int count, blocks;
    qos_class_t qos;
};

static void *compute(void *arg)
{
    struct burst *b = arg;
    int last = -2;
    uint64_t work = 0;
    // Sample immediately. Timestamp only changes so a scaled clock doesn't
    // insert an exception into each block. The final sample owns no work.
    for (int i = 0; i <= b->blocks; ++i) {
        int n = cpu();
        if (n != last) {
            b->runs[b->count++] = (struct transition){i, n, mach_absolute_time()};
            last = n;
        }
        if (i == b->blocks) break;
        for (int j = 0; j < 256; ++j)
            __asm__ volatile(".rept 256\n add %0, %0, #1\n .endr" : "+r"(work));
    }
    b->end = mach_absolute_time();
    b->work = work;
    b->qos = qos_class_self();
    check(pthread_threadid_np(NULL, &b->tid), "thread id");
    return NULL;
}

static void print_burst(const struct burst *b, uint64_t start, int group, int worker)
{
    int base = 0, prime = 0, crosses = 0;
    double first_prime = -1;
    check(b->work != (uint64_t)b->blocks * 65536, "work");
    printf("{\"kind\":\"burst\",\"group\":%d,\"worker\":%d,\"tid\":%llu,\"qos\":%u,"
           "\"blocks\":%d,\"end_ns\":%.0f,\"runs\":[",
           group, worker, b->tid, (unsigned)b->qos, b->blocks, (b->end - start) * ns_per_tick);
    for (int i = 0; i < b->count; ++i) {
        struct transition t = b->runs[i];
        int c = cluster(t.cpu);
        int blocks = (i + 1 < b->count ? b->runs[i+1].block : b->blocks) - t.block;
        if (c == 0) base += blocks;
        if (c == 1) {
            prime += blocks;
            if (first_prime < 0) first_prime = (t.tick - b->runs[0].tick) * ns_per_tick;
        }
        if (i && c >= 0 && cluster(b->runs[i-1].cpu) == 1 - c) ++crosses;
        printf("%s[%d,%d,%.0f]", i ? "," : "", t.block, t.cpu, (t.tick - start) * ns_per_tick);
    }
    printf("],\"d0_blocks\":%d,\"d1_blocks\":%d,\"unknown_blocks\":%d,"
           "\"crossings\":%d,\"first_d1_ns\":%.0f}\n",
           base, prime, b->blocks - base - prime, crosses, first_prime);
}

static task_events_info_data_t events(void)
{
    task_events_info_data_t e = {0};
    mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
    check(task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&e, &count), "task_info");
    return e;
}

static int delta(int a, int b)
{
    return a < 0 || b < a || b == INT_MAX ? -1 : b - a;
}

static void counters(task_events_info_data_t a, task_events_info_data_t b)
{
    printf(",\"faults\":%d,\"cow\":%d,\"pageins\":%d,\"csw\":%d,\"mach_calls\":%d,\"unix_calls\":%d}\n",
           delta(a.faults,b.faults), delta(a.cow_faults,b.cow_faults), delta(a.pageins,b.pageins),
           delta(a.csw,b.csw), delta(a.syscalls_mach,b.syscalls_mach), delta(a.syscalls_unix,b.syscalls_unix));
}

static void launch(int group, int width, const pthread_attr_t *attr)
{
    static struct burst workers[WORKERS];
    memset(workers, 0, sizeof(workers));
    pthread_t threads[WORKERS];
    // In alternate triples the first two workers stop after half the work,
    // giving the third a chance to observe newly idle CPUs at quantum expiry.
    for (int i = 0; i < width; ++i)
        workers[i].blocks = width == 3 && i < 2 && group % 2 ? BLOCKS / 2 : BLOCKS;
    struct { int cpu; uint64_t tick; } parent[WORKERS + 1];
    uint64_t tid = 0;
    if (trace_parent) check(pthread_threadid_np(NULL, &tid), "parent thread id");
    task_events_info_data_t a = events();
    uint64_t start = mach_absolute_time();
    for (int i = 0; i <= width; ++i) {
        // One endpoint per create plus the instant before the first join.
        if (trace_parent) {
            parent[i].cpu = cpu();
            parent[i].tick = mach_absolute_time();
        }
        if (i == width) break;
        check(pthread_create(&threads[i], attr, compute, &workers[i]), "pthread_create");
    }
    for (int i = 0; i < width; ++i)
        check(pthread_join(threads[i], NULL), "pthread_join");
    task_events_info_data_t b = events();
    printf("{\"kind\":\"group\",\"group\":%d,\"mode\":\"%s\",\"width\":%d",
           group, attr ? "default" : "plain", width);
    counters(a, b);
    if (trace_parent) {
        printf("{\"kind\":\"parent\",\"group\":%d,\"tid\":%llu,\"start_tick\":%llu,\"before_create_ns\":[",
               group, tid, start);
        for (int i = 0; i < width; ++i)
            printf("%s[%d,%.0f]", i ? "," : "", parent[i].cpu, (parent[i].tick - start) * ns_per_tick);
        printf("],\"before_join_ns\":[%d,%.0f]}\n", parent[width].cpu,
               (parent[width].tick - start) * ns_per_tick);
    }
    for (int i = 0; i < width; ++i) print_burst(&workers[i], start, group, i);
}

// Same Darwin arm64 leaf as libsystem_kernel's time fallback. Keep a
// function-call boundary for the SVC clobbers. Count these calls explicitly,
// since XNU handles -3 before incrementing thread->syscalls_mach.
extern uint64_t direct_time(void);
__asm__(".text\n.p2align 2\n_direct_time:\n mov w16, #-3\n svc #0x80\n ret\n");

static uint64_t control(void) { return 0; }

static void clock_loop(const char *name, uint64_t (*read_time)(void))
{
    uint64_t (*volatile fn)(void) = read_time;
    uint64_t last = fn();
    int before = cpu();
    task_events_info_data_t a = events();
    uint64_t start = mach_absolute_time();
    for (int i = 0; i < CALLS; ++i) {
        uint64_t t = fn();
        if (t < last) check(1, "clock regressed");
        last = t;
    }
    uint64_t end = mach_absolute_time();
    task_events_info_data_t b = events();
    if (read_time == direct_time) check(last < start || last > end, "trap time outside Mach interval");
    printf("{\"kind\":\"clock\",\"name\":\"%s\",\"calls\":%d,\"explicit_svc3\":%d,"
           "\"ns_call\":%.3f,\"cpu_before\":%d,\"cpu_after\":%d",
           name, CALLS, read_time == direct_time ? CALLS : 0,
           (end - start) * ns_per_tick / CALLS, before, cpu());
    counters(a, b);
}

static void touch(size_t page, int stride)
{
    const size_t bytes = 16 * 1024 * 1024;
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) check(errno, "mmap");
    volatile unsigned char *data = p;
    for (int pass = 0; pass < 2; ++pass) {
        int before = cpu();
        task_events_info_data_t a = events();
        uint64_t start = mach_absolute_time();
        size_t writes = 0;
        for (size_t i = 0; i < bytes; i += page * stride) {
            data[i] = pass + 1;
            ++writes;
        }
        uint64_t end = mach_absolute_time();
        task_events_info_data_t b = events();
        printf("{\"kind\":\"touch\",\"pass\":%d,\"stride_pages\":%d,\"writes\":%zu,"
               "\"ns_write\":%.3f,\"cpu_before\":%d,\"cpu_after\":%d",
               pass, stride, writes, (end - start) * ns_per_tick / writes, before, cpu());
        counters(a, b);
    }
    if (munmap(p, bytes)) check(errno, "munmap");
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--piano")) { piano = true; continue; }
        if (!strcmp(argv[i], "--trace-parent")) { trace_parent = true; continue; }
        fprintf(stderr, "usage: %s [--piano] [--trace-parent]\n", argv[0]);
        return 2;
    }
    mach_timebase_info_data_t tb;
    check(mach_timebase_info(&tb), "timebase");
    ns_per_tick = (double)tb.numer / tb.denom;
    size_t page = getpagesize();
    printf("{\"kind\":\"system\",\"piano\":%d,\"page\":%zu,\"ns_tick\":%.9g,\"default_qos\":%u}\n",
           piano, page, ns_per_tick, (unsigned)QOS_CLASS_DEFAULT);
    pthread_attr_t attr;
    check(pthread_attr_init(&attr), "attr init");
    check(pthread_attr_set_qos_class_np(&attr, QOS_CLASS_DEFAULT, 0), "default qos");
    for (int i = 0; i < 4; ++i) {
        launch(3*i, 1, i % 2 ? &attr : NULL);
        launch(3*i+1, 1, i % 2 ? NULL : &attr);
        launch(3*i+2, WORKERS, &attr);
    }
    check(pthread_attr_destroy(&attr), "attr destroy");
    touch(page, 1);
    touch(page, 4);
    clock_loop("control", control);
    clock_loop("absolute", mach_absolute_time);
    clock_loop("direct", direct_time);
    clock_loop("continuous", mach_continuous_time);
    return fflush(stdout) || ferror(stdout);
}
