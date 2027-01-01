// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026-2027 teyuu5757 and the Surface X2 Hackintosh contributors
// How long the kernel's everyday work takes, in nanoseconds; the best of nine rounds. smallwork.c has what a steady load gets.
// clang -O2 -o smallwork_best diagnostics/smallwork_best.c
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return (double)mach_absolute_time() * t.numer / t.denom; }
static int in[2], out[2], n1, z; static char page[16384]; static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t c = PTHREAD_COND_INITIALIZER; static volatile int turn;
static void *echo(void *p) { (void)p; char x; while (read(in[0], &x, 1) == 1) write(out[1], &x, 1); return 0; }
static void *other(void *p) { (void)p; pthread_mutex_lock(&m); for (;;) { while (turn != 1) pthread_cond_wait(&c, &m); turn = 0; pthread_cond_broadcast(&c); } }
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void a(int n) { while (n--) syscall(SYS_getppid); }
static void b(int n) { while (n--) mach_thread_self(); }
static void d(int n) { char x = 0; while (n--) { write(in[1], &x, 1); read(out[0], &x, 1); } }
static void e(int n) { pthread_mutex_lock(&m); while (n--) { turn = 1; pthread_cond_broadcast(&c); while (turn) pthread_cond_wait(&c, &m); } pthread_mutex_unlock(&m); }
static void f(int n) { size_t s = (size_t)n * 16384; char *p = mmap(0, s, 3, MAP_ANON | MAP_PRIVATE, -1, 0); for (size_t i = 0; i < s; i += 16384) p[i] = 1; munmap(p, s); }
static void g(int n) { struct stat s; while (n--) stat("/usr/lib/dyld", &s); }
static void h(int n) { while (n--) close(open("/usr/lib/dyld", O_RDONLY)); }
static void i_(int n) { while (n--) pread(n1, page, 16384, 0); }
static void j(int n) { while (n--) { pid_t p; char *v[] = {"/usr/bin/true", 0}; posix_spawn(&p, v[0], 0, 0, v, environ); waitpid(p, &z, 0); } }
static void k(int n) { while (n--) { pthread_t t; pthread_create(&t, 0, (void *(*)(void *))getpid, 0); pthread_join(t, 0); } }
int main(void)
{
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0); pipe(in); pipe(out); pthread_t t; pthread_create(&t, 0, echo, 0); pthread_create(&t, 0, other, 0); n1 = open("/usr/lib/dyld", O_RDONLY);
    const struct { const char *name; void (*run)(int); int n; } all[] = {{"system call", a, 200000}, {"mach trap", b, 200000}, {"stat", g, 20000}, {"open and close", h, 20000}, {"read 16 KB from the cache", i_, 20000},
        {"16 KB of new memory", f, 20000}, {"to another thread and back, pipe", d, 5000}, {"the same, condition", e, 5000}, {"new thread", k, 2000}, {"new program", j, 100}};
    for (unsigned x = 0; x < sizeof all / sizeof *all; ++x) { double best = 1e18; for (int r = 0; r < 9; ++r) { double s = now(); all[x].run(all[x].n); s = (now() - s) / all[x].n; if (s < best) best = s; } printf("%-34s %10.0f\n", all[x].name, best); fflush(stdout); }
    _exit(0);
}
