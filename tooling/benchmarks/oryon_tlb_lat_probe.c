// SPDX-License-Identifier: GPL-2.0-or-later
// macOS arm64: clang -arch arm64 -O3 -Wall -Wextra -Werror oryon_tlb_lat_probe.c -o tlb
// Unprivileged, no affinity or policy changes. See README.md for interpretation.
#include <dlfcn.h>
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
    row("system", "arm64");
    field("page_bytes", page);
    field("line_bytes", line);
    field("family", sysval("hw.cpufamily"));
    field("bf16", sysval("hw.optional.arm.FEAT_BF16"));
    field("lse", sysval("hw.optional.arm.FEAT_LSE"));
    field("ns_tick", ns_per_tick);
    end();
    if (test) self_test();
    else sweep();
    if (json) puts("]");
    return failures || fflush(stdout) || ferror(stdout) ? 1 : 0;
}
