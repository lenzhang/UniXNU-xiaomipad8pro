/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "checks.h"
int main(void)
{
    const uint32_t ui = THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS;
    const uint32_t types[] = {WORK_INTERVAL_TYPE_CA_RENDER_SERVER, WORK_INTERVAL_TYPE_FRAME_COMPOSITOR};
    const uint32_t group = WORK_INTERVAL_FLAG_GROUP;
    struct thread_group home = {}, other = {.tg_flags = THREAD_GROUP_FLAGS_APPLICATION};
    struct thread holder = {.home = &other};
    caller.home = &home;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned type = types[i];
        home.tg_flags = 0;
        allow = false;
        CHECK(create(type | group) == EPERM);
        CHECK(create(type | group | WORK_INTERVAL_FLAG_UNRESTRICTED) == EINVAL);
        CHECK(home.tg_flags == 0);
        CHECK(create(WORK_INTERVAL_TYPE_CA_CLIENT) == 0 && !home.tg_flags);
        CHECK(create(WORK_INTERVAL_TYPE_COREAUDIO | group | WORK_INTERVAL_FLAG_UNRESTRICTED) == 0);
        allow = true;
        unsigned before = machine_updates;
        CHECK(create(type | group) == 0 && interval.wi_group->tg_flags == ui);
        CHECK(home.tg_flags == ui && machine_updates == before + 1 && !locked);
        int32_t shift = -1;
        uint64_t maximum = UINT64_MAX;
        boolean_t limited = false;
        caller.sched_mode = TH_MODE_TIMESHARE;
        timer_compute_leeway(&caller, TIMER_CALL_USER_NORMAL, &shift, &maximum, &limited);
        CHECK(maximum == 0);
        CHECK(create(group) == 0 && interval.wi_group->tg_flags == ui);
        CHECK(create(type | group | WORK_INTERVAL_FLAG_HAS_WORKLOAD_ID) == 0 && !interval.wi_group);
        CHECK(set_workload_group(&interval, &holder, false, false, 0) == ui);
        CHECK(set_workload_group(&interval, &holder, true, true, THREAD_GROUP_FLAGS_EFFICIENT)
            == THREAD_GROUP_FLAGS_EFFICIENT);
        CHECK(set_workload_group(&interval, &holder, true, false, 0) == other.tg_flags);
        CHECK(machine_updates == before + 1);
        home.tg_flags = 0;
        CHECK(create(type) == 0 && interval.wi_group == &home && home.tg_flags == ui);
        home.tg_flags = THREAD_GROUP_FLAGS_APPLICATION;
        CHECK(create(type | group) == 0 && home.tg_flags ==
            (THREAD_GROUP_FLAGS_APPLICATION | THREAD_GROUP_FLAGS_STRICT_TIMERS));
        CHECK(interval.wi_group->tg_flags == ui);
    }
    caller.home = tg_system;
    CHECK(create(types[0] | group) == 0 && !tg_system->tg_flags && interval.wi_group->tg_flags == ui);
    join_status = KERN_FAILURE;
    CHECK(create(group) == EALREADY && releases == 1);
    return result("interval");
}
