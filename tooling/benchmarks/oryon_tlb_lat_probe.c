// SPDX-License-Identifier: GPL-2.0-or-later
// macOS arm64: clang -arch arm64 -O3 -Wall -Wextra -Werror oryon_tlb_lat_probe.c -o tlb
// Unprivileged, no affinity or policy changes. See README.md for interpretation.
#include <errno.h>
#include <stdint.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_statistics.h>
#include <os/lock.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024u * 1024u)
static bool json, first = true;
static double ns_per_tick;
static size_t page, line;
static unsigned failures;

static void row(const char *kind, const char *name)
{
    if (json) {
        printf("%s{\"kind\":\"%s\",\"name\":\"%s\"", first ? "[" : ",\n", kind, name);
        first = false;
    } else {
        printf("%s %s", kind, name);
    }
}

static void field(const char *key, double value)
{
    printf(json ? ",\"%s\":%.10g" : " %s=%.10g", key, value);
}

static void end(void)
{
    printf("%s", json ? "}" : "\n");
}

static void check(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "failed %s\n", what);
        ++failures;
    }
}

static uint64_t sysval(const char *key)
{
    uint64_t value = 0;
    size_t len = sizeof(value);
    return sysctlbyname(key, &value, &len, NULL, 0) ? 0 : value;
}

static int cpu(void)
{
    size_t n;
    return pthread_cpu_number_np(&n) ? -1 : (int)n;
}

static inline uint64_t now(void)
{
    __asm__ volatile("isb" ::: "memory");
    uint64_t t = mach_absolute_time();
    __asm__ volatile("isb" ::: "memory");
    return t;
}

static double elapsed(uint64_t start)
{
    return (now() - start) * ns_per_tick;
}

static void *mapping(size_t bytes)
{
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    return p;
}

// Assume one cycle per dependent ADD. Control and interrupts enter the estimate.
__attribute__((noinline)) static double mhz(void)
{
    uint64_t v = 0, start = now();
    for (unsigned i = 0; i < 200; ++i)
        __asm__ volatile(".rept 1000\n add %0, %0, #1\n .endr" : "+r"(v));
    double ns = elapsed(start);
    return ns > 0 ? v * 1000.0 / ns : 0;
}

struct node { struct node *next; };

static size_t offset(size_t i, size_t stride, size_t per4k)
{
    // Density sweep only. Keep each node's low 12 bits invariant. Multiplication
    // by an odd number permutes all 64 slots, so each group fits without aliases.
    if (per4k) return (i / per4k) * 4096 + ((i * 37) & 63) * 64;
    // Avoid concentrating sparse loads in one cache set. All offsets are 64 B aligned.
    return i * stride + (stride == 4096 ? ((i * 37) & 63) * 64 : 0);
}

static struct node *ring(char *base, size_t count, size_t stride, size_t per4k)
{
    uint32_t *order = malloc(count * sizeof(*order));
    if (!order) {
        perror("malloc");
        exit(1);
    }
    uint32_t seed = 0xecd87231u;
    for (size_t i = 0; i < count; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        size_t j = seed % (i + 1);
        if (j != i) order[i] = order[j];
        order[j] = (uint32_t)i;
    }
    struct node *head = (void *)(base + offset(order[0], stride, per4k)), *p = head;
    for (size_t i = 1; i < count; ++i) {
        p->next = (void *)(base + offset(order[i], stride, per4k));
        p = p->next;
    }
    p->next = head;
    free(order);
    return head;
}

__attribute__((noinline)) static struct node *walk(struct node *p, size_t n)
{
    while (n >= 8) {
        p = p->next->next->next->next->next->next->next->next;
        n -= 8;
    }
    while (n) {
        p = p->next;
        --n;
    }
    return p;
}

static int64_t faults(void)
{
    task_events_info_data_t events;
    mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&events, &count);
    return kr == KERN_SUCCESS ? events.faults : -1;
}

