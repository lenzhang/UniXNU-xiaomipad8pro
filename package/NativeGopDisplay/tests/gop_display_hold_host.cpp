// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_display_hold_host.cpp -o /tmp/gop_display_hold_host && /tmp/gop_display_hold_host
//
// GopDisplayHold.h: the hold table's rules, and a model of WindowServer's frame loop on pad2 (S36p30 drag profile, 2026-12-14: the
// frame thread ~22 ms of CoreAnimation work, the encode thread ~16 ms of lowering per frame of which ~6 ms overlaps the frame's own
// recording, a 120 Hz tick) with and without holds. The model checks the invariant the hold must keep -- no swap is programmed before
// the frame's command buffer was scheduled -- and what the overlap changes. Its rates are properties of the model, not measurements.
#include "GopDisplayHold.h"

#include <cassert>
#include <cstdio>

using namespace gophold;

static int ownerA, ownerB;

static void testContinuousSubmissionAwakeGuard()
{
    Table table;
    constexpr uint64_t guard = 1000;
    assert(table.take(&ownerA, {10100, 100}));
    assert(table.check(10099, {20150, 150}, guard) == Verdict::go);
    assert(table.check(10100, {20150, 150}, guard) == Verdict::wait);
    assert(table.check(10100, {21100, 1100}, guard) == Verdict::expired);
    assert(table.stats.expired == 1);
}

static void testTable()
{
    Table t;
    const uint64_t guard = 1000;
    assert(t.check(0, 10, guard) == Verdict::go);   // nothing held
    const uint64_t a = t.take(&ownerA, 100);
    assert(a && t.outstanding() == 1);
    // A swap submitted after the hold waits; one submitted before it (the previous frame's) does not.
    assert(t.check(150, 160, guard) == Verdict::wait);
    assert(t.check(100, 160, guard) == Verdict::wait);   // taken at the submission's own time counts
    assert(t.check(99, 160, guard) == Verdict::go);
    // Unknown submission time: every outstanding hold counts.
    assert(t.check(0, 160, guard) == Verdict::wait);
    // A submission time from the future (clock skew) is taken as now.
    assert(t.check(500, 160, guard) == Verdict::wait);
    // Another owner cannot end it; the owner can, once.
    assert(!t.end(&ownerB, a) && t.stats.strays == 1);
    assert(t.end(&ownerA, a) && !t.end(&ownerA, a) && t.stats.strays == 2);
    assert(t.check(150, 160, guard) == Verdict::go && t.outstanding() == 0);
    assert(!t.end(&ownerA, 0));   // 0 is never a ticket

    // Tickets are unique and never 0; a full table refuses, and frees a slot on end.
    uint64_t tickets[kSlots];
    for (unsigned i = 0; i < kSlots; ++i) {
        tickets[i] = t.take(&ownerA, 200 + i);
        assert(tickets[i] && (i == 0 || tickets[i] > tickets[i - 1]));
    }
    assert(!t.take(&ownerA, 300) && t.stats.refused == 1);
    assert(!t.take(nullptr, 300) && t.stats.refused == 2);
    assert(t.end(&ownerA, tickets[3]) && t.take(&ownerB, 301));
    // drop ends one owner's holds only.
    assert(t.drop(&ownerA) == kSlots - 1 && t.outstanding() == 1 && t.stats.dropped == kSlots - 1);
    assert(t.drop(&ownerB) == 1 && t.outstanding() == 0);

    // The hang guard: a hold at least guard old expires once (reported once) and stops being waited on; a younger one still waits.
    Table g;
    const uint64_t old = g.take(&ownerA, 0);
    const uint64_t young = g.take(&ownerA, 900);
    assert(old && young);
    assert(g.check(950, 1000, guard) == Verdict::wait && g.stats.expired == 1 && g.stale() == 1);
    assert(g.check(950, 1001, guard) == Verdict::wait && g.stats.expired == 1);   // reported once
    // The younger hold ends on time: the owner's FIFO moved past the stale frame. The stale hold is cleared, the swaps between
    // the two takes (the stale frame's) stay dropped, a swap after the younger take is covered by its end.
    assert(g.end(&ownerA, young) && g.stats.cleared == 1 && g.outstanding() == 0 && !g.end(&ownerA, old));
    assert(g.check(500, 1100, guard) == Verdict::expired);   // the stale frame's swap, checked late
    assert(g.check(950, 1100, guard) == Verdict::go);
    // A lone hold that expires: its swap is dropped, not programmed on an earlier fence, also when checked again (the
    // ticket observer and the queue head both check), until the hold's late end.
    Table l;
    const uint64_t lone = l.take(&ownerA, 2000);
    assert(lone && l.check(2500, 3000, guard) == Verdict::expired && l.stats.expired == 1 && l.stale() == 1);
    assert(l.check(2500, 3001, guard) == Verdict::expired && l.check(0, 3001, guard) == Verdict::expired);
    assert(l.check(1999, 3001, guard) == Verdict::go);   // submitted before the hold: an earlier frame's swap
    assert(l.end(&ownerA, lone) && l.stats.late == 1 && l.outstanding() == 0);
    assert(l.check(2500, 3002, guard) == Verdict::go);   // the late end put the frame on the ring: the newest fence covers it
}

