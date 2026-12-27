/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Foreground work sharing a priority, a runnable background worker,
 * and a compositor returning after consuming twice the Clutch window. */
enum { WINDOW = 9600000, FG = 47, IN = 37, DF = 31, UT = 20, BG = 4 };
static struct pset base, prime;
static struct processor cpu0, cpu1;

static void reset(void)
{
    base = (struct pset){.cluster_id = 0, .pset_runq.highq = -1};
    prime = (struct pset){.cluster_id = 1, .pset_runq.highq = -1};
    cpu0 = (struct processor){.processor_set = &base, .runq.highq = -1};
    cpu1 = (struct processor){.processor_set = &prime, .runq.highq = -1};
    changes = 0;
#if REVISED
    for (unsigned i = AMP_FG; i < AMP_BUCKETS; i++) assert(!amp_load[i]);
#endif
    assert(!sched_run_buckets[TH_BUCKET_RUN]);
}

static void init_group(struct thread_group *group, unsigned flags)
{
    *group = (struct thread_group){.tg_flags = flags};
#if REVISED
    piano_amp_init_group(&group->tg_amp);
#endif
}

static void wake(thread_t t)
{
    t->state = TH_RUN;
    sched_run_incr(t);
}

static void block(thread_t t)
{
    assert(!t->runq);
    t->state = 0;
    sched_run_decr(t);
}

static void start(thread_t t, struct thread_group *tg, int priority, int windows)
{
    *t = (struct thread){.thread_group = tg, .base_pri = priority, .sched_pri = priority,
                         .sched_mode = TH_MODE_TIMESHARE};
    sched_update_thread_bucket(t);
    wake(t);
    active = t;
    for (int i = 0; i < windows; i++) {
        t->ticks += WINDOW;
        lightweight_update_priority(t);
    }
    CHECK(t->cpu_delta == t->ticks && t->sched_usage == t->ticks);
}

static void enqueue(processor_t cpu, thread_t t)
{
    sched_amp_processor_enqueue(cpu, t, SCHED_TAILQ);
}

static thread_t pick(processor_t cpu)
{
    return sched_amp_choose_thread(cpu, 0, NULL, 0);
}

static void replay(int pri)
{
    reset();
    struct thread_group work, render, background;
    struct thread worker, ui, bg;
    init_group(&work, 0);
    struct thread_group home = {};
    struct thread creator = {.thread_group = &home};
    unsigned flags = work_interval_default_thread_group_flags(&creator,
        WORK_INTERVAL_TYPE_FRAME_COMPOSITOR | WORK_INTERVAL_FLAG_GROUP);
    init_group(&render, flags);
    init_group(&background, 0);
    start(&worker, &work, pri, 1);
    start(&ui, &render, pri, 2);
    start(&bg, &background, BG, 0);
    block(&ui);
    enqueue(&cpu0, &worker);
    enqueue(&cpu0, &bg);
    ++clock_ticks;
    wake(&ui);
    enqueue(&cpu0, &ui);
    CHECK(!sched_amp_choose_thread(&cpu0, pri + 1, NULL, 0));
    thread_t first = pick(&cpu0);
    bool leads = pri == FG || pri == IN;
    printf("AMP priority %d first %s", pri, first == &ui ? "compositor" : "worker");
    CHECK(first == (leads ? &ui : &worker));
#if REVISED
    struct piano_amp_bucket *b = piano_amp_bucket(&render, ui.th_amp_run_bucket);
    printf(" score %llu", (unsigned long long)b->score.count);
    CHECK(b->score.count == (leads ? 16 : pri == DF ? 8 : 4));
    CHECK(b->cpu.used == 2 * WINDOW / 10);
#endif
    puts("");
    CHECK(!first->runq && base.pset_runq.count == 2);
    CHECK(base.pset_runq.urgency == (pri > BASEPRI_USER_INITIATED));
    CHECK(pick(&cpu0) == (first == &ui ? &worker : &ui));
    CHECK(pick(&cpu0) == &bg);
    CHECK(!base.pset_runq.count && !base.pset_runq.bitmap && !base.pset_runq.urgency && changes == 6);
    block(&ui); block(&worker); block(&bg);
}

static void starvation(void)
{
    reset();
    struct thread_group work, render;
    struct thread worker, ui;
    init_group(&work, 0);
    init_group(&render, THREAD_GROUP_FLAGS_CRITICAL);
    start(&worker, &work, FG, 1);
    start(&ui, &render, FG, 2);
    enqueue(&cpu0, &worker);
    enqueue(&cpu0, &ui);
    /* Clutch FG delay + two loaded group buckets times FG quantum. */
    const uint64_t step = 192000 + 2 * 192000;
    unsigned first_service = UINT32_MAX;
    for (unsigned i = 0; i <= 8; i++) {
        thread_t next = pick(&cpu0);
        if (next == &worker && first_service == UINT32_MAX) first_service = i;
#if REVISED
        CHECK(piano_amp_bucket(&work, AMP_FG)->score.count == 8 + i);
#endif
        active = next;
        next->ticks += step;
        clock_ticks += step;
        lightweight_update_priority(next);
        enqueue(&cpu0, next);
    }
    printf("AMP first worker service at interval %u\n", first_service);
    CHECK(first_service == 8);
    thread_t first = pick(&cpu0);
    CHECK(pick(&cpu0) != first);
    block(&ui); block(&worker);
}

