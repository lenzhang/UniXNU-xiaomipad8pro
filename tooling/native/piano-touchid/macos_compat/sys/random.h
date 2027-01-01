/* SPDX-License-Identifier: GPL-2.0-or-later */
/* macOS compatibility shim for Linux <sys/random.h> getrandom(). */
#ifndef PIANO_MACOS_COMPAT_SYS_RANDOM_H
#define PIANO_MACOS_COMPAT_SYS_RANDOM_H

#include <stddef.h>
#include <stdlib.h>
#include <sys/types.h>

static inline ssize_t getrandom(void *buf, size_t buflen, unsigned int flags)
{
    (void)flags;
    arc4random_buf(buf, buflen);
    return (ssize_t)buflen;
}

#endif
