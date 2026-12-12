// SPDX-License-Identifier: GPL-2.0-or-later
// macOS arm64: clang -arch arm64 -O3 -Wall -Wextra -Werror oryon_tlb_lat_probe.c -o tlb
// Unprivileged, no affinity or policy changes. See README.md for interpretation.
#include <errno.h>
#include <inttypes.h>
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

static size_t offset(size_t i, size_t stride)
{
    // Avoid concentrating sparse loads in one cache set. All offsets are 64 B aligned.
    return i * stride + (stride == 4096 ? ((i * 37) & 63) * 64 : 0);
}

static struct node *ring(char *base, size_t count, size_t stride)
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
    struct node *head = (void *)(base + offset(order[0], stride)), *p = head;
    for (size_t i = 1; i < count; ++i) {
        p->next = (void *)(base + offset(order[i], stride));
        p = p->next;
    }
    p->next = head;
    free(order);
    return head;
}

__attribute__((noinline)) static struct node *walk(struct node *p, size_t n)
{
    do {
        p = p->next->next->next->next->next->next->next->next;
        n -= 8;
    } while (n);
    return p;
}

static void chase(const char *name, size_t span, size_t stride, size_t count)
{
    size_t bytes = count * stride;
    char *base = mapping(bytes);
    struct node *p = ring(base, count, stride);
    // Four nodes at 16 KiB / 4 KiB. Time an integral number of laps even there.
    size_t warm = count < 8 ? 8 : count;
    size_t loads = ((131072 + warm - 1) / warm) * warm;
    check(walk(p, warm) == p, "warm lap");
    int before = cpu();
    double pre = mhz();
    uint64_t start = now();
    struct node *last = walk(p, loads);
    double ns = elapsed(start) / loads;
    double post = mhz();
    int after = cpu();
    check(last == p && ns > 0 && pre > 0 && post > 0, "timed lap");
    row("chase", name);
    field("span_kib", span / 1024);
    field("stride", stride);
    field("nodes", count);
    field("pages", (bytes + page - 1) / page);
    field("loads", loads);
    field("cpu_before", before);
    field("cpu_after", after);
    field("pre_mhz", pre);
    field("post_mhz", post);
    field("ns_load", ns);
    field("cycles_est", ns * (pre + post) / 2000);
    end();
    check(!munmap(base, bytes), "unmap chase");
}

static void sweep(void)
{
    const size_t kib[] = {16,64,256,1024,4096,8192,12288,24576,65536,262144};
    for (size_t i = 0; i < sizeof(kib) / sizeof(*kib); ++i) {
        size_t bytes = kib[i] * 1024;
        chase("line", bytes, 64, bytes / 64);
        chase("sparse", bytes, 4096, bytes / 4096);
        // Same permutation and number of distinct data lines as sparse, fewer pages.
        chase("packed", bytes, line, bytes / 4096);
    }
}

static int64_t faults(void)
{
    task_events_info_data_t events;
    mach_msg_type_number_t count = TASK_EVENTS_INFO_COUNT;
    kern_return_t kr = task_info(mach_task_self(), TASK_EVENTS_INFO, (task_info_t)&events, &count);
    return kr == KERN_SUCCESS ? events.faults : -1;
}

static void touch(volatile unsigned char *buf, size_t bytes, const char *mode, unsigned pass)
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
        touch(p, bytes, "first", pass);
        touch(p, bytes, "resident", pass);
        start = now();
        int advice = posix_madvise(p, bytes, POSIX_MADV_DONTNEED);
        double advice_ns = elapsed(start);
        touch(p, bytes, "after_dontneed", pass);
        start = now();
        int freed = madvise(p, bytes, MADV_FREE) ? errno : 0;
        double free_ns = elapsed(start);
        touch(p, bytes, "after_free", pass);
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
        field("unmap_ns", unmap_ns);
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
            uint64_t start = now();
            for (size_t j = 0; j < reps; ++j) {
                if (copy) copy_fn(dst, src, bytes);
                else zero_fn(dst, bytes);
            }
            __asm__ volatile("dsb ish" ::: "memory");
            double ns = elapsed(start);
            bool ok = matches(dst, bytes, copy ? 0xa5 : 0);
            check(ok && ns > 0, "library result");
            row("library", copy ? "memcpy" : "bzero");
            field("bytes", bytes);
            field("reps", reps);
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
static void interrupted(int sig)
{
    siglongjmp(resume, sig);
}

static int guarded(void (*fn)(void))
{
    const int signals[] = {SIGILL, SIGBUS, SIGSEGV};
    struct sigaction saved[3], action = {.sa_handler = interrupted};
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < 3; ++i)
        if (sigaction(signals[i], &action, &saved[i])) exit(1);
    int sig = sigsetjmp(resume, 1);
    if (!sig) fn();
    for (int i = 0; i < 3; ++i)
        if (sigaction(signals[i], &saved[i], NULL)) exit(1);
    return sig;
}

static uint64_t dczid;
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
    uint64_t start = now();
    fn();
    double ns = elapsed(start);
    check(ns > 0, name);
    row("primitive", name);
    field("ns_op", ns / OPS);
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
    int timer_sig = guarded(counter), event_sig = guarded(event);
    row("system", "access");
    field("dczid_signal", id_sig);
    field("dczid", id_sig ? -1.0 : (double)dczid);
    field("zva_bytes", size);
    field("zva_signal", zva_sig);
    field("zva_verified", ok);
    field("cntvct_signal", timer_sig);
    field("event_signal", event_sig);
    end();
    primitive("loop", empty);
    if (!timer_sig) primitive("cntvct_el0", counter);
    primitive("mach_absolute_time", mach_clock);
    if (!event_sig) primitive("sevl_wfe", event);
    primitive("yield", hint);
    if (ok) primitive("dc_zva", zva);
    primitive("dsb_ish", sync_data);
    primitive("isb", sync_insn);
    primitive("unfair_lock_unlock", uncontended);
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
            struct node *head = ring(base, count, stride), *p = head;
            bool ok = true;
            for (size_t j = 0; j < count; ++j) {
                size_t pos = (uintptr_t)p - (uintptr_t)base;
                if (pos >= count * stride || pos != offset(pos / stride, stride) ||
                    (j && p == head)) {
                    ok = false;
                    break;
                }
                p = p->next;
            }
            check(ok && p == head && walk(head, count == 4 ? 8 : count) == head, "single cycle");
            check(!munmap(base, count * stride), "unmap test");
            ++cases;
        }
    }
    row("test", "rings");
    field("cases", cases);
    field("failures", failures);
    end();
}

int main(int argc, char **argv)
{
    bool test = false;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--json")) json = true;
        else if (!strcmp(argv[i], "--self-test")) test = true;
        else {
            fprintf(stderr, "usage %s [--json] [--self-test]\n", argv[0]);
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
    field("page_bytes", page);
    field("line_bytes", line);
    field("family", sysval("hw.cpufamily"));
    field("bf16", sysval("hw.optional.arm.FEAT_BF16"));
    field("lse", sysval("hw.optional.arm.FEAT_LSE"));
    field("ns_tick", ns_per_tick);
    end();
    if (test) self_test();
    else {
        primitives();
        vm_tests();
        library_tests();
        sweep();
    }
    if (json) puts("]");
    return failures || fflush(stdout) || ferror(stdout) ? 1 : 0;
}
