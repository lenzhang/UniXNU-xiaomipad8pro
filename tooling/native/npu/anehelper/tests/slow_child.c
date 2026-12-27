// SPDX-License-Identifier: BSD-2-Clause-Patent
// A child as on a busy Mac, without the load: it is late at its start and with each piece of work, by the milliseconds of
// ANEHELPER_TEST_SLOW=START:BUILD:RUN. hostbuild.py adds this file to the test builds of the children only when the
// variable is set (recvmsg and dispatch_async are renamed in them); the helper and the simulator know nothing of it.
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>

#include "../aneworker_wire.h"

ssize_t slow_recvmsg(int fd, struct msghdr *h, int flags);
void slow_dispatch_async(dispatch_queue_t queue, dispatch_block_t work);

static long g_ms[3], g_next;                               // g_next: for the work that was read last
static int g_threads;

static void nap(long ms) { nanosleep(&(struct timespec){ms / 1000, ms % 1000 * 1000000}, NULL); }

__attribute__((constructor)) static void start(void)
{
    const char *v = getenv("ANEHELPER_TEST_SLOW"), *of = getprogname();
    if (v) sscanf(v, "%ld:%ld:%ld", &g_ms[0], &g_ms[1], &g_ms[2]);
    g_threads = of && !__builtin_strcmp(of, "piano-ane-cpu");     // it works in threads and goes on reading
    nap(g_ms[0]);
}

ssize_t slow_recvmsg(int fd, struct msghdr *h, int flags)
{
    const ssize_t n = recvmsg(fd, h, flags);
    if (n != (ssize_t)sizeof(AWMessage)) return n;
    const AWMessage *m = h->msg_iov->iov_base;
    g_next = m->kind == kAWBuild ? g_ms[1] : m->kind == kAWRun ? g_ms[2] : 0;
    if (!g_threads) nap(g_next);
    return n;
}

void slow_dispatch_async(dispatch_queue_t queue, dispatch_block_t work)
{
    const long ms = g_next;
    dispatch_async(queue, ^{ nap(ms); work(); });
}