// SOL review of S85A (12-21) P1: a frame whose lowering or submission fails after commitAndWaitUntilSubmitted returned ends its hold
// as failed (kFailedEnd). The swaps it covers are dropped - never programmed on an earlier fence - up to the owner's next hold; later
// frames program; the hold ends exactly once.
static void testFailedHoldDropsCoveredSwaps()
{
    const uint64_t guard = 1000;
    Table t;
    const uint64_t f = t.take(&ownerA, 100);   // frame F: hold, then its swap S
    const uint64_t g = t.take(&ownerA, 150);   // frame G (later): its own hold, its swap Sg
    assert(f && g && t.check(101, 120, guard) == Verdict::wait && t.check(151, 160, guard) == Verdict::wait);
    assert(t.finish(&ownerA, f | kFailedEnd, 200) && t.stats.failed == 1 && t.stats.ended == 0 && t.outstanding() == 1);
    assert(t.check(101, 201, guard) == Verdict::expired);   // S dropped: no fence covers F's missing writes
    assert(t.check(151, 201, guard) == Verdict::wait);      // Sg still waits for G's own hold
    assert(!t.finish(&ownerA, f | kFailedEnd, 202) && !t.finish(&ownerA, f, 202) && t.stats.strays == 2);   // exactly once
    assert(t.finish(&ownerA, g, 210) && t.check(151, 211, guard) == Verdict::go && t.check(101, 211, guard) == Verdict::expired);
    t.finishFailure();

    // Without a later hold the window ends at the failure: a swap submitted afterwards programs.
    const uint64_t h = t.take(&ownerA, 300);
    assert(h && t.finish(&ownerA, h | kFailedEnd, 400) && t.outstanding() == 0);
    assert(t.check(301, 401, guard) == Verdict::expired && t.check(402, 403, guard) == Verdict::go);
    // A valid swap queued between failures is not dropped.
    assert(t.check(250, 404, guard) == Verdict::go);
    // Another owner's swap inside a window is that owner's own frame only if it holds one; an unheld swap in the window drops
    // (conservative: the window is the failed frame's submission interval).
    assert(t.check(350, 405, guard) == Verdict::expired);
    // A display may stay off past eight guards. Its failed swap remains covered until the sweep.
    assert(t.check(301, 401 + 8 * guard, guard) == Verdict::expired);
    t.finishFailure();

    // A failed end also resolves the owner's earlier stale (expired) hold, as an end does.
    Table u;
    const uint64_t old = u.take(&ownerA, 0);
    const uint64_t frame = u.take(&ownerA, 1500);
    assert(old && frame && u.check(10, 1600, guard) == Verdict::expired && u.stale() == 1);
    assert(u.finish(&ownerA, frame | kFailedEnd, 1700) && u.stats.cleared == 1 && u.outstanding() == 0);
    assert(u.check(10, 1701, guard) == Verdict::expired && u.check(1600, 1701, guard) == Verdict::expired &&
           u.check(1702, 1703, guard) == Verdict::go);
    puts("GopDisplayHold: a failed hold drops the swaps it covers once; later frames program");
}

