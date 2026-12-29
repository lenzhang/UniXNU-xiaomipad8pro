// SPDX-License-Identifier: BSD-2-Clause-Patent
// The child's end of the helper's socket (aneworker_wire.h), shared by the helper's two kinds of children.
#ifndef PIANO_ANECHILD_H
#define PIANO_ANECHILD_H
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "aneworker_wire.h"

static inline void aw_answer(const AWMessage *m)
{
    if (send(kAWSocket, m, sizeof *m, 0) != (ssize_t)sizeof *m) _exit(1);        // the helper is gone
}

// A whole message and the descriptors that came with it (-1: none). 0: the helper closed its end.
static inline int aw_next(AWMessage *m, int fds[kAWMaxFds])
{
    size_t got = 0;
    for (int i = 0; i < kAWMaxFds; i++) fds[i] = -1;
    while (got < sizeof *m) {
        char control[CMSG_SPACE(kAWMaxFds * sizeof(int))];
        struct iovec iov = {(char *)m + got, sizeof *m - got};
        struct msghdr h = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof control};
        const ssize_t n = recvmsg(kAWSocket, &h, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&h); c; c = CMSG_NXTHDR(&h, c)) {
            const size_t bytes = c->cmsg_len - CMSG_LEN(0);
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && bytes <= kAWMaxFds * sizeof(int)) memcpy(fds, CMSG_DATA(c), bytes);
        }
        got += (size_t)n;
    }
    return 1;
}

// Maps a descriptor that came with a message and closes it. NULL: no such memory.
static inline void *aw_map(int *fd, uint64_t bytes, int prot)
{
    void *p = *fd < 0 || !bytes ? MAP_FAILED : mmap(NULL, (size_t)bytes, prot, MAP_SHARED, *fd, 0);
    if (*fd >= 0) close(*fd);
    *fd = -1;
    return p == MAP_FAILED ? NULL : p;
}

// Failures on demand, in test builds only. The variable PIANO_ANE_INJECT names holds POINT:NTH:ACTION[:FILE]: at the NTH
// (from 1; 0 = every) open / prove (a first run) / build / run / ran (its answer is out) of this process do ACTION; with FILE only in the process that manages to remove it.
// soft NULL: counts the point and does a hard action (abort, exit, kill, hang); else: is the soft action asked for now?
#ifdef PIANO_ANE_INJECT
static inline int injected(const char *point, const char *soft)
{
    static struct { const char *name; _Atomic int n; } seen[] = {{"open", 0}, {"prove", 0}, {"build", 0}, {"run", 0}, {"ran", 0}};
    char spec[1200], *rest = spec, *at, *nth, *what;
    snprintf(spec, sizeof spec, "%s", getenv(PIANO_ANE_INJECT) ? getenv(PIANO_ANE_INJECT) : "");
    int count = 0;
    for (size_t i = 0; i < sizeof seen / sizeof *seen; i++) if (!strcmp(seen[i].name, point)) count = soft ? seen[i].n : ++seen[i].n;
    if (!(at = strsep(&rest, ":")) || !(nth = strsep(&rest, ":")) || !(what = strsep(&rest, ":")) || strcmp(at, point) || (atoi(nth) && atoi(nth) != count)) return 0;
    const int is_soft = !strcmp(what, "error") || !strcmp(what, "nomem");
    if (is_soft != (soft != NULL) || (soft && strcmp(what, soft)) || (rest && unlink(rest))) return 0;
    if (soft) return 1;
    if (!strcmp(what, "abort")) abort();
    if (!strcmp(what, "exit")) _exit(9);
    if (!strcmp(what, "kill")) kill(getpid(), SIGKILL);
    if (!strcmp(what, "hang")) for (;;) pause();
    return 0;
}
#else
#define injected(point, soft) 0
#endif

#endif