// CPU time and task faults bracket the wall timer. Keep the copy/walk
// loops free of system calls, and report unavailable counters as -1.
struct window {
    int before, after;
    int64_t faults;
    uint64_t thread, start;
    double wall_ns, thread_ns;
};

static struct window begin_window(void)
{
    struct window w = {0};
    w.faults = faults();
    w.before = cpu();
    w.thread = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    w.start = now();
    return w;
}

static double finish_window(struct window *w)
{
    w->wall_ns = elapsed(w->start);
    uint64_t thread = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
    w->after = cpu();
    int64_t f = faults();
    w->faults = w->faults >= 0 && f >= w->faults ? f - w->faults : -1;
    w->thread_ns = w->thread && thread > w->thread ? (double)(thread - w->thread) : -1;
    return w->wall_ns;
}

static void report_window(const struct window *w)
{
    field("cpu_before", w->before);
    field("cpu_after", w->after);
    field("wall_ns", w->wall_ns);
    field("thread_ns", w->thread_ns);
    field("faults", w->faults);
}

static void chase(const char *name, size_t span, size_t stride, size_t count)
{
    size_t bytes = count * stride;
    char *base = mapping(bytes);
    struct node *p = ring(base, count, stride, 0);
    // Four nodes at 16 KiB / 4 KiB. Time an integral number of laps even there.
    size_t loads = ((131072 + count - 1) / count) * count;
    check(walk(p, count) == p, "warm lap");
    double pre = mhz();
    struct window w = begin_window();
    struct node *last = walk(p, loads);
    double ns = finish_window(&w) / loads;
    double post = mhz();
    check(last == p && ns > 0 && pre > 0 && post > 0, "timed lap");
    row("chase", name);
    field("span_kib", span / 1024);
    field("stride", stride);
    field("nodes", count);
    field("pages", (bytes + page - 1) / page);
    field("loads", loads);
    report_window(&w);
    field("pre_mhz", pre);
    field("post_mhz", post);
    field("ns_load", ns);
    field("cycles_est", ns * (pre + post) / 2000);
    end();
    check(!munmap(base, bytes), "unmap chase");
}

static void sweep(void)
{
    const size_t kib[] = {16, 64, 256, 1024, 4096, 8192, 12288, 24576, 65536, 262144};
    for (size_t i = 0; i < sizeof(kib) / sizeof(*kib); ++i) {
        size_t bytes = kib[i] * 1024;
        chase("line", bytes, 64, bytes / 64);
        chase("sparse", bytes, 4096, bytes / 4096);
        // Same permutation and number of distinct data lines as sparse, fewer pages.
        chase("packed", bytes, line, bytes / 4096);
    }
}

static void density_sweep(void)
{
    // Start sparse to populate all regions. Reuse the same mapping and
    // permutation in both directions. No stores or counter queries in walk().
    const size_t count = 65536, bytes = 4096 * count, loads = 4 * count;
    char *base = mapping(bytes);
    for (int pass = 0; pass < 2; ++pass) {
        for (int k = 0; k <= 6; ++k) {
            size_t per4k = 1u << (pass ? 6 - k : k);
            size_t span = bytes / per4k;
            struct node *p = ring(base, count, 0, per4k);
            check(walk(p, count) == p, "density warm lap");
            double pre = mhz();
            struct window w = begin_window();
            struct node *last = walk(p, loads);
            double ns = finish_window(&w) / loads;
            double post = mhz();
            check(last == p && ns > 0 && pre > 0 && post > 0, "density timed laps");
            row("density", pass ? "expand" : "contract");
            field("slots_per_4k", per4k);
            field("span_kib", span / 1024);
            field("nodes", count);
            field("pages", (span + page - 1) / page);
            field("loads", loads);
            report_window(&w);
            field("pre_mhz", pre);
            field("post_mhz", post);
            field("ns_load", ns);
            field("cycles_est", ns * (pre + post) / 2000);
            end();
        }
    }
    check(!munmap(base, bytes), "unmap density sweep");
}