static void testQueuedFailureSurvivesPressure()
{
    constexpr uint64_t guard = 1000;
    Table holds;
    struct Swap { uint64_t submittedAt; unsigned completions = 0; } queued[] = {{110}, {150}, {510}};
    for (uint64_t from = 100; from <= 500; from += 100) {
        const auto ticket = holds.take(&ownerA, from);
        assert(ticket && holds.finish(&ownerA, ticket | kFailedEnd, from + 20));
        const auto failure = holds.failure();
        for (auto &swap : queued)
            if (failure.covers(swap.submittedAt)) {
                assert(holds.check(swap.submittedAt, 10000, guard) == Verdict::expired);
                ++swap.completions;
            }
        holds.finishFailure();
    }
    assert(queued[0].completions == 1 && queued[1].completions == 0 && queued[2].completions == 1);

    const auto earlier = holds.take(&ownerA, 10001);
    const auto later = holds.take(&ownerA, 10004);
    assert(earlier && later && holds.end(&ownerA, later));
    assert(holds.finish(&ownerA, earlier | kFailedEnd, 10006));
    assert(holds.failure().covers(10003) && !holds.failure().covers(10004) && !holds.failure().covers(10005));
    holds.finishFailure();
}

// SOL review (12-21) P1: the worker stalls > guard in an earlier no-copy deallocator; WindowServer commits frame F (hold taken),
// submits its swap S; the hold expires before F's command buffer reached the ring. Before: S went to prepareProgrammed and sampled an
// earlier fence (stale or partial scanout). Now: whichever path sees the expiry first (observeTickets or the queue head), S is
// dropped; frames after the stall program normally.
static void testExpiredHoldDropsCoveredSwaps()
{
    const uint64_t guard = 1000;
    // (a) observeTickets sees the expiry first (it checks every queued swap), then the queue head checks the same swap.
    Table t;
    const uint64_t f = t.take(&ownerA, 100);   // frame F committed
    const uint64_t s = 101;                     // its swap submitted
    assert(f && t.check(s, 500, guard) == Verdict::wait);    // tick: held
    assert(t.check(s, 1200, guard) == Verdict::expired);     // observeTickets at 1200: expired, no ticket
    assert(t.check(s, 1201, guard) == Verdict::expired);     // swap_begin_gated head check: dropped, never programmed
    // (b) Frames after the stall: G takes a hold after F's (stale) one, its swap waits on its own hold and programs at its end.
    const uint64_t g = t.take(&ownerA, 1300);
    assert(g && t.check(1301, 1302, guard) == Verdict::wait);
    assert(t.end(&ownerA, g) && t.stats.cleared == 1 && t.stale() == 0);
    assert(t.check(1301, 1400, guard) == Verdict::go);
    assert(t.check(s, 1400, guard) == Verdict::expired);     // F's swap stays dropped if it were checked again
    // F's late end after it was cleared is a stray.
    assert(!t.end(&ownerA, f) && t.stats.strays == 1);

    // (c) A later frame's hold ended before F's expired (F parked, the FIFO moved on): F's swap is dropped at once, the later
    // frame's swap programs.
    Table u;
    const uint64_t f2 = u.take(&ownerA, 100);
    const uint64_t g2 = u.take(&ownerA, 200);
    assert(f2 && g2 && u.end(&ownerA, g2));
    assert(u.check(150, 1200, guard) == Verdict::expired && u.stats.cleared == 1 && u.stale() == 0);
    assert(u.check(250, 1200, guard) == Verdict::go);
    assert(u.check(0, 1200, guard) == Verdict::go);

    // (d) Another owner's stale hold does not drop this owner's later frames once it is cleared by... nothing: its swaps (after its
    // take) are dropped until its late end or drop; a process exit drops it.
    Table v;
    const uint64_t x = v.take(&ownerB, 100);
    assert(x && v.check(101, 1200, guard) == Verdict::expired);
    assert(v.drop(&ownerB) == 1 && v.check(101, 1201, guard) == Verdict::go);

    // (e) Stale holds keep their slots (a full table refuses, and the frontend falls back to its synchronous wait).
    Table w;
    for (unsigned i = 0; i < kSlots; ++i)
        assert(w.take(&ownerA, i));
    assert(w.check(kSlots, 5000, guard) == Verdict::expired && w.stale() == kSlots && !w.take(&ownerA, 5000));
    // (f) A leaked ticket on a full table: no hold can be taken and ended, so nothing resolves the stale ones. After kAbandonGuards
    // guards they are abandoned: the swaps submitted while they were out stay dropped, later ones program; slots are free again.
    const uint64_t abandonAt = (kSlots - 1) + kAbandonGuards * guard;   // the newest stale hold (taken at kSlots - 1) goes last
    assert(w.check(kSlots, abandonAt - 1, guard) == Verdict::expired);
    assert(w.check(kSlots, abandonAt, guard) == Verdict::expired && w.stats.abandoned == kSlots && w.outstanding() == 0);
    assert(w.check(abandonAt - 1, abandonAt + 1, guard) == Verdict::expired);   // submitted while they were out
    assert(w.check(abandonAt + 1, abandonAt + 2, guard) == Verdict::go);        // submitted after: programs
    assert(w.take(&ownerA, abandonAt + 3));
    puts("GopDisplayHold: an expired hold drops the swaps it covers (no stale fence), later frames program");
}

