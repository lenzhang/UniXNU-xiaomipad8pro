// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "anereader.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "aneworker.h"

// Two threads, and one more whenever a job has waited two seconds for one: the others are stuck in somebody's file.
enum { kUsual = 2, kMost = 16, kPatience = 2, kStack = 8 << 20 };

struct AReader {
    pthread_mutex_t lock;
    pthread_cond_t change;
    ARJob *waiting, **waiting_last, *done, **done_last;
    const ARJob *running[kMost];
    int threads, busy, stop, left;             // left: the loop is gone; the last thread frees this
    unsigned jobs;
    double again;                              // no thread was to be had: when to ask next
    int pipe[2];
};

static void free_reader(AReader *r)
{
    for (int i = 0; i < 2; i++) if (r->pipe[i] >= 0) close(r->pipe[i]);
    pthread_cond_destroy(&r->change);
    pthread_mutex_destroy(&r->lock);
    free(r);
}

// The first waiting job whose key no thread has at the moment.
static ARJob **runnable(AReader *r)
{
    for (ARJob **at = &r->waiting; *at; at = &(*at)->next) {
        int taken = 0;
        for (int i = 0; i < kMost; i++) taken |= r->running[i] && !strcmp(r->running[i]->key, (*at)->key);
        if (!taken) return at;
    }
    return NULL;
}

static void wake_loop(AReader *r) { while (write(r->pipe[1], "", 1) < 0 && errno == EINTR) {} }            // a full pipe is readable all the same

static void *read_files(void *ctx)
{
    AReader *r = ctx;
    pthread_mutex_lock(&r->lock);
    while (!r->stop) {
        ARJob **at = runnable(r), *job = at ? *at : NULL;
        if (!job) { pthread_cond_wait(&r->change, &r->lock); continue; }
        if (!(*at = job->next)) r->waiting_last = at;
        int me = 0;
        while (r->running[me]) me++;                                          // as many places as threads
        r->running[me] = job; r->busy++; r->jobs++;
        if (r->waiting) wake_loop(r);                                         // another reader may be wanted now
        pthread_mutex_unlock(&r->lock);
        job->work(job);
        pthread_mutex_lock(&r->lock);
        r->running[me] = NULL; r->busy--;
        job->next = NULL;
        if (r->stop) { pthread_mutex_unlock(&r->lock); job->drop(job); pthread_mutex_lock(&r->lock); break; }
        *r->done_last = job; r->done_last = &job->next;
        pthread_cond_broadcast(&r->change);                                   // its key is free
        wake_loop(r);
    }
    r->threads--;
    pthread_cond_broadcast(&r->change);
    const int last = r->left && !r->threads;
    pthread_mutex_unlock(&r->lock);
    if (last) free_reader(r);
    return NULL;
}

static void one_more(AReader *r)
{
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&a, kStack);                                    // the readers were written for a main thread's
    r->threads++;
    if (pthread_create(&t, &a, read_files, r)) { r->threads--; r->again = aw_now() + 1; }
    pthread_attr_destroy(&a);
}

AReader *ar_create(void)
{
    AReader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    pthread_mutex_init(&r->lock, NULL);
    pthread_cond_init(&r->change, NULL);
    r->waiting_last = &r->waiting; r->done_last = &r->done;
    if (pipe(r->pipe)) r->pipe[0] = r->pipe[1] = -1;
    for (int i = 0; i < 2 && r->pipe[0] >= 0; i++) { fcntl(r->pipe[i], F_SETFL, O_NONBLOCK); fcntl(r->pipe[i], F_SETFD, FD_CLOEXEC); }
    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < kUsual && r->pipe[0] >= 0; i++) one_more(r);
    const int threads = r->threads;
    pthread_mutex_unlock(&r->lock);
    if (threads) return r;
    free_reader(r);
    return NULL;
}

void ar_destroy(AReader *r, double end)
{
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    r->stop = 1;
    pthread_cond_broadcast(&r->change);
    for (double left; r->threads && (left = end - aw_awake()) > 0;)
        pthread_cond_timedwait_relative_np(&r->change, &r->lock, &(struct timespec){(time_t)left, (long)((left - (double)(time_t)left) * 1e9)});
    ARJob *lists[2] = {r->waiting, r->done};
    r->waiting = r->done = NULL;
    r->left = 1;
    const int last = !r->threads;
    pthread_mutex_unlock(&r->lock);
    if (last) free_reader(r);
    for (int i = 0; i < 2; i++) for (ARJob *j; (j = lists[i]);) { lists[i] = j->next; j->drop(j); }
}

// When the next reader is to be started: 1e30 = none is wanted.
static double wanted_at(AReader *r)
{
    ARJob **at = r->busy == r->threads && r->threads < kMost ? runnable(r) : NULL;
    return at ? fmax((*at)->since + (r->threads < kUsual ? 0 : kPatience), r->again) : 1e30;
}

void ar_add(AReader *r, ARJob *job)
{
    job->next = NULL; job->since = aw_now();
    pthread_mutex_lock(&r->lock);
    *r->waiting_last = job; r->waiting_last = &job->next;
    pthread_cond_broadcast(&r->change);
    pthread_mutex_unlock(&r->lock);
}

ARJob *ar_take(AReader *r)
{
    char drain[64];
    pthread_mutex_lock(&r->lock);
    if (wanted_at(r) <= aw_now()) one_more(r);
    ARJob *job = r->done;
    if (job) { if (!(r->done = job->next)) r->done_last = &r->done; job->next = NULL; }
    else while (read(r->pipe[0], drain, sizeof drain) > 0) {}
    pthread_mutex_unlock(&r->lock);
    return job;
}

int ar_fd(const AReader *r) { return r->pipe[0]; }

double ar_wake(AReader *r)
{
    pthread_mutex_lock(&r->lock);
    const double at = r->done ? 0 : wanted_at(r), now = aw_now();
    pthread_mutex_unlock(&r->lock);
    return at > now ? at - now : 0;
}

void ar_write_state(AReader *r, FILE *out)
{
    int waiting = 0;
    pthread_mutex_lock(&r->lock);
    for (const ARJob *j = r->waiting; j; j = j->next) waiting++;
    const int threads = r->threads, busy = r->busy + (r->done != NULL);
    const unsigned jobs = r->jobs;
    pthread_mutex_unlock(&r->lock);
    fprintf(out, "files readers=%d busy=%d waiting=%d jobs=%u\n", threads, busy, waiting, jobs);
}
