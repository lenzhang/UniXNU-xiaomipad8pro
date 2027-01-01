// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 teyuu5757 and the Surface X2 Hackintosh contributors
// Piano: taken from Surface-X2-Hackintosh, see UPSTREAM; built for the 16 KB pages of a 64-bit program.
// Does memory keep what programs put there, and are rights taken away on every core at once? For changes to the kernel's page faults and address tables.
//   pages [SECONDS] [THREADS]
// Each thread plays with memory of its own in random order: new pages must read as zeros, written pages must keep their pattern through forks, copies, partial
// unmapping, and rights that come and go. Two more tests share memory between threads: a page that turns writable is usable on every core, and after
// mprotect(PROT_READ) returned, no other thread's write goes through. Prints one line; the exit code is 0 only if nothing was wrong.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef PAGE
#define PAGE 16384
#endif
enum { P = PAGE, N = 256, WORDS = P / 8 };
static atomic_ulong wrong, rounds, faults; static atomic_int stop;
static uint64_t next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; return *s ^= *s << 17; }
static void bad(const char *what, const void *at, uint64_t is, uint64_t should)
{
    if (atomic_fetch_add(&wrong, 1) < 8) fprintf(stderr, "WRONG %s at %p: %llx instead of %llx\n", what, at, (unsigned long long)is, (unsigned long long)should);
}
static void fill(uint64_t *p, uint64_t tag) { for (unsigned i = 0; i < WORDS; i += 1 + (tag & 7)) p[i] = tag * 0x9e3779b97f4a7c15ull + i; }
static void look(const char *what, const uint64_t *p, uint64_t tag)
{
    for (unsigned i = 0; i < WORDS; ++i) { const uint64_t v = tag && i % (1 + (tag & 7)) == 0 ? tag * 0x9e3779b97f4a7c15ull + i : 0; if (p[i] != v) { bad(what, p + i, p[i], v); return; } }
}
static void *own(void *x)
{
    uint64_t s = (uint64_t)(uintptr_t)x * 7919 + (uint64_t)time(0); next(&s);
    while (!stop) {
        const unsigned lead = next(&s) % 7;                         // the 16 KB blocks begin anywhere in the piece
        char *whole = mmap(0, (N + lead) * P, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (whole == MAP_FAILED) { bad("mmap", 0, errno, 0); return 0; }
        uint64_t *m = (uint64_t *)(whole + lead * P); uint64_t tag[N] = {0}; char gone[N] = {0};
        if (lead) munmap(whole, lead * P);
        for (unsigned k = 0; k < 600; ++k) {
            const uint64_t r = next(&s); const unsigned i = r % N; uint64_t *p = m + i * WORDS;
            if (gone[i]) continue;
            switch (r >> 32 & 31) {
            case 0: munmap(p, P); gone[i] = 1; break;
            case 1: look("before new", p, tag[i]); if (mmap(p, P, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != p) bad("fixed", p, errno, 0); tag[i] = 0; break;
            case 2: mprotect(p, P, PROT_READ); look("read only", p, tag[i]); mprotect(p, P, PROT_READ | PROT_WRITE); break;
            case 3: { // the kernel writes into the program
                int f[2]; if (pipe(f)) break; uint64_t b[WORDS]; tag[i] = (r >> 40) | 1; memset(b, 0, sizeof b); fill(b, tag[i]); memset(p, 0, P);
                if (write(f[1], b, P) != P || read(f[0], p, P) != P) bad("pipe", p, errno, 0); close(f[0]); close(f[1]); break; }
            case 4: { // a copy of the map, made without touching the pages
                vm_address_t to = 0; vm_prot_t c, mx; const unsigned n = N - i < 9 ? N - i : 9; unsigned ok = n; for (unsigned j = 0; j < n; ++j) if (gone[i + j]) { ok = j; break; }
                if (ok && !vm_remap(mach_task_self(), &to, ok * P, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)p, TRUE, &c, &mx, VM_INHERIT_COPY)) {
                    uint64_t *q = (uint64_t *)to; const unsigned j = r >> 45 & 7; if (j < ok) { uint64_t t = tag[i + j]; look("copy", q + j * WORDS, t); q[j * WORDS] = 1; if (p[j * WORDS] == 1) bad("copy reaches back", p, 1, 0); }
                    for (unsigned l = 0; l < ok; ++l) if (l != j) look("copy's neighbour", q + l * WORDS, tag[i + l]);
                    vm_deallocate(mach_task_self(), to, ok * P);
                } break; }
            case 5: case 6: look("later", p, tag[i]); break;
            default: if (tag[i]) look("again", p, tag[i]); else look("new", p, 0); memset(p, 0, P); tag[i] = (r >> 40) | 1; fill(p, tag[i]);
            }
        }
        // Page by page: somebody else may live in the holes by now.
        for (unsigned i = 0; i < N; ++i) if (!gone[i]) { look("at the end", m + i * WORDS, tag[i]); munmap(m + i * WORDS, P); }
        atomic_fetch_add(&rounds, 1);
    }
    return 0;
}
// A child writes everywhere; neither may see the other's writes.
static void forks(void)
{
    uint64_t *m = mmap(0, N * P, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); for (unsigned i = 0; i < N; i += 3) fill(m + i * WORDS, i + 1);
    const pid_t c = fork();
    if (!c) { for (unsigned i = 0; i < N; ++i) { look("child", m + i * WORDS, i % 3 ? 0 : i + 1); memset(m + i * WORDS, 0x5a, P); } _exit(atomic_load(&wrong) ? 1 : 0); }
    for (unsigned i = 1; i < N; i += 3) fill(m + i * WORDS, i + 1000);
    int st = 0; waitpid(c, &st, 0); if (st) bad("child's result", m, (uint64_t)st, 0);
    for (unsigned i = 0; i < N; ++i) look("parent", m + i * WORDS, i % 3 == 0 ? i + 1 : i % 3 == 1 ? i + 1000 : 0);
    munmap(m, N * P);
}
// Rights: the writers count up in one page and note every fault; the owner takes the right away, and then the page must stand still.
static _Atomic(uint64_t *) shared; static __thread sigjmp_buf back; static __thread int armed;
static void hit(int n, siginfo_t *i, void *u) { (void)n; (void)i; (void)u; if (!armed) _exit(9); atomic_fetch_add(&faults, 1); siglongjmp(back, 1); }
static void *writer(void *x)
{
    const unsigned k = (unsigned)(uintptr_t)x; armed = 1; while (!stop) { if (sigsetjmp(back, 1)) sched_yield(); uint64_t *p = atomic_load(&shared); if (p) for (int i = 0; i < 1000; ++i) ((volatile uint64_t *)p)[k * 8]++; } armed = 0; return 0;
}
static void rights(uint64_t *s)
{
    uint64_t *m = mmap(0, 16 * P, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0), *p = m + (next(s) % 16) * WORDS, was[8], sum = p[0]; (void)sum; atomic_store(&shared, p);
    for (int k = 0; k < 40; ++k) {
        for (volatile unsigned i = 0; i < 2000 + next(s) % 20000; ++i) {}
        if (mprotect(p, P, PROT_READ)) bad("mprotect", p, errno, 0);
        for (int i = 0; i < 8; ++i) was[i] = ((volatile uint64_t *)p)[i * 8];
        for (volatile unsigned i = 0; i < 3000; ++i) {}
        for (int i = 0; i < 8; ++i) if (((volatile uint64_t *)p)[i * 8] != was[i]) bad("a write after the right was gone", p + i * 8, p[i * 8], was[i]);
        mprotect(p, P, PROT_READ | PROT_WRITE); p[63 * 8]++;
    }
    atomic_store(&shared, 0); mprotect(p, P, PROT_NONE); mprotect(p, P, PROT_READ | PROT_WRITE); usleep(200); // the writers may still hold the address: it stays mapped
}
int main(int c, char **v)
{
    if (getpagesize() != P) { fprintf(stderr, "built for pages of %d\n", P); return 2; }
    const int seconds = c > 1 ? atoi(v[1]) : 10, n = c > 2 ? atoi(v[2]) : 10; pthread_t t[64], w[8]; uint64_t s = (uint64_t)time(0) | 1;
    struct sigaction a = {.sa_sigaction = hit, .sa_flags = SA_SIGINFO}; sigaction(SIGBUS, &a, 0); sigaction(SIGSEGV, &a, 0);
    for (int i = 0; i < n && i < 64; ++i) pthread_create(&t[i], 0, own, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < 4; ++i) pthread_create(&w[i], 0, writer, (void *)(uintptr_t)i);
    unsigned long f = 0, r = 0; const time_t end = time(0) + seconds; while (time(0) < end) { forks(); ++f; for (int i = 0; i < 5; ++i) { rights(&s); ++r; } }
    stop = 1; for (int i = 0; i < n && i < 64; ++i) pthread_join(t[i], 0); for (int i = 0; i < 4; ++i) pthread_join(w[i], 0);
    printf("%s: %lu pieces of memory, %lu forks, %lu changes of rights (%lu writes refused), %lu wrong\n", wrong ? "WRONG" : "PASS", rounds, f, r * 40, faults, wrong); return wrong ? 1 : 0;
}