static double touch(volatile unsigned char *buf, size_t bytes, const char *mode, unsigned pass)
{
    int64_t f0 = faults();
    uint64_t start = now();
    for (size_t i = 0; i < bytes; i += 4096) buf[i] = (unsigned char)(pass + 1);
    double ns = elapsed(start);
    int64_t f1 = faults();
    int64_t delta = f0 >= 0 && f1 >= f0 ? f1 - f0 : -1;
    check(ns > 0 && buf[bytes - 4096] == pass + 1, "touch");
    row("touch", mode);
    field("pass", pass);
    field("bytes", bytes);
    field("faults", delta);
    field("ns_fault", delta > 0 ? ns / delta : -1);
    field("ns_touch", ns / (bytes / 4096));
    field("span_gbs", ns > 0 ? bytes / ns : 0);
    end();
    return ns;
}

static void vm_tests(void)
{
    vm_address_t addr = 0;
    size_t bytes = 2 * MIB;
    kern_return_t kr = vm_allocate(mach_task_self(), &addr, bytes,
                                   VM_FLAGS_ANYWHERE | VM_FLAGS_SUPERPAGE_SIZE_2MB);
    row("vm", "superpage_2mb");
    field("kr", kr);
    field("invalid_argument", kr == KERN_INVALID_ARGUMENT);
    field("success", kr == KERN_SUCCESS);
    end();
    if (!kr) {
        touch((void *)addr, bytes, "superpage_request", 0);
        check(!vm_deallocate(mach_task_self(), addr, bytes), "vm_deallocate");
    }

    bytes = 64 * MIB;
    (void)faults();
    for (unsigned pass = 0; pass < 3; ++pass) {
        uint64_t start = now();
        void *p = mapping(bytes);
        double map_ns = elapsed(start);
        double first_ns = touch(p, bytes, "first", pass);
        start = now();
        int unmap = munmap(p, bytes);
        double first_unmap_ns = elapsed(start);
        check(!unmap, "unmap first");
        p = mapping(bytes);
        touch(p, bytes, "prefault", pass);
        touch(p, bytes, "resident", pass);
        start = now();
        int advice = posix_madvise(p, bytes, POSIX_MADV_DONTNEED);
        double advice_ns = elapsed(start);
        touch(p, bytes, "after_dontneed", pass);
        start = now();
        int freed = madvise(p, bytes, MADV_FREE) ? errno : 0;
        double free_ns = elapsed(start);
        touch(p, bytes, "after_free", pass);
        // The 27.3 allocator also issues REUSABLE, which has distinct VM accounting.
        start = now();
        int reusable = madvise(p, bytes, MADV_FREE_REUSABLE) ? errno : 0;
        int reuse = -1;
        if (!reusable) reuse = madvise(p, bytes, MADV_FREE_REUSE) ? errno : 0;
        double reuse_ns = elapsed(start);
        if (!reuse) touch(p, bytes, "after_reuse", pass);
        start = now();
        int rc = munmap(p, bytes);
        double unmap_ns = elapsed(start);
        check(!rc, "munmap");
        row("vm", "churn");
        field("pass", pass);
        field("map_ns", map_ns);
        field("dontneed_rc", advice);
        field("dontneed_ns", advice_ns);
        field("free_errno", freed);
        field("free_ns", free_ns);
        field("reusable_errno", reusable);
        field("reuse_errno", reuse);
        field("reuse_pair_ns", reuse_ns);
        field("unmap_ns", unmap_ns);
        field("first_unmap_ns", first_unmap_ns);
        double total = map_ns + first_ns + first_unmap_ns;
        field("map_first_unmap_gbs", total > 0 ? bytes / total : 0);
        end();
    }
}

// Opaque calls prevent clang from deleting repeated identical copies or zeroes.
static void (*volatile zero_fn)(void *, size_t) = bzero;
static void *(*volatile copy_fn)(void *, const void *, size_t) = memcpy;

