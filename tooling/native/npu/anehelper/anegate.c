// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#include "anegate.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

int ga_switched_off(void) { struct stat st; return !lstat(PIANO_ANE_DISABLED, &st); }

// The service's own line: "stage=8 (serving) up=1 error=0". An absent name is a kext that is not there, or not yet.
static int serving(char *text, size_t size)
{
    size_t len = size - 1;
    int stage = 0;
    memset(text, 0, size);
    if (sysctlbyname("machdep.piano_fastrpc_ready", text, &len, NULL, 0)) { snprintf(text, size, "absent"); return 0; }
    text[strcspn(text, "\n")] = 0;
    return sscanf(text, "stage=%d", &stage) == 1 && stage >= 8 && strstr(text, " up=1") != NULL;
}

int ga_wait_for_fastrpc(FILE *log, int stop_fd, const volatile int *stop)
{
    char text[160];
    const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int ms = 250;; ms = ms < 4000 ? 2 * ms : 8000) {
        const int up = serving(text, sizeof text);
        const double waited = (double)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9, left = PIANO_ANE_FASTRPC_SECONDS - waited;
        if (*stop) return -1;
        if (up || left <= 0) { fprintf(log, "gate: fastrpc %s after %.1f s: %s\n", up ? "serving" : "not serving", waited, text); return up; }
        struct pollfd p = {stop_fd, POLLIN, 0};
        poll(&p, 1, ms < left * 1e3 ? ms : (int)(left * 1e3) + 1);
        if (*stop) return -1;
    }
}

int ga_proof_begins(FILE *log, const char *file)
{
    char self[PATH_MAX], me[80] = "", text[120], had[80] = "";
    uint32_t len = sizeof self;
    struct stat st;
    int count = 0;
    if (!_NSGetExecutablePath(self, &len) && !stat(self, &st)) snprintf(me, sizeof me, "%lld-%lld", (long long)st.st_size, (long long)st.st_mtimespec.tv_sec);
    FILE *f = fopen(file, "r");
    if (f) { if (fscanf(f, "%d %79s", &count, had) != 2 || strcmp(had, me) || count < 0) count = 0; fclose(f); }
    if (count >= 2) {
        fprintf(log, "gate: %d proofs of the DSP by this program never ended; no more of them (remove %s to try again)\n", count, file);
        return -1;
    }
    char folder[PATH_MAX];
    snprintf(folder, sizeof folder, "%s", file);
    if (strrchr(folder, '/')) { *strrchr(folder, '/') = 0; mkdir(folder, 0755); }
    const int n = snprintf(text, sizeof text, "%d %s\n", count + 1, me), fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    const int bad = fd < 0 || write(fd, text, (size_t)n) != n || (fcntl(fd, F_FULLFSYNC) && fsync(fd));
    if (bad) fprintf(log, "gate: %s: %s; no proof without its mark\n", file, strerror(errno));
    if (fd >= 0) close(fd);
    return bad ? -1 : 0;
}

void ga_proof_ended(const char *file) { unlink(file); }
