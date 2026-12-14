// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_display_hold_retire_host.cpp -o /tmp/gop_display_hold_retire_host && /tmp/gop_display_hold_retire_host
//
// The display hold and swap retirement together (private ANALYSIS-display-hold-fix-1214): a model of WindowServer running ahead of
// the panel with display holds (GopDisplayHold.h, the real table), the family's queue as clean_queue_gated orders it (Apple's
// dropObsoleteSwaps_gated, then holdDefers), the flip-mode latch at each VBlank, and the real SwapChainTimeline answering swap_wait.
//
// The client is CoreAnimation as IOMFB's contract lets it be: three surfaces; a surface is reused once the client knows the swap that
// replaced it on the screen is done (a swap_wait that succeeded for a later swap); a reused surface is drawn damage-only (the rows
// changed since that surface's own last frame, buffer age), a new one whole. A draw first clears its rows (a cleared tile, black) and
// fills them later, so a draw into a surface the panel is scanning shows black rows at the next VBlank.
//
// Invariants: no surface is drawn while the panel scans it (a swap is never retired as shown before it or a later swap was shown);
// every VBlank shows one whole frame, the static menu-bar row included; a held swap the family dropped is waited for until the
// superseding swap latched. The cases run held swaps followed by partial-damage swaps, with and without the client running ahead.
#include "GopDisplayHold.h"
#include "SwapChainTimeline.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <utility>
#include <vector>

#define CHECK(cond)                                                                                    \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
            std::abort();                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace gopswap;

constexpr int kRows = 6;                 // row 0: the menu bar (static after the first frame), rows 1..5: a window being dragged
constexpr uint32_t kMenuBar = 0x4d4d4du;
constexpr int kSurfaces = 3;

struct Scene {
    std::vector<std::array<uint32_t, kRows>> frames;   // frames[k]: what frame k shows
    static int damagedRow(int k) { return 1 + k % (kRows - 1); }
    void build(int count)
    {
        frames.resize(count + 1);
        frames[0].fill(0);
        for (int k = 1; k <= count; ++k) {
            frames[k] = frames[k - 1];
            if (k == 1) {
                frames[k][0] = kMenuBar;
                for (int r = 1; r < kRows; ++r)
                    frames[k][r] = 0x100u + r;
            } else {
                frames[k][damagedRow(k)] = 0x1000u + k;   // partial damage: one window row per frame
            }
        }
    }
    bool changed(int row, int from, int to) const   // row changed in frames from+1..to
    {
        for (int k = from + 1; k <= to; ++k)
            if (k == 1 || damagedRow(k) == row)
                return true;
        return false;
    }
};

struct Surface {
    std::array<uint32_t, kRows> rows{};   // 0: black (a new pool surface is zero-filled)
    int frame = 0;                        // the frame last drawn whole into it (0: none)
    bool drawing = false;
};

struct Swap {
    uint32_t id;
    int surface;
    int frame;
    uint64_t submittedAt;
};

struct Model {
    // Configuration.
    int frames = 40, aheadPerTick = 3, holdTicks = 1;
    // Shared.
    Scene scene;
    Surface surfaces[kSurfaces];
    uint64_t now = 1;   // model time: 4 steps per tick
    // Family + panel.
    SwapChainTimeline tl;
    gophold::Table holds;
    std::deque<Swap> queue;
    bool hasProgrammed = false;
    Swap programmed{};
    int scanned = -1;
    uint32_t lastCompleted = 0;
    uint32_t nextID = 1;
    uint64_t droppedHeld = 0, droppedAny = 0;
    std::vector<uint32_t> droppedIDs;
    // Client.
    struct PendingHold { uint64_t ticket; uint64_t endTick; };
    std::vector<PendingHold> pendingHolds;
    std::deque<Swap> pending;   // submitted, not known retired
    int front = -1;
    int nextFrame = 1;
    struct Draw { int surface; int frame; std::vector<int> rows; };
    std::vector<Draw> inFlightDraws;
    // Results.
    uint64_t latches = 0, waitsAnsweredEarly = 0, scannedWrites = 0, tornVblanks = 0, blackMenuBar = 0, busyPolls = 0;
    const void *owner = this;