static bool matches(const unsigned char *p, size_t n, unsigned char value)
{
    for (size_t i = 0; i < n; ++i)
        if (p[i] != value) return false;
    return true;
}

// Private, disjoint, aligned mappings only. Each size is a positive multiple
// of 32. Hold addressing and loop control fixed across the four hint pairs.
#define PAIR_COPY(name, load, store)                                          \
static void *name(void *dst, const void *src, size_t bytes)                   \
{                                                                             \
    void *out = dst;                                                          \
    __asm__ volatile("1: " #load " q0, q1, [%[src]]\n"                        \
                     "add %[src], %[src], #32\n"                              \
                     #store " q0, q1, [%[out]]\n"                             \
                     "add %[out], %[out], #32\n"                              \
                     "subs %[n], %[n], #32\n"                                 \
                     "b.ne 1b"                                                \
                     : [out] "+&r"(out), [src] "+&r"(src), [n] "+&r"(bytes)   \
                     : : "v0", "v1", "cc", "memory");                         \
    return dst;                                                               \
}
PAIR_COPY(ldp_stp, ldp, stp)
PAIR_COPY(ldnp_stp, ldnp, stp)
PAIR_COPY(ldp_stnp, ldp, stnp)
PAIR_COPY(ldnp_stnp, ldnp, stnp)
#undef PAIR_COPY

static void copy_sweep(void)
{
    const size_t sizes[] = {4096, 16352, 16384, 16416, 4 * MIB, 16 * MIB, 64 * MIB};
    const struct {
        const char *name;
        void *(*fn)(void *, const void *, size_t);
    } ops[] = {
        {"memcpy", copy_fn}, {"ldp_stp", ldp_stp}, {"ldnp_stp", ldnp_stp},
        {"ldp_stnp", ldp_stnp}, {"ldnp_stnp", ldnp_stnp},
    };
    const unsigned count = sizeof(ops) / sizeof(ops[0]);
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        size_t n = sizes[i];
        if (!n || n % 32 || n > 64 * MIB) abort();
        size_t extent = n + 2 * page, reps = 64 * MIB / n;
        unsigned char *src = mapping(n), *base = mapping(extent);
        for (size_t j = 0; j < n; ++j) src[j] = (unsigned char)(j ^ (j >> 8) ^ (j >> 16));
        for (unsigned skew = 0; skew <= 64; skew += 64) {
            unsigned char *dst = base + page + skew;
            for (unsigned trial = 0; trial < 2; ++trial) {
                for (unsigned k = 0; k < count; ++k) {
                    unsigned idx = trial ? count - 1 - k : k;
                    memset(base, 0x57, extent);
                    __asm__ volatile("dsb ish" ::: "memory");
                    double pre = mhz();
                    struct window w = begin_window();
                    for (size_t j = 0; j < reps; ++j) ops[idx].fn(dst, src, n);
                    __asm__ volatile("dsb ish" ::: "memory");
                    double ns = finish_window(&w);
                    double post = mhz();
                    bool ok = !memcmp(src, dst, n) && matches(base, page + skew, 0x57) &&
                              matches(dst + n, page - skew, 0x57);
                    check(ok && ns > 0 && pre > 0 && post > 0, "copy sweep");
                    row("copy", ops[idx].name);
                    field("bytes", n);
                    field("dst_skew", skew);
                    field("trial", trial);
                    field("reps", reps);
                    report_window(&w);
                    field("pre_mhz", pre);
                    field("post_mhz", post);
                    field("payload_gbs", ns > 0 ? n * reps / ns : 0);
                    field("stream_gbs", ns > 0 ? 2 * n * reps / ns : 0);
                    field("verified", ok);
                    end();
                }
            }
        }
        check(!munmap(src, n), "unmap copy source");
        check(!munmap(base, extent), "unmap copy destination");
    }
}

