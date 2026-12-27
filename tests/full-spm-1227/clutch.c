/* SPDX-License-Identifier: GPL-2.0-or-later */
#define SCORE(t) sched_clutch_bucket_group_interactivity_score_calculate(&g, t)
static void remove_member(struct group *g, uint64_t now, bool service)
{
#if REVISED
    sched_clutch_bucket_group_thr_count_dec(g, now, service);
#else
    (void)service;
    sched_clutch_bucket_group_thr_count_dec(g, now);
#endif
}
int main(void)
{
    struct thread_group tg = {};
    struct sched_clutch clutch = {&tg};
    struct group g = {.scbg_bucket = TH_BUCKET_SHARE_FG, .scbg_clutch = &clutch};
    g.scbg_interactivity_data.scct_timestamp = 1;
    g.scbg_cpu_data.cpu_data.scbcd_cpu_used = 1000;
    uint64_t step = 2 * 192000, start = 10;
    sched_clutch_bucket_group_thr_count_inc(&g, start);
    CHECK(SCORE(start + step) == 1);
    CHECK(g.scbg_cpu_data.cpu_data.scbcd_cpu_used + g.scbg_cpu_data.cpu_data.scbcd_cpu_blocked == 960000);
    CHECK(SCORE(start + 257 * step + 3) == 16);
    CHECK(g.scbg_pending_data.scct_timestamp == start + 257 * step);
    uint64_t pending = g.scbg_pending_data.scct_timestamp;
    sched_clutch_bucket_group_thr_count_inc(&g, pending + 4);
    remove_member(&g, pending + 5, false);
    CHECK(g.scbg_pending_data.scct_timestamp == pending && g.scbg_pending_data.scct_count == 1);
    sched_clutch_bucket_group_thr_count_inc(&g, pending + 6);
    remove_member(&g, pending + 7, true);
    CHECK(g.scbg_pending_data.scct_timestamp == pending + 7);
    remove_member(&g, pending + 8, false);
    CHECK(!g.scbg_pending_data.scct_count && g.scbg_pending_data.scct_timestamp == UINT64_MAX);
    tg.flags = THREAD_GROUP_FLAGS_CRITICAL;
    g.scbg_cpu_data.cpu_data.scbcd_cpu_used = 1000;
    g.scbg_cpu_data.cpu_data.scbcd_cpu_blocked = 0;
    uint64_t now = pending + 10;
    g.scbg_interactivity_data.scct_count = 0;
    CHECK(SCORE(now - 10) == 16);
    CHECK(SCORE(++now) == 16 && g.scbg_interactivity_data.scct_count == 16);
    g.scbg_bucket = TH_BUCKET_SHARE_IN;
    CHECK(SCORE(++now) == 16);
    g.scbg_bucket = TH_BUCKET_SHARE_DF;
    CHECK(SCORE(++now) == 8);
    g.scbg_bucket = TH_BUCKET_SHARE_UT;
    CHECK(SCORE(++now) == 0);
    g.scbg_bucket = TH_BUCKET_SHARE_BG;
    CHECK(SCORE(++now) == 0);
#if REVISED
    /* The old zero-blocked rescale divides by zero in C. Don't execute UB on the host. */
    g.scbg_cpu_data.cpu_data.scbcd_cpu_used = sched_clutch_bucket_group_adjust_threshold;
    CHECK(SCORE(++now) == 0 && g.scbg_cpu_data.cpu_data.scbcd_cpu_used == 960000);
#endif
    return result(CONFIG_SCHED_EDGE ? "edge" : "clutch");
}