static void removals(void)
{
    reset();
    struct thread_group work, render;
    struct thread a, b, c, ui;
    init_group(&work, 0);
    init_group(&render, THREAD_GROUP_FLAGS_CRITICAL);
    start(&a, &work, FG, 1);
    start(&b, &work, FG, 0);
    start(&c, &work, FG, 0);
    start(&ui, &render, FG, 1);
    uint64_t start_at = clock_ticks;
    enqueue(&cpu0, &a);
    enqueue(&cpu0, &b);
    enqueue(&cpu1, &c);
    ++clock_ticks;
    b.base_pri = IN;
    sched_update_thread_bucket(&b);
    CHECK(sched_amp_processor_queue_remove(&cpu0, &b));
    CHECK(!sched_amp_processor_queue_remove(&cpu0, &b));
    struct pulled_thread_queue pulled = {};
    sched_amp_processor_queue_shutdown(&cpu1, &pulled);
    CHECK(!prime.pset_runq.count && pulled.count == 1);
    CHECK(!late_unlinks);
    enqueue(&cpu0, &ui);
#if REVISED
    struct piano_amp_bucket *state = piano_amp_bucket(&work, AMP_FG);
    CHECK(amp_load[AMP_FG] == 2 && !amp_load[AMP_IN]);
    CHECK(state->running.count == 2 && piano_amp_bucket(&work, AMP_IN)->running.count == 1);
    CHECK(state->pending.stamp == start_at && state->pending.count == 1);
    CHECK(state->queued[0] == 1 && !state->queued[1]);
#endif
    thread_t first = pick(&cpu0);
    CHECK(first == &ui);
    enqueue(&cpu0, first);
    const uint64_t step = 3 * 192000;
    clock_ticks = start_at + 256 * step + 3;
    enqueue(&cpu0, &c);
    thread_t next = pick(&cpu0);
    CHECK(next == &a);
#if REVISED
    CHECK(state->score.count == 16 && state->pending.count == 1);
    CHECK(state->pending.stamp == clock_ticks);
#endif
    pick(&cpu0); pick(&cpu0);
    block(&a); block(&b); block(&c); block(&ui);
#if REVISED
    CHECK(state->pending.stamp == UINT64_MAX && !state->pending.count && !state->running.count);
    CHECK(state->cpu.used == 0 && state->cpu.blocked == 2 * WINDOW / 10);
#endif
}

static void precedence(void)
{
    reset();
    struct thread_group work, render;
    struct thread bound, high, ui, a;
    init_group(&work, 0);
    init_group(&render, THREAD_GROUP_FLAGS_CRITICAL);
    start(&bound, &work, FG, 0);
    bound.bound_processor = &cpu0;
    start(&high, &work, FG + 1, 0);
    start(&ui, &render, FG, 2);
    start(&a, &work, FG, 2);
    enqueue(&cpu0, &bound);
    enqueue(&cpu0, &high);
    enqueue(&cpu0, &a);
    enqueue(&cpu0, &ui);
    CHECK(pick(&cpu0) == &high);
    CHECK(pick(&cpu0) == &bound);
    CHECK(pick(&cpu0) == &ui);
    pick(&cpu0);
    block(&bound); block(&high); block(&a); block(&ui);
}

static void change_group(void)
{
    reset();
    struct thread_group home, render, work;
    struct thread ui, peer, fixed;
    init_group(&home, 0);
    init_group(&render, THREAD_GROUP_FLAGS_CRITICAL);
    init_group(&work, 0);
    start(&ui, &home, FG, 0);
    active = &ui;
    ui.ticks = WINDOW;
    thread_set_resolved_thread_group(&ui, &home, &render, true);
    CHECK(ui.cpu_delta == WINDOW && ui.sched_time_save == WINDOW);
    ui.ticks += WINDOW;
    lightweight_update_priority(&ui);
    CHECK(ui.cpu_delta == 2 * WINDOW && ui.sched_usage == 2 * WINDOW);
#if REVISED
    struct piano_amp_bucket *old = piano_amp_bucket(&home, AMP_FG);
    struct piano_amp_bucket *current = piano_amp_bucket(&render, AMP_FG);
    CHECK(!old->running.count && old->cpu.used == WINDOW);
    CHECK(current->running.count == 1 && current->cpu.used == WINDOW);
#endif
    /* The full tick consumes only the remaining part after the lightweight
     * and group-transfer updates. XNU's first decay shift is 1/2 + 1/8. */
    ui.ticks += WINDOW;
    sched_tick = 1;
    update_priority(&ui);
    CHECK(ui.cpu_delta == 0 && ui.cpu_usage == 3 * WINDOW * 5 / 8);
    CHECK(ui.sched_usage == ui.cpu_usage);
#if REVISED
    CHECK(current->cpu.used == 2 * WINDOW);
#endif
    start(&peer, &work, FG, 1);
    start(&fixed, &work, FG, 0);
    fixed.sched_mode = TH_MODE_FIXED;
    sched_update_thread_bucket(&fixed);
    enqueue(&cpu0, &fixed);
    enqueue(&cpu0, &peer);
    enqueue(&cpu0, &ui);
    CHECK(pick(&cpu0) == &fixed);
    CHECK(pick(&cpu0) == &ui);
    pick(&cpu0);
    block(&ui); block(&peer); block(&fixed);
#if REVISED
    uint64_t blocked = current->cpu.blocked;
    clock_ticks += WINDOW / 10;
    wake(&ui);
    CHECK(current->cpu.blocked == blocked + WINDOW / 10);
    block(&ui);
#endif
}

int main(void)
{
#if REVISED
    piano_amp_init();
    printf("AMP group bytes %zu\n", sizeof(struct piano_amp_group));
#endif
    replay(FG); replay(IN); replay(DF); replay(UT);
    starvation(); removals(); precedence(); change_group();
    reset();
    return result("amp");
}