static void library_tests(void)
{
    const size_t sizes[] = {4096, 256 * 1024, 4 * MIB, 64 * MIB};
    for (unsigned i = 0; i < 4; ++i) {
        size_t bytes = sizes[i], reps = 128 * MIB / bytes;
        unsigned char *src = mapping(bytes), *dst = mapping(bytes);
        memset(src, 0xa5, bytes);
        check(matches(src, bytes, 0xa5), "memset source");
        for (int copy = 0; copy <= 1; ++copy) {
            memset(dst, 0x57, bytes);
            double pre = mhz();
            struct window w = begin_window();
            for (size_t j = 0; j < reps; ++j) {
                if (copy) copy_fn(dst, src, bytes);
                else zero_fn(dst, bytes);
            }
            __asm__ volatile("dsb ish" ::: "memory");
            double ns = finish_window(&w);
            double post = mhz();
            bool ok = matches(dst, bytes, copy ? 0xa5 : 0);
            check(ok && ns > 0, "library result");
            row("library", copy ? "memcpy" : "bzero");
            field("bytes", bytes);
            field("reps", reps);
            report_window(&w);
            field("pre_mhz", pre);
            field("post_mhz", post);
            field("gbs", ns > 0 ? bytes * reps / ns : 0);
            field("verified", ok);
            end();
        }
        check(!munmap(src, bytes), "unmap src");
        check(!munmap(dst, bytes), "unmap dst");
    }
}

// Only armed while running single-threaded optional instructions.
static sigjmp_buf resume;
static volatile sig_atomic_t caught;
static void interrupted(int sig)
{
    caught = sig;
    siglongjmp(resume, 1);
}

static int guarded(void (*fn)(void))
{
    const int signals[] = {SIGILL, SIGBUS, SIGSEGV};
    struct sigaction saved[3], action = {.sa_handler = interrupted};
    sigemptyset(&action.sa_mask);
    caught = 0;
    for (int i = 0; i < 3; ++i)
        if (sigaction(signals[i], &action, &saved[i])) exit(1);
    if (sigsetjmp(resume, 1) == 0) fn();
    for (int i = 0; i < 3; ++i)
        if (sigaction(signals[i], &saved[i], NULL)) exit(1);
    return caught;
}

static uint64_t dczid, cntfrq;
static void read_frequency(void)
{
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
}

static void read_zva(void)
{
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
}

static size_t zva_size(uint64_t id)
{
    return (id & 16) || (id & 15) > 9 ? 0 : (size_t)4 << (id & 15);
}

enum { OPS = 32768 };
static _Alignas(4096) unsigned char scratch[8192];
static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;

static void counter(void)
{
    for (unsigned i = 0; i < OPS; ++i)
        __asm__ volatile("mrs x9, cntvct_el0" ::: "x9", "memory");
}
// Isolate ordering and the 0154 arithmetic. This has no sleep epoch
// or retry and must never supply a Mach timestamp.
static void ordered_counter(void)
{
    for (unsigned i = 0; i < OPS; ++i)
        __asm__ volatile("isb\n mrs x9, cntvct_el0\n add x9, x9, x9, lsr #2" ::: "x9", "memory");
}
static void zva(void)
{
    for (unsigned i = 0; i < OPS; ++i)
        __asm__ volatile("dc zva, %0" :: "r"(scratch + 4096) : "memory");
}
static void event(void)
{
    for (unsigned i = 0; i < OPS; ++i)
        __asm__ volatile("sevl\n wfe" ::: "memory");
}
static void hint(void)
{
    for (unsigned i = 0; i < OPS; ++i) __asm__ volatile("yield" ::: "memory");
}
static void sync_data(void)
{
    for (unsigned i = 0; i < OPS; ++i) __asm__ volatile("dsb ish" ::: "memory");
}
static void sync_insn(void)
{
    for (unsigned i = 0; i < OPS; ++i) __asm__ volatile("isb" ::: "memory");
}
static void mach_clock(void)
{
    for (unsigned i = 0; i < OPS; ++i) {
        uint64_t t = mach_absolute_time();
        __asm__ volatile("" :: "r"(t) : "memory");
    }
}
static void uncontended(void)
{
    for (unsigned i = 0; i < OPS; ++i) {
        os_unfair_lock_lock(&lock);
        os_unfair_lock_unlock(&lock);
    }
}
static void empty(void)
{
    for (unsigned i = 0; i < OPS; ++i) __asm__ volatile("" ::: "memory");
}