    bool queueActive() const { return hasProgrammed || !queue.empty(); }

    void abortSwap(const Swap &swap, bool held)
    {
        droppedAny++;
        droppedHeld += held;
        droppedIDs.push_back(swap.id);
        tl.onAbortSwap(swap.id);   // NativeGopDisplay::abort_swap_gated -> swapChanged_gated
    }

    // NativeGopDisplay::swap_begin_gated: clean_queue_gated (dropObsoleteSwaps_gated first), then holdDefers, then program.
    void kick()
    {
        if (hasProgrammed || queue.empty())
            return;
        while (queue.size() > 1) {
            const Swap old = queue.front();
            queue.pop_front();
            abortSwap(old, holds.check(old.submittedAt, now, 1u << 30) == gophold::Verdict::wait);
        }
        if (holds.check(queue.front().submittedAt, now, 1u << 30) == gophold::Verdict::wait)
            return;   // held: programmed once its hold ends
        programmed = queue.front();
        queue.pop_front();
        hasProgrammed = true;
    }

    void vblank(int tick)
    {
        // What the panel shows during the tick that ends here: one whole frame, the menu bar row lit.
        if (scanned >= 0) {
            const Surface &s = surfaces[scanned];
            if (s.rows != scene.frames[s.frame])
                tornVblanks++;
            if (s.rows[0] != kMenuBar)
                blackMenuBar++;
        }
        if (hasProgrammed) {   // flip mode: the programmed swap latches at the edge and completes there
            scanned = programmed.surface;
            lastCompleted = programmed.id;
            hasProgrammed = false;
            latches++;
            tl.noteComplete(programmed.id, uint64_t(tick) * 8333333u);
        }
        tl.noteVblank(uint64_t(tick), uint64_t(tick) * 8333333u);
        now++;
        kick();
    }

    void endHolds(int tick)
    {
        for (auto it = pendingHolds.begin(); it != pendingHolds.end();) {
            if (int(it->endTick) <= tick) {
                CHECK(holds.end(owner, it->ticket));
                it = pendingHolds.erase(it);
                kick();   // the hold's kick
            } else {
                ++it;
            }
        }
        now++;
    }

    // The GPU finishes the draws the client started last tick.
    void finishDraws()
    {
        for (const Draw &d : inFlightDraws) {
            Surface &s = surfaces[d.surface];
            for (int r : d.rows)
                s.rows[r] = scene.frames[d.frame][r];
            s.frame = d.frame;
            s.drawing = false;
        }
        inFlightDraws.clear();
        now++;
    }

    bool clientKnowsFree(int surface) const
    {
        if (surface == front)
            return false;
        for (const Swap &s : pending)
            if (s.surface == surface)
                return false;
        return !surfaces[surface].drawing;
    }

    // swap_wait(id, non-blocking | completed) as SkyLight polls it before it reuses a surface.
    bool pollRetired()
    {
        if (pending.empty())
            return false;
        const uint32_t id = pending.front().id;
        tl.syncCompleted(lastCompleted);
        const auto d = tl.evaluate(id, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, queueActive());
        if (d.verdict != WaitVerdict::CompleteNow) {
            busyPolls++;
            return false;
        }
        // Success means: this swap or a later one was shown. A dropped swap answered before any later swap latched is the bug.
        if (!(lastCompleted && seqAtLeast(lastCompleted, id)) && queueActive())
            waitsAnsweredEarly++;
        while (!pending.empty() && seqAtLeast(id, pending.front().id)) {
            front = pending.front().surface;   // the newest retired swap's surface may be on the screen: keep it
            pending.pop_front();
        }
        return true;
    }

