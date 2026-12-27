/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Same public calls on both pinned and integrated sources. Report every difference. */
#include "SensorsGuard.h"
#include "SensorsHealth.h"
#include "SensorsStream.h"
#include "AutoRotate.h"
#include <stdio.h>

static unsigned failures;
static void expect(const char *name, int ok)
{
    if (!ok) ++failures;
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}

static uint64_t now(void *ctx) { (void)ctx; return 1; }

int main(void)
{
    PianoAdspHealth h = {.version = PIANO_ADSP_HEALTH_VERSION, .dsp_up = 1, .charger_pd = SG_CHARGER_UP};
    SgDsp d = sensors_dsp_of(&h);
    SgGuard g;
    sg_init(&g, NULL);
    expect("ready without settling", sg_observe(&g, &d, 0) == SG_RUN);
    uint64_t t = 20000; /* old default settle */
    sg_observe(&g, &d, t);
    for (unsigned i = 0; i < 20; ++i) {
        sg_result(&g, 0, t);
        if (i != 19) sg_observe(&g, &d, t = g.backoff_until);
    }
    expect("backoff after 20 failures", g.state == SG_BACKOFF);
    ++d.link_generation;
    ++d.charger_ups;
    expect("new generation clears backoff", sg_observe(&g, &d, ++t) == SG_RUN && !g.failures);
    h.fatal_reports = 4;
    h.crash[0] = 'x';
    d = sensors_dsp_of(&h);
    expect("past reports are historical", !d.fatal && !d.crash);

    SsConditions conditions = {.display = 1, .lid = 0, .accel_consumer = 1};
    expect("closed lid blocks a detached accelerometer", !ss_accel_wanted(&conditions));
    static SsEngine engine;
    const SsOps ops = {.now_ms = now};
    ss_init(&engine, &ops, NULL);
    ss_port_opened(&engine, SS_ACCEL);
    ss_service(&engine, SS_ACCEL, 1, 1);
    ss_service(&engine, SS_ACCEL, 0, 2);
    const uint8_t queued[] = {0};
    ss_receive(&engine, SS_ACCEL, queued, sizeof queued);
    expect("discard queued packet before decoding", engine.ch[SS_ACCEL].ignored && !engine.ch[SS_ACCEL].malformed);

    PasConfig c;
    pas_defaults(&c);
    PasStream s;
    pas_init(&s, &c);
    pas_want(&s, 1, 1);
    t = 1;
    for (unsigned i = 0; i < 12 && pas_action(&s, t) == PAS_ACT_ENABLE; ++i) {
        pas_sent(&s, PAS_ACT_ENABLE, t);
        pas_response(&s, 0, t);
        t = s.retry_at;
    }
    expect("enable after 12 refusals", s.errors == 12 && pas_action(&s, t) == PAS_ACT_ENABLE);
    pas_want(&s, 0, t - 1);
    pas_want(&s, 1, t - 1);
    expect("new demand clears stream backoff", pas_action(&s, t - 1) == PAS_ACT_ENABLE);

    ParConfig cfg;
    par_defaults(&cfg);
    ParAgent a;
    par_init(&a, &cfg);
    par_observed(&a, 0, 1);
    par_edge(&a, PS_EDGE_LEFT, 1000);
    par_step(&a, 1000, 1);
    t = 1000 + cfg.rot.settle_ms;
    for (unsigned i = 0; i < 8 && par_step(&a, t, 1).apply == 90; ++i) {
        par_applied(&a, 90, 0, t);
        t = a.retry_at;
    }
    expect("rotation after eight refusals", a.refused == 8 && par_step(&a, t, 1).apply == 90);
    par_edge(&a, PS_EDGE_RIGHT, t + 10);
    expect("fresh edge clears rotation backoff", !a.failures && !a.retry_at);
    return failures != 0;
}