static void primitive(const char *name, void (*fn)(void))
{
    struct window w = begin_window();
    fn();
    double ns = finish_window(&w);
    check(ns > 0, name);
    row("primitive", name);
    field("ns_op", ns / OPS);
    report_window(&w);
    end();
}

static void primitives(void)
{
    int id_sig = guarded(read_zva);
    size_t size = id_sig ? 0 : zva_size(dczid);
    memset(scratch, 0xa5, sizeof(scratch));
    int zva_sig = size ? guarded(zva) : -1;
    bool ok = !zva_sig && matches(scratch, 4096, 0xa5) &&
              matches(scratch + 4096, size, 0) &&
              matches(scratch + 4096 + size, 4096 - size, 0xa5);
    if (!zva_sig) check(ok, "DC ZVA extent");
    int freq_sig = guarded(read_frequency);
    int timer_sig = guarded(counter), event_sig = guarded(event);
    row("system", "access");
    field("cntfrq_signal", freq_sig);
    field("cntfrq_hz", freq_sig ? -1.0 : (double)cntfrq);
    field("mach_hz", 1e9 / ns_per_tick);
    field("dczid_signal", id_sig);
    field("dczid", id_sig ? -1.0 : (double)dczid);
    field("zva_bytes", size);
    field("zva_signal", zva_sig);
    field("zva_verified", ok);
    field("cntvct_signal", timer_sig);
    field("event_signal", event_sig);
    end();
    primitive("loop", empty);
    if (!timer_sig) {
        primitive("cntvct_el0", counter);
        primitive("cntvct_ordered_5_4", ordered_counter);
    }
    primitive("mach_absolute_time", mach_clock);
    if (!event_sig) primitive("sevl_wfe", event);
    primitive("yield", hint);
    if (ok) primitive("dc_zva", zva);
    primitive("dsb_ish", sync_data);
    primitive("isb", sync_insn);
    primitive("unfair_lock_unlock", uncontended);
}

// One writer per padded mailbox. The sender publishes sequence k, the
// receiver echoes k. Keep polling identical in the first two comparisons.
enum protocol { PLAIN, ADD, V11 };
enum { WARM = 1024, ROUNDS = 8192 };
struct mailbox { _Alignas(128) uint64_t seq; };
struct pair {
    struct mailbox a, b;
    enum protocol mode;
    uint64_t deadline;
    int b_before, b_after;
    bool complete;
};

__attribute__((target("+lse"))) static inline void publish(uint64_t *slot, uint64_t k,
                                                            enum protocol mode)
{
    uint64_t old;
    if (mode == PLAIN)
        __asm__ volatile("stlr %1, [%0]" :: "r"(slot), "r"(k) : "memory");
    else if (mode == ADD)
        __asm__ volatile("ldaddal %1, %0, [%2]" : "=r"(old) : "r"(1ull), "r"(slot) : "memory");
    else
        __asm__ volatile("swpal %1, %0, [%2]" : "=r"(old) : "r"(k), "r"(slot) : "memory");
}

__attribute__((target("+lse"))) static inline uint64_t poll_slot(uint64_t *slot, enum protocol mode)
{
    uint64_t v;
    if (mode == V11)
        __asm__ volatile("ldaddal xzr, %0, [%1]" : "=r"(v) : "r"(slot) : "memory");
    else
        __asm__ volatile("ldar %0, [%1]" : "=r"(v) : "r"(slot) : "memory");
    return v;
}

static void try_lse(void)
{
    uint64_t v = 0;
    publish(&v, 1, ADD);
    check(poll_slot(&v, V11) == 1, "ldaddal");
    publish(&v, 42, V11);
    check(poll_slot(&v, PLAIN) == 42, "swpal");
}

