// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_surface_fence_host.cpp -o /tmp/gop_surface_fence_host && /tmp/gop_surface_fence_host
//
// The per-surface GPU fence (NativeAdrenoSurfaceFence.h) as the display uses it: a model of the GPU ring and of the provider PianoA830
// publishes ("native-adreno-surface-fences": the same table, the same query), then the real pick (NativeAdrenoSurfaceFencePickFence),
// the real job (gopcompose::Pipeline::swapJob) and the real fence wait (gopfence::wait, the copy thread's loop). The production method
// that calls the provider is run by test_gop_surface_fence.py. The model's durations are properties of its loads, not measurements.
#include "GopCompose.h"
#include "GopFence.h"
#include "../../PianoA830/adreno830/NativeAdrenoSurfaceFence.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

namespace {

constexpr uint64_t kMs = 1000000;
constexpr uint64_t kSurface = 0x40000000, kBackground = 0x50000000;

// One GPU ring: jobs retire in order, each taking its duration after the previous one retired (or after it was submitted, if later).
struct Ring {
    struct JobRec { uint32_t fence; uint64_t submitAt, retireAt; };
    std::vector<JobRec> jobs;
    uint32_t last = 0;
    uint64_t tail = 0;   // when the newest job retires
    uint32_t submit(uint64_t at, uint64_t duration)
    {
        const uint64_t start = tail > at ? tail : at;
        tail = start + duration;
        jobs.push_back({++last, at, tail});
        return last;
    }
    uint64_t retireTime(uint32_t fence) const { return jobs[fence - 1].retireAt; }
    uint32_t retiredAt(uint64_t at) const
    {
        uint32_t retired = 0;
        for (const auto &job : jobs)
            if (job.retireAt <= at) retired = job.fence;
        return retired;
    }
    uint32_t submittedAt(uint64_t at) const
    {
        uint32_t newest = 0;
        for (const auto &job : jobs)
            if (job.submitAt <= at) newest = job.fence;
        return newest;
    }
};

// What PianoA830's native_adreno_surface_fences does, over the model.
struct Provider {
    NativeAdrenoSurfaceFenceTable table{};
    bool enabled = true, ready = true;
    // The status the family's callPlatformFunction would return, and the reply.
    uint32_t answer(uint64_t firstPa, const Ring &ring, uint64_t at, NativeAdrenoSurfaceFenceReply *reply)
    {
        *reply = {};
        if (!enabled) return NativeAdrenoSurfaceFenceAnswerOff;
        if (!ready) return NativeAdrenoSurfaceFenceAnswerNotReady;
        reply->global = ring.submittedAt(at);
        reply->retired = ring.retiredAt(at);
        table.query(firstPa, reply->global, reply);
        return NativeAdrenoSurfaceFenceAnswerReply;
    }
};

struct Flip {
    gopcompose::Job job;
    NativeAdrenoSurfaceFencePick pick;
    uint64_t waitedNs = 0;      // the copy thread's wait for the job's fence
    bool unfinished = false;    // the hang guard ended the wait: the job is left undrawn
};

// program_hardware_gated's fence choice, then the copy thread's wait: `today` is the ring's newest fence at PROGRAM time.
Flip flip(Provider &provider, const Ring &ring, uint64_t at, uint64_t surfacePa, bool globalReadWorks, uint64_t guardNs)
{
    Flip out{};
    uint32_t fence = ring.submittedAt(at);
    bool fenced = globalReadWorks;
    NativeAdrenoSurfaceFenceReply reply{};
    const uint32_t answer = provider.answer(surfacePa, ring, at, &reply);
    out.pick = NativeAdrenoSurfaceFencePickFence(answer, reply, fenced, fence);
    gopcompose::Pipeline pipe;
    gopcompose::SwapLayers layers;
    static int surface;
    layers.mask = 1;
    layers.surface[0] = &surface;
    gopcompose::LayerChange change;
    out.job = pipe.swapJob(layers, out.pick.fenced, out.pick.fence, true, &change);
    if (!out.job.fenced) return out;
    uint64_t clock = at;
    const gopfence::Result result = gopfence::wait(
        out.job.fence, guardNs, false,
        [&](uint32_t *retired) { *retired = ring.retiredAt(clock); return true; },
        [&] { return clock - at; },
        [&](uint32_t ns) { clock += ns; });
    out.waitedNs = clock - at;
    out.unfinished = result.timedOut;
    return out;
}

int exclusion()
{
    // A background app's compute chain is still outstanding; the surface's own fence 901 retired already.
    Ring ring;
    ring.jobs.reserve(1100);
    for (uint32_t i = 0; i < 900; ++i) ring.submit(0, 1);                 // history, all retired by 1 ms
    const uint32_t own = ring.submit(2 * kMs, kMs);                         // 901: WindowServer's frame
    CHECK(own == 901);
    const uint32_t background = [&] { uint32_t f = 0; for (int i = 0; i < 99; ++i) f = ring.submit(3 * kMs, kMs); f = ring.submit(3 * kMs, 40 * kMs); return f; }();
    CHECK(background == 1001);
    const uint64_t at = 10 * kMs;   // the swap is programmed; the compute job is far from done
    CHECK(ring.retiredAt(at) >= own && ring.retiredAt(at) < ring.submittedAt(at));

    Provider on;
    const uint64_t pas[1] = {kSurface};
    on.table.record(pas, 1, true, own);
    const uint64_t bgPas[1] = {kBackground};
    for (uint32_t f = own + 1; f <= background; ++f) on.table.record(bgPas, 1, true, f);

    const Flip a = flip(on, ring, at, kSurface, true, 16 * kMs);
    CHECK(a.pick.kind == NativeAdrenoSurfaceFenceHit && a.pick.fence == own && a.job.fenced && a.job.fence == own);
    CHECK(a.pick.saved == background - own);
    CHECK(a.waitedNs == 0 && !a.unfinished);   // the flip proceeds at once

    // The same load with the switch off: today's rule. The job waits for the newest fence and, past the guard, is left undrawn.
    Provider off = on;
    off.enabled = false;
    const Flip b = flip(off, ring, at, kSurface, true, 16 * kMs);
    CHECK(b.pick.kind == NativeAdrenoSurfaceFenceKept && b.job.fence == ring.submittedAt(at) && b.job.fence == background);
    CHECK(b.unfinished && b.waitedNs >= 16 * kMs);
    // ... and the ticks retry until the app's fence retires: a longer guard sees the same fence retire at the compute job's end.
    const Flip c = flip(off, ring, at, kSurface, true, 1000 * kMs);
    CHECK(!c.unfinished && at + c.waitedNs >= ring.retireTime(background));

    // Matched = 0 (a surface the GPU never saw written): exactly today's choice.
    Provider cold = on;
    const Flip d = flip(cold, ring, at, 0x60000000, true, 1000 * kMs);
    CHECK(d.pick.kind == NativeAdrenoSurfaceFenceMiss && d.job.fence == background && d.pick.fenced && d.pick.saved == 0);

    // The provider NotReady: today's path, fenced or not as the global read said.
    Provider notReady = on;
    notReady.ready = false;
    const Flip e = flip(notReady, ring, at, kSurface, true, 1000 * kMs);
    CHECK(e.pick.kind == NativeAdrenoSurfaceFenceKept && e.job.fence == background && e.job.fenced);
    const Flip f = flip(notReady, ring, at, kSurface, false, 1000 * kMs);
    CHECK(!f.job.fenced && f.waitedNs == 0);
    // The global read failing keeps the no-fence path even when the provider would match.
    const Flip g = flip(on, ring, at, kSurface, false, 1000 * kMs);
    CHECK(g.pick.kind == NativeAdrenoSurfaceFenceKept && !g.job.fenced);

    // An unmanifested submit behind the surface (a client that declared no writes): the target is raised to it, so the wait is exactly today's.
    Provider unmanifested = on;
    unmanifested.table.record(nullptr, 0, false, background);
    const Flip h = flip(unmanifested, ring, at, kSurface, true, 1000 * kMs);
    CHECK(h.pick.kind == NativeAdrenoSurfaceFenceHit && h.job.fence == background && h.pick.saved == 0);
    CHECK(at + h.waitedNs >= ring.retireTime(background));
    return 0;
}

int bitForBit()
{
    // Everything but a matched reply leaves the choice exactly as it was, for any fence value; a matched one takes the target.
    uint64_t state = 0x9E3779B97F4A7C15ull;
    const auto next = [&] { state = state * 6364136223846793005ull + 1442695040888963407ull; return uint32_t(state >> 32); };
    unsigned hits = 0;
    for (unsigned i = 0; i < 200000; ++i) {
        NativeAdrenoSurfaceFenceReply reply{};
        reply.global = next();
        reply.target = (next() & 3) ? next() % 4096 + reply.global - 2048 : 0;
        reply.matched = next() & 1;
        const bool fenced = next() & 1;
        const uint32_t fence = next() % 4096 + reply.global - 2048;
        const uint32_t answer = next() % 4;
        const auto pick = NativeAdrenoSurfaceFencePickFence(answer, reply, fenced, fence);
        const bool takes = answer == NativeAdrenoSurfaceFenceAnswerReply && fenced && reply.matched && reply.target;
        if (takes) {
            ++hits;
            CHECK(pick.fenced && pick.fence == reply.target && pick.kind == NativeAdrenoSurfaceFenceHit);
            CHECK(pick.saved == (int32_t(fence - reply.target) > 0 ? fence - reply.target : 0));
        } else {
            CHECK(pick.fenced == fenced && pick.fence == fence && pick.saved == 0);
            CHECK(pick.kind == (answer == NativeAdrenoSurfaceFenceAnswerReply && fenced ? NativeAdrenoSurfaceFenceMiss : NativeAdrenoSurfaceFenceKept));
        }
    }
    CHECK(hits > 5000);
    return 0;
}

int drag()
{
    // 120 Hz for two seconds: WindowServer renders a 2 ms frame for every flip while a background app keeps submitting 6 ms compute jobs
    // a third of the time behind it (it is mid-submission when the swap is programmed). Each flip is programmed 0.5 ms after its frame was
    // submitted, once more background work has been queued. The model's rates are its own.
    const uint64_t period = 1000 * kMs / 120;
    struct Arm { uint64_t waits = 0, total = 0, over = 0, max = 0; unsigned flips = 0; };
    Arm arm[2];
    for (int onArm = 0; onArm < 2; ++onArm) {
        Ring ring;
        Provider provider;
        provider.enabled = onArm;
        unsigned rng = 12345;
        for (unsigned frame = 0; frame < 240; ++frame) {
            const uint64_t t = frame * period;
            const uint64_t pa[1] = {kSurface + 4096ull * (frame % 3)};   // three buffers
            const uint32_t own = ring.submit(t, 2 * kMs);
            provider.table.record(pa, 1, true, own);
            rng = rng * 1103515245u + 12345u;
            if ((rng >> 16) % 3 == 0) {   // the background client's job queued behind it, manifested for its own pages
                const uint64_t bg[1] = {kBackground};
                provider.table.record(bg, 1, true, ring.submit(t + 200000, 6 * kMs));
            }
            const Flip f = flip(provider, ring, t + 500000, pa[0], true, 1000 * kMs);
            Arm &a = arm[onArm];
            ++a.flips;
            a.total += f.waitedNs;
            if (f.waitedNs) ++a.waits;
            if (f.waitedNs > 2 * kMs) ++a.over;
            if (f.waitedNs > a.max) a.max = f.waitedNs;
            // The frame the flip shows has retired by the time the copy thread draws: the exclusion costs no correctness.
            CHECK(ring.retiredAt(t + 500000 + f.waitedNs) >= own);
        }
    }
    std::printf("  drag model, per flip: off mean %llu us max %llu us (%llu of %u over 2 ms); on mean %llu us max %llu us (%llu over 2 ms)\n",
                (unsigned long long)(arm[0].total / arm[0].flips / 1000), (unsigned long long)(arm[0].max / 1000),
                (unsigned long long)arm[0].over, arm[0].flips, (unsigned long long)(arm[1].total / arm[1].flips / 1000),
                (unsigned long long)(arm[1].max / 1000), (unsigned long long)arm[1].over);
    CHECK(arm[1].total < arm[0].total);
    CHECK(arm[1].over <= arm[0].over);
    CHECK(arm[1].max <= arm[0].max);
    return 0;
}

}  // namespace

int main()
{
    if (exclusion() || bitForBit() || drag()) return 1;
    std::puts("GOP surface fence: exclusion (proceeds at once on the surface's own retired fence while the app's newest is outstanding; switch off, "
              "unknown page, NotReady, no global read and unmanifested all keep today's wait), 200000 bit-for-bit pick cases, 120 Hz drag model");
    return 0;
}
