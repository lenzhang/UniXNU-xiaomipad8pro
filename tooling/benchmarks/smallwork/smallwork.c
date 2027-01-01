// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026-2027 teyuu5757 and the Surface X2 Hackintosh contributors
// Piano: taken from Surface-X2-Hackintosh, see UPSTREAM; the kinds fork and fill are ours.
// smallwork KIND SECONDS: how long one kind of the kernel's small work takes, done without a pause for so long: syscall, stat, open, fault, fill, thread, pipe,
// fork, exec. fault touches one byte in each 16 KB of new memory, fill writes all of it; both are for 16 KB.
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
static double now(void) { static mach_timebase_info_data_t t; if (!t.denom) mach_timebase_info(&t); return (double)mach_absolute_time() * t.numer / t.denom / 1e9; }
static void *none(void *x) { return x; }
int main(int c, char **v)
{
    if (c > 1 && !strcmp(v[1], "nothing")) return 0;
    if (c != 3) { fprintf(stderr, "usage: smallwork KIND SECONDS\n"); return 2; }
    const char *k = v[1]; double end = now() + atof(v[2]), t = now(); long n = 0; int p[2], q[2]; pthread_t th; char b = 0;
    if (!strcmp(k, "pipe")) { pipe(p); pipe(q); if (!fork()) { close(p[1]); while (read(p[0], &b, 1) == 1) write(q[1], &b, 1); _exit(0); } }
    for (; now() < end; ++n) {
        if (!strcmp(k, "stat")) { struct stat s; for (int i = 0; i < 100; ++i) stat("/System/Library/CoreServices/SystemVersion.plist", &s); n += 99; }
        else if (!strcmp(k, "open")) { for (int i = 0; i < 100; ++i) close(open("/System/Library/CoreServices/SystemVersion.plist", O_RDONLY)); n += 99; }
        else if (!strcmp(k, "syscall")) { for (int i = 0; i < 1000; ++i) getppid(); n += 999; }
        else if (!strcmp(k, "fault")) { char *m = mmap(0, 64 << 20, 3, MAP_ANON | MAP_PRIVATE, -1, 0); for (int i = 0; i < 64 << 20; i += 16384) m[i] = 1; munmap(m, 64 << 20); n += 4095; }
        else if (!strcmp(k, "fill")) { char *m = mmap(0, 64 << 20, 3, MAP_ANON | MAP_PRIVATE, -1, 0); memset(m, 1, 64 << 20); __asm__ volatile("" :: "r"(m) : "memory"); munmap(m, 64 << 20); n += 4095; }
        else if (!strcmp(k, "fork")) { const pid_t pid = fork(); if (!pid) _exit(0); waitpid(pid, 0, 0); }
        else if (!strcmp(k, "exec")) { pid_t pid; char *a[] = {v[0], "nothing", 0}; if (!posix_spawn(&pid, v[0], 0, 0, a, environ)) waitpid(pid, 0, 0); }
        else if (!strcmp(k, "thread")) { pthread_create(&th, 0, none, 0); pthread_join(th, 0); }
        else if (!strcmp(k, "pipe")) { write(p[1], &b, 1); read(q[0], &b, 1); }
    }
    if (!n) { fprintf(stderr, "%s: nothing was done\n", k); return 1; }
    printf("%-8s %.0f ns\n", k, (now() - t) / n * 1e9);
    return 0;
}