static bool wait_for(uint64_t *slot, uint64_t k, const struct pair *p)
{
    unsigned spins = 0;
    while (poll_slot(slot, p->mode) != k) {
        if (!(++spins & 4095) && now() >= p->deadline) return false;
    }
    return true;
}

static void *responder(void *arg)
{
    struct pair *p = arg;
    for (uint64_t k = 1; k <= WARM + ROUNDS; ++k) {
        if (!wait_for(&p->a.seq, k, p)) return NULL;
        if (k == WARM) p->b_before = cpu();
        publish(&p->b.seq, k, p->mode);
    }
    p->b_after = cpu();
    p->complete = true;
    return NULL;
}

static int piano_cluster(int a, int b, int a_end, int b_end)
{
    if (a < 0 || b < 0 || a > 7 || b > 7 || a == b || a != a_end || b != b_end)
        return -1;
    return (a < 6) == (b < 6);
}

static void ping(void)
{
    const char *names[] = {"ldar_stlr", "ldar_ldaddal", "ldaddal_swpal"};
    bool piano = sysval("hw.ncpu") == 8 && sysval("hw.perflevel0.physicalcpu") == 2 &&
                 sysval("hw.perflevel1.physicalcpu") == 6 && page == 4096;
    int sig = guarded(try_lse);
    row("system", "pair");
    field("lse_signal", sig);
    field("piano_layout_candidate", piano);
    end();
    unsigned protocols = sig ? 1 : 3, same[3] = {0};
    // Darwin does not guarantee affinity. Retry briefly for same-cluster
    // endpoints on piano, retaining all observations including migrations.
    uint64_t begin = now();
    for (unsigned trial = 0; trial < 18; ++trial) {
        if (trial >= 6) {
            if (!piano || elapsed(begin) > 5e8) break;
            unsigned enough = 0;
            for (unsigned i = 0; i < protocols; ++i) enough += same[i] >= 3;
            if (enough == protocols) break;
        }
        for (unsigned i = 0; i < protocols; ++i) {
            enum protocol mode = sig ? PLAIN : (i + trial) % 3;
            struct pair p = {.mode = mode, .deadline = now() + (uint64_t)(5e8 / ns_per_tick)};
            pthread_t thread;
            if (pthread_create(&thread, NULL, responder, &p)) {
                check(false, "pthread_create");
                return;
            }
            int a = -1;
            uint64_t start = 0, k;
            for (k = 1; k <= WARM + ROUNDS; ++k) {
                if (k == WARM + 1) {
                    a = cpu();
                    start = now();
                }
                publish(&p.a.seq, k, mode);
                if (!wait_for(&p.b.seq, k, &p)) break;
            }
            double ns = elapsed(start) / ROUNDS;
            int a_end = cpu();
            if (pthread_join(thread, NULL)) exit(1);
            if (!p.complete || k != WARM + ROUNDS + 1 || ns <= 0) {
                check(false, "ping timeout");
                return;
            }
            int cluster = piano ? piano_cluster(a, p.b_before, a_end, p.b_after) : -1;
            if (cluster == 1) ++same[mode];
            row("ping", names[mode]);
            field("trial", trial);
            field("a_before", a);
            field("b_before", p.b_before);
            field("a_after", a_end);
            field("b_after", p.b_after);
            field("same_cluster_est", cluster);
            field("rounds", ROUNDS);
            field("roundtrip_ns", ns);
            field("one_way_est_ns", ns / 2);
            end();
        }
    }
}

