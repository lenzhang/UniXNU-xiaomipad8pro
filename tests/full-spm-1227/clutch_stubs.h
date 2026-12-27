/* SPDX-License-Identifier: GPL-2.0-or-later */
struct thread_group { unsigned flags; };
struct sched_clutch { struct thread_group *sc_tg; };
typedef struct group {
    sched_clutch_bucket_cpu_data_t scbg_cpu_data;
    sched_clutch_counter_time_t scbg_interactivity_data, scbg_pending_data;
    sched_bucket_t scbg_bucket;
    struct sched_clutch *scbg_clutch;
} *sched_clutch_bucket_group_t;
#define sched_clutch_hierarchy_locked_assert(...) ((void)0)
#define sched_clutch_global_bucket_load_get(b) 1
#define sched_clutch_bucket_is_above_timeshare(b) ((b) == TH_BUCKET_FIXPRI)
#define SCHED_CLUTCH_BUCKET_GROUP_PENDING_INVALID UINT64_MAX
#define SCHED_CLUTCH_BUCKET_GROUP_ADJUST_RATIO 10
static uint8_t sched_clutch_bucket_group_interactive_pri = 8;
static uint64_t sched_clutch_bucket_group_adjust_threshold = 9600000;
static uint64_t sched_clutch_bucket_group_pending_delta[TH_BUCKET_MAX] = {[TH_BUCKET_SHARE_FG] = 192000};
static uint64_t sched_clutch_thread_quantum[TH_BUCKET_MAX] = {[TH_BUCKET_SHARE_FG] = 192000};
