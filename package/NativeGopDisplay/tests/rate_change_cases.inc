// WindowServer: three surfaces, the two it alternates and a spare. It draws, submits, and draws the next one when the submit
// returned (SkyLight encodes a frame's work before its SwapEnd, on one thread). A surface is free once swap_wait says the swap that
// replaced it is done. A rate change makes it forget which swap that was: the first frame goes to the surface it would take next,
// the second to the other one, unasked, though the panel still shows it.
struct WindowServer {
    NativeGopDisplay &d;
    IOSurface surface[3] = {{7}, {8}, {5}};
    uint32_t replacedBy[3] = {}, id = 2244;
    unsigned last = 0;
    bool knowsShown = true;   // which surface the next swap takes off the panel
    std::vector<uint32_t> overdrawn{};   // the panel's surface, drawn while it is on the panel

    bool free(unsigned i)
    {
        return !replacedBy[i] || d.waitForSwap_gated(replacedBy[i], gopswap::kSwapWaitNonBlocking, 0) == kIOReturnSuccess;
    }
    IOReturn submit(IOSurface *base, bool cursor = false)
    {
        IOMFBSwapRec rec;
        ++id;
        memcpy(rec.raw + gopsubmit::idOffset(NATIVE_GOP_IOMFB_ABI), &id, sizeof id);
        rec.surface = base;
        rec.cursor = cursor;
        unsigned out = 0;
        IOUserClient client;
        return d.swap_submit(&rec, &client, &out);
    }
    void frame()
    {
        const unsigned order[2] = {last == 0 ? 1u : 0u, 2};
        unsigned pick = 3;
        while (pick == 3) {
            for (unsigned i : order)
                if (i != last && pick == 3 && free(i))
                    pick = i;
            if (pick == 3)
                d.run(1);
        }
        if (d.panel == &surface[pick])
            overdrawn.push_back(surface[pick].id);
        assert(submit(&surface[pick]) == kIOReturnSuccess);
        if (knowsShown)
            replacedBy[last] = id;
        knowsShown = true;
        last = pick;
    }
    void changeRate(unsigned index)
    {
        d.commitDynamicMode(index);
        for (auto &by : replacedBy)
            by = 0;
        knowsShown = false;
    }
};

static unsigned failures;
static void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

// Both forms as filmed: the old frame drawn over before the first new one latched, then the first new one before the next.
static void changes(unsigned latchMs, unsigned gapMs)
{
    NativeGopDisplay d;
    WindowServer ws{d};
    d.latchMs = 9;
    for (unsigned i = 0; i < 6; ++i)
        ws.frame();
    d.run(100);
    check(ws.overdrawn.empty() && d.shown.size() == 6, "a steady desktop draws in no surface the panel shows");
    for (unsigned change = 0; change < 4; ++change) {
        ws.changeRate(change % 2);
        d.latchMs = latchMs;   // the first frame after a change takes long
        ws.frame();
        const size_t old = ws.overdrawn.size();
        ws.frame();
        check(old == ws.overdrawn.size(), "form 1: the old frame stays whole until the first new one is shown");
        const size_t before = ws.overdrawn.size();
        for (unsigned i = 0; i < 4; ++i) {
            d.run(gapMs);
            ws.frame();
        }
        check(before == ws.overdrawn.size(), "form 2: the first new frame stays whole until the next one is shown");
        d.run(300);
    }
    std::printf("latch after %u ms, a frame every %u ms: %zu surfaces drawn on the panel, %zu frames dropped\n", latchMs, gapMs,
                ws.overdrawn.size(), d.noops.size());
    check(d.noops.empty() && d.shown.size() == 6 + 4 * 6, "every frame is shown");
}

// The second form alone: a frame for the surface of the last completed swap, with another one in flight.
static void inFlight()
{
    NativeGopDisplay d;
    WindowServer ws{d};
    ws.submit(&ws.surface[0]);
    d.run(50);
    ws.submit(&ws.surface[1]);   // in flight
    ws.submit(&ws.surface[0]);
    const uint32_t second = ws.id;
    check(d.noops.empty(), "form 2: a new frame is no no-op of the picture before the one in flight");
    d.run(9);
    check(d.panel == &ws.surface[1], "the first latched");
    check(d.waitForSwap_gated(second, gopswap::kSwapWaitNonBlocking, 0) == kIOReturnBusy,
          "form 2: the surface on the panel is not free before its successor latched");
    d.run(50);
    check(d.panel == &ws.surface[0] && d.waitForSwap_gated(second, gopswap::kSwapWaitNonBlocking, 0) == kIOReturnSuccess, "then it is");
    ws.submit(&ws.surface[0]);   // nothing in flight: a true no-op is still the family's
    check(d.noops.size() == 1, "a no-op with nothing in flight is dropped");
}

// What the wait in swap_submit must not do.
static void bounds()
{
    {
        NativeGopDisplay d;
        WindowServer ws{d};
        ws.changeRate(0);
        ws.submit(&ws.surface[0]);
        check(!d.gate.sleeps, "before its first frame nothing of WindowServer's is on the panel: no wait");
        d.run(50);
        ws.submit(&ws.surface[1]);
        check(!d.gate.sleeps, "no wait without a rate change");
        // The swap in flight over the change does not count: the frame after it does.
        ws.changeRate(1);
        d.run(50);
        check(d.panel == &ws.surface[1], "the frame from before the change latched");
        ws.submit(nullptr, true);
        const unsigned cursor = d.gate.sleeps;
        check(cursor && d.shown.back() == ws.id, "a cursor swap waits for its own end only");
        ws.submit(&ws.surface[0]);
        check(d.gate.sleeps > cursor && d.panel == &ws.surface[0], "the submit returns once its frame is on the panel");
        const unsigned done = d.gate.sleeps;
        ws.submit(&ws.surface[1]);
        check(d.gate.sleeps == done, "the next one does not wait");
    }
    {
        NativeGopDisplay d;
        WindowServer ws{d};
        ws.submit(&ws.surface[0]);
        d.run(50);
        ws.changeRate(1);
        d.hung = true;
        const uint64_t start = nowNs;
        check(ws.submit(&ws.surface[1]) == kIOReturnSuccess && nowNs - start == 1000000000, "a hung GPU: the fence wait's guard ends it");
        ws.submit(&ws.surface[2]);
        check(nowNs - start == 1000000000, "once");
        d.hung = false;
        d.run(50);
        check(d.panel == &ws.surface[2], "and the frames still come");
    }
    {
        NativeGopDisplay d;
        WindowServer ws{d};
        ws.submit(&ws.surface[0]);
        d.run(50);
        d.fPowerPublishedOn = false;
        ws.changeRate(1);
        ws.submit(&ws.surface[1]);
        check(!d.gate.sleeps, "a change with the display off: no wait");
    }
}

int main(int argc, char **argv)
{
    const std::string_view only = argc > 1 ? argv[1] : "";
    if (only.empty() || only == "changes")
        for (unsigned latch : {9u, 40u, 120u})
            for (unsigned gap : {0u, 4u, 30u, 130u})
                changes(latch, gap);
    if (only.empty() || only == "in-flight") inFlight();
    if (only.empty() || only == "bounds") bounds();
    std::printf("NativeGopDisplay rate change: %u failures\n", failures);
    return failures != 0;
}