static void edge_tests(void)
{
    check(zva_size(4) == 64 && zva_size(5) == 128, "DCZID units");
    check(!zva_size(20) && !zva_size(15), "DCZID prohibited/reserved");
    check(piano_cluster(6, 7, 6, 7) == 1 && piano_cluster(5, 6, 5, 6) == 0, "clusters");
    check(piano_cluster(2, 2, 2, 2) < 0 && piano_cluster(1, 2, 1, 3) < 0, "migration");
    size_t size = 32768 + 259;
    unsigned char *p = mapping(size);
    for (unsigned i = 0; i < 128; ++i) {
        size_t n = 32768 + i;
        memset(p, 0x5a, size);
        zero_fn(p + i, n);
        check(matches(p, i, 0x5a) && matches(p + i, n, 0) &&
              matches(p + i + n, size - i - n, 0x5a), "bzero boundaries");
    }
    check(!munmap(p, size), "unmap bzero test");
    row("test", "edges");
    field("bzero_cases", 128);
    field("failures", failures);
    end();
}

static void self_test(void)
{
    const size_t strides[] = {64,128,4096};
    unsigned cases = 0;
    for (size_t i = 0; i < 3; ++i) {
        size_t stride = strides[i];
        for (size_t n = 4; n <= 3072; n *= 2) {
            size_t count = n == 2048 ? 3072 : n;
            char *base = mapping(count * stride);
            struct node *head = ring(base, count, stride, 0), *p = head;
            bool ok = true;
            for (size_t j = 0; j < count; ++j) {
                size_t pos = (uintptr_t)p - (uintptr_t)base;
                if (pos >= count * stride || pos != offset(pos / stride, stride, 0) ||
                    (j && p == head)) {
                    ok = false;
                    break;
                }
                p = p->next;
            }
            check(ok && p == head && walk(head, count) == head, "single cycle");
            check(!munmap(base, count * stride), "unmap test");
            ++cases;
        }
    }
    for (size_t n = 1; n <= 64; n *= 2) {
        uint64_t seen = 0;
        for (size_t i = 0; i < 65536; ++i) {
            size_t pos = offset(i, 0, n);
            uint64_t bit = UINT64_C(1) << ((pos / 64) & 63);
            if (!(i % n)) seen = 0;
            check(pos / 4096 == i / n && !(seen & bit) &&
                  pos % 4096 == offset(i, 4096, 0) % 4096, "density layout");
            seen |= bit;
        }
    }
    row("test", "rings");
    field("cases", cases);
    field("failures", failures);
    end();
}

int main(int argc, char **argv)
{
    bool test = false, copies = false, density = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--json")) json = true;
        else if (!strcmp(argv[i], "--self-test") && !copies && !density) test = true;
        else if (!strcmp(argv[i], "--copy-sweep") && !test && !density) copies = true;
        else if (!strcmp(argv[i], "--density-sweep") && !test && !copies) density = true;
        else {
            fprintf(stderr, "usage %s [--json] [--self-test | --copy-sweep | --density-sweep]\n", argv[0]);
            return 2;
        }
    }
    mach_timebase_info_data_t tb;
    if (mach_timebase_info(&tb) || !tb.denom || !tb.numer) return 1;
    ns_per_tick = (double)tb.numer / tb.denom;
    page = (size_t)getpagesize();
    line = sysval("hw.cachelinesize");
    if (line < 64 || line > 4096 || (line & (line - 1))) line = 64;
    extern uint64_t _get_cpu_capabilities(void);
    uint64_t caps = _get_cpu_capabilities();
    row("system", "arm64");
    field("caps_lo", (uint32_t)caps);
    field("caps_hi", caps >> 32);
    field("caps_cache64", !!(caps & 0x20));
    field("page_bytes", page);
    field("line_bytes", line);
    field("family", sysval("hw.cpufamily"));
    field("bf16", sysval("hw.optional.arm.FEAT_BF16"));
    field("lse", sysval("hw.optional.arm.FEAT_LSE"));
    field("ns_tick", ns_per_tick);
    end();
    edge_tests();
    if (test) {
        self_test();
    } else if (copies) {
        copy_sweep();
    } else if (density) {
        density_sweep();
    } else {
        primitives();
        vm_tests();
        library_tests();
        sweep();
        ping();
    }
    if (json) puts("]");
    return failures || fflush(stdout) || ferror(stdout) ? 1 : 0;
}