    void client(int tick)
    {
        for (int n = 0; n < aheadPerTick && nextFrame <= frames; ++n) {
            int surface = -1;
            for (;;) {
                for (int s = 0; s < kSurfaces && surface < 0; ++s)
                    if (clientKnowsFree(s))
                        surface = s;
                if (surface >= 0 || !pollRetired())
                    break;
            }
            if (surface < 0)
                return;   // nothing free yet: the next tick
            const int k = nextFrame++;
            Surface &s = surfaces[surface];
            Draw draw{surface, k, {}};
            for (int r = 0; r < kRows; ++r)
                if (!s.frame || scene.changed(r, s.frame, k))
                    draw.rows.push_back(r);
            if (surface == scanned)
                scannedWrites++;
            for (int r : draw.rows)
                s.rows[r] = 0;   // the draw's cleared tiles, filled when the GPU finishes
            s.drawing = true;
            inFlightDraws.push_back(draw);
            // commitAndWaitUntilSubmitted with a hold: the hold, then the swap, returns at once.
            const uint64_t ticket = holdTicks ? holds.take(owner, now) : 0;
            if (holdTicks)
                CHECK(ticket);
            now++;
            if (ticket)
                pendingHolds.push_back({ticket, uint64_t(tick + holdTicks)});
            const Swap swap{nextID++, surface, k, now};
            tl.noteSubmit(swap.id);
            pending.push_back(swap);
            queue.push_back(swap);
            now++;
            kick();
        }
    }

    void run()
    {
        scene.build(frames);
        for (int tick = 1; tick < frames * 4 + 20; ++tick) {
            vblank(tick);
            finishDraws();
            endHolds(tick);
            client(tick);
        }
        // Drain: no more frames, the holds end, the panel latches the last swap.
        for (int tick = frames * 4 + 20; tick < frames * 4 + 30; ++tick) {
            vblank(tick);
            finishDraws();
            endHolds(tick);
            while (pollRetired()) {
            }
        }
        // The last frame is the one on the screen, whole (the full previous content plus the last partial damage).
        CHECK(scanned >= 0);
        CHECK(surfaces[scanned].frame == frames);
        CHECK(surfaces[scanned].rows == scene.frames[frames]);
        CHECK(pending.empty() && queue.empty() && !hasProgrammed && pendingHolds.empty());
        CHECK(holds.outstanding() == 0);
    }
};

// Held swaps followed by partial-damage swaps, the client running ahead three commits per tick (S36p31: ~3 holds per latch).
void testRunAheadWithHolds()
{
    Model m;
    m.aheadPerTick = 3;
    m.holdTicks = 1;
    m.run();
    CHECK(m.droppedHeld > 0);           // the path is exercised: held swaps were dropped as obsolete
    CHECK(m.waitsAnsweredEarly == 0);   // never "shown" before it or a later swap was
    CHECK(m.scannedWrites == 0);        // no surface reused while the panel scans it
    CHECK(m.tornVblanks == 0 && m.blackMenuBar == 0);
    CHECK(m.busyPolls > 0);             // the client did wait for the superseding latch
    for (uint32_t id : m.droppedIDs)
        CHECK(!(m.tl.hasCompleted && m.tl.completedSwapID == id));   // a dropped ID never becomes the completed one
    std::printf("run ahead with holds: %llu latches, %llu dropped (%llu held), %llu busy polls\n",
                (unsigned long long)m.latches, (unsigned long long)m.droppedAny, (unsigned long long)m.droppedHeld,
                (unsigned long long)m.busyPolls);
}

// Longer holds (the frame's scheduling takes two ticks): more swaps queue behind a hold and are dropped while held.
void testLongHolds()
{
    Model m;
    m.aheadPerTick = 2;
    m.holdTicks = 2;
    m.run();
    CHECK(m.droppedHeld > 0);
    CHECK(m.waitsAnsweredEarly == 0 && m.scannedWrites == 0 && m.tornVblanks == 0 && m.blackMenuBar == 0);
}

