/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <assert.h>
#include "checks.h"
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#if !AMP_REPLAY
#define THREAD_GROUP_FLAGS_CRITICAL 4
#define THREAD_GROUP_FLAGS_STRICT_TIMERS 0x400
#define thread_group_get_flags(tg) ((tg)->flags)
#endif
/* Single-threaded replay. The same successful RMW and give-up paths run on both sides. */
#define os_atomic_load(p,m) (*(p))
#define os_atomic_load_wide(p,m) (*(p))
#define os_atomic_inc(p,m) (++*(p))
#define os_atomic_dec(p,m) (--*(p))
#define os_atomic_add(p,v,m) (*(p) += (v))
#define os_atomic_rmw_loop(p,ov,nv,m,...) do { (ov)=*(p); __VA_ARGS__; *(p)=(nv); } while (0)
#define os_atomic_rmw_loop_give_up() break
enum { TH_BUCKET_FIXPRI, TH_BUCKET_SHARE_FG,
#if !AMP_REPLAY
       TH_BUCKET_SHARE_IN,
#endif
       TH_BUCKET_SHARE_DF,
       TH_BUCKET_SHARE_UT, TH_BUCKET_SHARE_BG, TH_BUCKET_RUN, TH_BUCKET_MAX };
typedef unsigned sched_bucket_t;
