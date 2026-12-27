// SPDX-License-Identifier: GPL-2.0-or-later
// Drive the same one-slot merge and admission rules used by the worker.
#include "GopCompose.h"
#include "GopSwapAccounting.h"
#include <cassert>
#include <cstdio>

struct Replay {
    gopcompose::Pipeline pipe;
    gopcompose::Slot slot;
    gopcompose::Busy busy;
    gopaccount::Accounting a;
    int base = 0, glyph = 0, request = 0;
    unsigned submitted = 0, programmed = 0;

    void verify()
    {
        a.queue.verify(&request);
        assert(a.accounted() == ++submitted);
    }
    void offer(unsigned mask, bool stale = false)
    {
        verify();
        gopcompose::SwapLayers layers{};
        layers.mask = stale ? 0 : mask;
        layers.surface[0] = &base;
        layers.surface[1] = &glyph;
        layers.x1 = submitted;
        gopcompose::LayerChange change;
        auto job = pipe.swapJob(layers, false, 0, true, &change);
        programmed += change.base;
        job.cursorPositionOnly = mask == 2 && !change.taken[1];
        auto admission = gopcompose::admitSwap(slot, busy, job, change, gopcompose::kDeferAlways);
        a.cursorOnly = mask == 2;
        a.admit(&request, change, admission.hadJob, false);
        assert(a.accounted() == submitted);
    }
    void begin()
    {
        gopcompose::Job job;
        assert(gopcompose::takeJob(slot, busy, &job));
        a.work.begin();
        assert(a.accounted() == submitted);
    }
    void fence(bool stale = false)
    {
        verify();
        a.work.move(a.queue.take(&request), stale);
        assert(a.accounted() == submitted);
    }
    void end(bool shown = true)
    {
        uint64_t done = 0;
        gopcompose::finishJob(busy, &done, 0);
        a.work.finish(shown);
        assert(a.accounted() == submitted);
    }
};

int main()
{
    Replay r;
    auto &a = r.a;
    const auto &d = a.work.done;
    r.offer(3); r.begin(); r.end();                // base with its own cursor
    r.offer(2); r.offer(2); r.begin(); r.end();    // one superseded, one shown
    r.offer(2); r.offer(1); r.begin(); r.end();    // one combined flush
    r.offer(2, true);                             // stripped stale position
    r.offer(1); r.begin();
    r.fence(); r.fence(); r.fence(true);
    a.work.takeMove();
    a.work.cursorPresented();                     // independent before base
    r.fence(); a.work.takeMove(); r.end();         // latest carried by base
    assert(d.base == 3 && d.cursor == 2 && d.folded == 6);
    assert(!a.pending() && a.accounted() == 11 && !a.queue.family.total());
    std::printf("cursor: legacy submitted - shown = %u, shows = %llu, folds = %llu, loss = 0\n",
                r.submitted - r.programmed, (unsigned long long)d.cursor, (unsigned long long)d.folded);

    r.offer(1); r.offer(1); r.begin();
    assert(d.replaced == 1 && a.pending() == 1);
    r.end(false);                                 // no observed draw
    r.offer(0);
    r.offer(2); r.offer(3); r.begin(); r.end();    // explicit overlay replaces move
    r.offer(1); r.begin(); r.fence(); a.work.invalidateMove();
    r.offer(2); a.work.discardWaiting(); a.work.discardDrawing();
    assert(d.undrawn == 1 && d.other == 1 && d.discarded == 3 && d.folded == 7);
    assert(!a.pending() && a.accounted() == r.submitted);

    Replay loss;
    loss.offer(1); loss.begin(); loss.end();
    loss.verify(); loss.a.queue.local(&loss.request);
    loss.verify(); loss.a.queue.aborted(&loss.request, 6, nullptr);
    assert(loss.a.accounted() == 3 && loss.a.work.done.base == 1 &&
           loss.a.queue.family.expiry == 1 && loss.a.queue.driver == 1);
    assert(a.accounted() == r.submitted); // independent heads
    // DP has already programmed the base when the generation check fails.
    // Only the gate may assign that deferred outcome.
    int baseToken = 0;
    gopaccount::Accounting dp;
    gopcompose::LayerChange change;
    change.base = true;
    dp.queue.verify(&baseToken);
    dp.admit(&baseToken, change, true, true);
    dp.work.begin();
    dp.work.finish(true);
    assert(dp.pending() == 1 && !dp.work.done.base);
    dp.queue.local(&baseToken);
    dp.queue.drop(&baseToken);
    dp.queue.verify(&baseToken);
    dp.admit(&baseToken, change, true, true);
    dp.queue.confirmed(&baseToken);
    dp.queue.clear(&baseToken);
    assert(dp.accounted() == 2 && dp.queue.driver == 1 && dp.queue.dpBase == 1);
    gopaccount::Work off;
    off.admit(true, true, false, false, true);
    off.admit(true, false, false, false, true, true);
    off.begin();
    off.finish(true);
    assert(!off.done.base && off.done.other == 1 && off.done.replaced == 1);
    std::printf("mixed: %u requests reconciled, independent loss: 1 base + 2 drops\n", r.submitted);
}
