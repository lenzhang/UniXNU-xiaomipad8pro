/* SPDX-License-Identifier: GPL-2.0-or-later */
/* macOS compatibility shim for explicit_bzero, EREMOTEIO, and pthread_cond_clockwait. */
#ifndef PIANO_MACOS_COMPAT_H
#define PIANO_MACOS_COMPAT_H

#define __STDC_WANT_LIB_EXT1__ 1
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef EREMOTEIO
#define EREMOTEIO EIO
#endif
#ifndef EUCLEAN
#define EUCLEAN EIO
#endif

static inline void explicit_bzero(void *s, size_t n)
{
    if (s && n)
        (void)memset_s(s, n, 0, n);
}

static inline int pthread_cond_clockwait(pthread_cond_t *cond,
                                         pthread_mutex_t *mutex,
                                         clockid_t clock_id,
                                         const struct timespec *abstime)
{
    struct timespec now, rel;
    if (clock_gettime(clock_id, &now) != 0)
        return errno ? errno : EINVAL;
    rel.tv_sec = abstime->tv_sec - now.tv_sec;
    rel.tv_nsec = abstime->tv_nsec - now.tv_nsec;
    if (rel.tv_nsec < 0) {
        rel.tv_sec -= 1;
        rel.tv_nsec += 1000000000L;
    }
    if (rel.tv_sec < 0) {
        rel.tv_sec = 0;
        rel.tv_nsec = 0;
    }
    return pthread_cond_timedwait_relative_np(cond, mutex, &rel);
}

#endif
