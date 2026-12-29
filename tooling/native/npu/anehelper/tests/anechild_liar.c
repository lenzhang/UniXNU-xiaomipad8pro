// SPDX-License-Identifier: BSD-2-Clause-Patent
// A CPU child that is no longer the helper's: it says that all is well and that its work took LIAR_SECONDS, which may be
// any number, and never answers a run. (What a client's file could make of the real one, had it taken it over.)
#include "../anechild.h"
#include "../anecpu_wire.h"

int main(void)
{
    AWMessage m = {.kind = kAWUp};
    const double says = atof(getenv("LIAR_SECONDS"));
    aw_answer(&m);
    for (int fds[kAWMaxFds]; aw_next(&m, fds);) {
        if (m.kind != kAWBuild) continue;
        ACJob *j = aw_map(&fds[0], m.job_bytes, PROT_READ | PROT_WRITE);
        if (!j) return 1;
        for (uint32_t i = j->n_in; i < j->n_in + j->n_out; i++) memcpy(j->tensor[i].shape, j->tensor[0].shape, sizeof j->tensor[i].shape);
        m = (AWMessage){.kind = kAWBuilt, .slot = m.slot, .bytes = 1, .seconds = says};
        aw_answer(&m);
    }
    return 0;
}
