// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the actual SSC/QMI fixture. All state belongs to this test executable.
#define main streams_suite
#include <streams.c>
#undef main

static int permit;
static int admit_list(void *ctx) { (void)ctx; return permit; }

void replay_init(ScClient **client, SsEngine **engine)
{
    static const ScOps ops = {NULL, list_now, list_send, admit_list, list_result, list_trace, list_changed};
    fresh(NULL);
    sc_init(&list, &ops);
    ss_port_opened(&eng, SS_LIGHT);
    ss_port_opened(&eng, SS_ACCEL);
    *engine = &eng;
    *client = &list;
    pose[0] = 0;
    pose[1] = 9.81f;
}

void replay_discover(void)
{
    permit = 1;
    list_serve();
    permit = 0;
    CHECK(sc_settled(&list));
}

void replay_lost(void)
{
    for (int i = 0; i < SS_STREAMS; ++i) {
        hub[i].pending = hub[i].enabled = 0;
        hub[i].client++;
    }
}

uint64_t replay_now(void) { return clock_ms; }
void replay_step(unsigned ms) { clock_ms += ms; hub_step(); }
unsigned replay_sent(void) { return list_sent + hub[SS_ACCEL].requests + hub[SS_LIGHT].requests; }
