/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Guard transitions and FastRPC release ownership. */
#include "SensorsGuard.h"
#include "SensorsRpc.h"
#include "SensorsHealth.h"
#include "check.h"

static uint64_t now(void *p) { (void)p; return 100; }
static void wait_ms(void *p, uint32_t ms) { (void)p; (void)ms; }

int main(void)
{
    PianoAdspHealth h = {.version = PIANO_ADSP_HEALTH_VERSION, .dsp_up = 1, .fatal_reports = 4};
    h.crash[0] = 'x';
    SgDsp healthy = sensors_dsp_of(&h);
    CHECK(!healthy.fatal && !healthy.crash);
    h.fatal = 1;
    healthy = sensors_dsp_of(&h);
    CHECK(healthy.fatal);

    SgGuard g;
    sg_init(&g, NULL);
    SgDsp d = {.dsp_up = 1, .charger_state = SG_CHARGER_UP, .charger_ups = 1, .link_generation = 1};
    uint64_t t = 0;
    CHECK(sg_observe(&g, &d, t) == SG_RUN);
    for (unsigned i = 0; i < 20; i++) {
        sg_result(&g, 0, t);
        CHECK(g.state == SG_BACKOFF);
        if (i != 19) {
            t = g.backoff_until;
            CHECK(sg_observe(&g, &d, t) == SG_RUN);
        }
    }
    d.link_generation++;
    d.charger_ups++;
    CHECK(sg_observe(&g, &d, ++t) == SG_RUN);
    CHECK(!g.failures && !g.backoff_until);
    d.fatal = 1;
    CHECK(sg_observe(&g, &d, ++t) == SG_WAIT);
    CHECK(!sg_serve_files(&g));
    d.fatal = 0;
    d.link_generation++;
    CHECK(sg_observe(&g, &d, ++t) == SG_RUN);
    d.charger_state = 0;
    CHECK(sg_observe(&g, &d, ++t) == SG_WAIT);
    d.charger_state = SG_CHARGER_UP;
    CHECK(sg_observe(&g, &d, ++t) == SG_RUN);

    SsrCore *c = calloc(1, sizeof(*c));
    CHECK(c);
    SsrConfig cfg = {0};
    SsrOps ops = {.now_ms = now, .wait = wait_ms};
    ssr_core_init(c, &ops, &cfg);
    ssr_core_abort(c, "test");
    CHECK(ssr_core_retry(c));
    ssr_core_abort(c, "test");
    c->status.release = SSR_RELEASE_UNANSWERED;
    CHECK(!ssr_core_retry(c));
    ssr_core_channel(c, 0);
    CHECK(ssr_core_step(c));
    CHECK(c->status.stage == SsrStChannel && c->status.release == SSR_RELEASE_NONE);
    free(c);
    printf("PASS lifecycle %u checks\n", checks);
}