// No hold (the off switch): the client paced one commit per tick, as before S36p31. Same invariants, nothing dropped held.
void testNoHold()
{
    Model m;
    m.aheadPerTick = 1;
    m.holdTicks = 0;
    m.run();
    CHECK(m.droppedHeld == 0);
    CHECK(m.waitsAnsweredEarly == 0 && m.scannedWrites == 0 && m.tornVblanks == 0 && m.blackMenuBar == 0);
}

// The scripted case of the analysis: frame 1 on the screen; swap 2 held, swap 3 (partial damage) submitted while 2 is held; the kick
// drops 2 as obsolete; the wait for 2 must not end until 3 latched; the next damage-only frame must not go into the scanned surface.
void testScriptedHeldThenPartial()
{
    Model m;
    m.frames = 4;
    m.scene.build(m.frames);
    // Frame 1 into surface 0, no hold, latched.
    auto submit = [&](int surface, int frame, bool hold) {
        Surface &s = m.surfaces[surface];
        for (int r = 0; r < kRows; ++r)
            if (!s.frame || m.scene.changed(r, s.frame, frame))
                s.rows[r] = m.scene.frames[frame][r];
        s.frame = frame;
        uint64_t ticket = 0;
        if (hold)
            ticket = m.holds.take(m.owner, m.now++);
        const Swap swap{m.nextID++, surface, frame, m.now++};
        m.tl.noteSubmit(swap.id);
        m.queue.push_back(swap);
        m.kick();
        return std::make_pair(swap.id, ticket);
    };
    submit(0, 1, false);
    m.vblank(1);
    CHECK(m.scanned == 0 && m.tl.completedSwapID == 1u);
    const auto [id2, hold2] = submit(1, 2, true);
    CHECK(!m.hasProgrammed && m.queue.size() == 1);   // held
    const auto [id3, hold3] = submit(2, 3, true);
    CHECK(m.droppedHeld == 1 && m.droppedIDs.back() == id2 && m.queue.size() == 1 && m.queue.front().id == id3);
    // The wait for the dropped swap 2: busy (not shown), and blocking it would sleep for the latch.
    CHECK(m.tl.evaluate(id2, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, m.queueActive()).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(m.tl.evaluate(id2, kSwapWaitCompleted, 0, 0, m.queueActive()).verdict == WaitVerdict::BlockForRetirement);
    // Swap 2's hold ends (its swap is gone): nothing changes. Swap 3's hold ends: programmed; still not latched.
    CHECK(m.holds.end(m.owner, hold2));
    m.kick();
    CHECK(m.tl.evaluate(id2, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, m.queueActive()).verdict ==
          WaitVerdict::NonBlockingBusy);
    CHECK(m.holds.end(m.owner, hold3));
    m.kick();
    CHECK(m.hasProgrammed && m.programmed.id == id3);
    CHECK(m.tl.evaluate(id2, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, m.queueActive()).verdict ==
          WaitVerdict::NonBlockingBusy);
    m.vblank(2);   // 3 latches: surface 0 (frame 1) is no longer scanned
    CHECK(m.scanned == 2 && m.tl.completedSwapID == id3);
    CHECK(m.tl.evaluate(id2, kSwapWaitNonBlocking | kSwapWaitCompleted, 0, 0, m.queueActive()).verdict ==
          WaitVerdict::CompleteNow);
    // Now surface 0 may be reused for frame 4, damage-only from its own frame 1: the whole previous content is presented.
    CHECK(m.scanned != 0);
    submit(0, 4, false);
    m.vblank(3);
    CHECK(m.scanned == 0 && m.surfaces[0].rows == m.scene.frames[4] && m.surfaces[0].rows[0] == kMenuBar);
}

}  // namespace

int main()
{
    testScriptedHeldThenPartial();
    testRunAheadWithHolds();
    testLongHolds();
    testNoHold();
    std::puts("NativeGopDisplay display hold + swap retirement model passed");
    return 0;
}