// The frame loop. Times in microseconds. Main: a frame starts on a 120 Hz tick, records for kMain us (CA work; draws reach the encode
// thread during the last kRecord us), commits, then (without holds) waits until the encode thread lowered the frame and the scheduler
// submitted it, then submits the swap. With holds main submits the swap at once and the next frame's commit waits for this frame's
// scheduling (the frontend's deferred wait). The display programs a swap once no hold taken before it is outstanding.
struct Model {
    static constexpr uint64_t kTick = 8333, kMain = 22000, kRecord = 6000, kEncode = 16000, kSchedule = 500;
    uint64_t frames = 0, unscheduledPrograms = 0, lastStart = 0, total = 0;

    void run(bool holds, uint64_t until)
    {
        Table table;
        const uint64_t guard = 1000000;
        uint64_t mainFree = 0, encodeFree = 0, prevScheduled = 0;
        for (;;) {
            const uint64_t start = (mainFree + kTick - 1) / kTick * kTick;   // the next tick
            if (start > until)
                break;
            const uint64_t recordStart = start + kMain - kRecord, commit = start + kMain;
            const uint64_t lowered = (encodeFree > recordStart ? encodeFree : recordStart) + kEncode;
            encodeFree = lowered;
            const uint64_t scheduled = lowered + kSchedule;
            uint64_t swapAt, programmed;
            if (holds) {
                const uint64_t ticket = table.take(&ownerA, commit);   // before the commit
                assert(ticket);
                swapAt = prevScheduled > commit ? prevScheduled : commit;   // the deferred wait: the previous frame's scheduling
                if (scheduled <= swapAt) {   // scheduled already: the hold ended before the swap came
                    assert(table.end(&ownerA, ticket));
                    assert(table.check(swapAt, swapAt, guard) == Verdict::go);
                    programmed = swapAt;
                } else {   // the swap waits in the queue until the scheduler ends the hold
                    assert(table.check(swapAt, swapAt, guard) == Verdict::wait);
                    assert(table.end(&ownerA, ticket));
                    assert(table.check(swapAt, scheduled, guard) == Verdict::go);
                    programmed = scheduled;
                }
            } else {
                swapAt = programmed = scheduled;   // commitAndWaitUntilSubmitted waited for the scheduling
            }
            mainFree = swapAt;
            if (programmed < scheduled)
                ++unscheduledPrograms;
            prevScheduled = scheduled;
            if (frames)
                total += start - lastStart;
            lastStart = start;
            ++frames;
        }
    }
    double fps() const { return frames > 1 ? 1e6 * double(frames - 1) / double(total) : 0; }
};

static void testModel()
{
    Model serial, held;
    serial.run(false, 6000000);
    held.run(true, 6000000);
    // Neither programs a swap before its frame was scheduled.
    assert(serial.unscheduledPrograms == 0 && held.unscheduledPrograms == 0);
    // Serial: 22 ms of CA work plus a ~10.5 ms lowering tail -> 4 ticks (33.3 ms, 30 fps). Held: the tail overlaps the next frame's
    // CA work -> 3 ticks (25 ms, 40 fps).
    std::printf("model: serial %.1f fps, held %.1f fps\n", serial.fps(), held.fps());
    assert(serial.fps() > 29.5 && serial.fps() < 30.5);
    assert(held.fps() > 39.5 && held.fps() < 40.5);
}

int main()
{
    testTable();
    testContinuousSubmissionAwakeGuard();
    testExpiredHoldDropsCoveredSwaps();
    testFailedHoldDropsCoveredSwaps();
    testQueuedFailureSurvivesPressure();
    testModel();
    std::printf("GopDisplayHold: table and frame-loop model OK\n");
    return 0;
}
