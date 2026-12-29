// SPDX-License-Identifier: BSD-2-Clause-Patent
// A child that reports steady times the test chooses: ANE_CHILD_BUILD_MS for a build, and for a run ANE_CHILD_CPU_MS or
// ANE_CHILD_DSP_MS. It is started as the CPU child with the store folder as its one argument, and as the DSP child with
// none. It sleeps the time it reports, so the helper's own clock sees no less, and answers well (the outputs stay zero).
#include "../anechild.h"
#include "../anecpu_wire.h"
#include <time.h>

static void sleep_ms(double ms)
{
    if (!(ms > 0)) return;
    const double whole = (double)(long long)(ms / 1e3);
    struct timespec t = {(time_t)whole, (long)((ms - whole * 1e3) * 1e6)};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static double env_ms(const char *name)
{
    const char *v = getenv(name);
    return v ? atof(v) : 0;
}

int main(int argc, char **argv)
{
    (void)argv;
    const int cpu = argc == 2;                    // the CPU child has the store folder as its one argument; the DSP has
                                                  // its cache folder and build version
    const double build_ms = env_ms("ANE_CHILD_BUILD_MS");
    const double run_ms = env_ms(cpu ? "ANE_CHILD_CPU_MS" : "ANE_CHILD_DSP_MS");
    void *out[kAWSlots] = {0};
    size_t out_bytes[kAWSlots] = {0};
    AWMessage m = {.kind = kAWUp, .result = kAWGood};
    aw_answer(&m);
    for (int fds[kAWMaxFds]; aw_next(&m, fds);) {
        const uint32_t slot = m.slot < kAWSlots ? m.slot : 0;
        AWMessage a = {.slot = m.slot, .result = kAWGood};
        if (m.kind == kAWBuild) {
            ACJob *j = aw_map(&fds[0], m.job_bytes, PROT_READ | PROT_WRITE);
            if (!j) return 1;
            if (cpu) {                            // the CPU child: its job is an ACJob, and its outputs take the input's shape
                if (!j->n_in) return 1;
                for (uint32_t i = j->n_in; i < j->n_in + j->n_out; i++) memcpy(j->tensor[i].shape, j->tensor[0].shape, sizeof j->tensor[0].shape);
            }
            sleep_ms(build_ms);
            a.kind = kAWBuilt; a.bytes = 1; a.total_bytes = 1; a.seconds = build_ms / 1e3;
        } else if (m.kind == kAWRun) {
            if (m.out_bytes) {
                if (out[slot]) munmap(out[slot], out_bytes[slot]);
                out_bytes[slot] = (size_t)m.out_bytes;
                out[slot] = aw_map(&fds[0], m.out_bytes, PROT_READ | PROT_WRITE);
                if (!out[slot]) return 1;
                memset(out[slot], 0, out_bytes[slot]);
            }
            sleep_ms(run_ms);
            a.kind = kAWRan; a.total_bytes = 1; a.seconds = run_ms / 1e3;
        } else if (m.kind == kAWDrop) {
            if (out[slot]) { munmap(out[slot], out_bytes[slot]); out[slot] = NULL; out_bytes[slot] = 0; }
            continue;
        } else return 1;
        for (int i = 0; i < kAWMaxFds; i++) if (fds[i] >= 0) close(fds[i]);
        aw_answer(&a);
    }
    return 0;
}
