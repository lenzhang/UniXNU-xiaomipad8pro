// SPDX-License-Identifier: GPL-2.0-or-later
// The cases of test_gop_scaled_desktop.py, after the production methods.
#pragma once
static int failures, checks;
#define CHECK(x, ...) do { ++checks; if (!(x)) { std::printf("  FAIL line %d: %s: ", __LINE__, #x); std::printf(__VA_ARGS__); \
                           std::puts(""); ++failures; } } while (0)

// Red runs from the desktop's left edge to its right one, green from its top to its bottom.
static uint32_t ramp(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    return 0xff000000u | (x * 255 / (w - 1)) << 16 | (y * 255 / (h - 1)) << 8 | 0x20;
}
struct Desktop : IOSurface {
    Desktop(uint32_t w, uint32_t h) : IOSurface(w, h)
    {
        std::vector<uint32_t> across(w);
        for (uint32_t x = 0; x < w; ++x) across[x] = ramp(x, 0, w, h);
        for (uint32_t y = 0; y < h; ++y) {
            const uint32_t down = ramp(0, y, w, h);
            uint32_t *const out = row(y);
            for (uint32_t x = 0; x < w; ++x) out[x] = across[x] | down;
        }
    }
};
// A pointer that is clear but for a block of 7 around its hot spot (10, 12).
struct Pointer : IOSurface {
    Pointer() : IOSurface(64, 64)
    {
        for (uint32_t y = 9; y <= 15; ++y)
            for (uint32_t x = 7; x <= 13; ++x) row(y)[x] = 0xffffffffu;
    }
};

static bool near(uint32_t a, uint32_t b)
{
    for (unsigned shift : {0u, 8u, 16u})
        if (std::abs(int(a >> shift & 255) - int(b >> shift & 255)) > 2) return false;
    return true;
}
struct Tip { int32_t x = -1, y = -1; };
// The whole desktop on the whole panel, and the pointer's tip at its own place.
static void look(const NativeGopDisplay &d, const char *what, const IOSurface &s, Tip tip)
{
    for (int32_t y : {0, 700, 1400, kHeight - 1})
        for (int32_t x : {0, 1050, 2150, kWidth - 1}) {
            if (std::abs(x - tip.x) < 70 && std::abs(y - tip.y) < 70) continue;
            const uint32_t shown = d.screen(x, y), wanted = ramp(uint32_t(x), uint32_t(y), kWidth, kHeight) & 0xffffffu;
            CHECK(near(shown, wanted), "%s, %ux%u at (%d, %d): %06x, not %06x", what, s.width, s.height, x, y, shown, wanted);
        }
    if (tip.x >= 0)
        CHECK(d.screen(tip.x, tip.y) == 0xffffffu, "%s, %ux%u: no pointer at (%d, %d) but %06x", what, s.width, s.height, tip.x, tip.y,
              d.screen(tip.x, tip.y));
}
static gopcompose::Job job(IOSurface &desktop, IOSurface *pointer, Tip tip, bool cursorOnly = false)
{
    // What program_hardware_gated keeps of the swap: all of the desktop on all of the panel, the pointer layer's place in panel pixels.
    const auto size = gopdirect::scaledBase({0, 0, int32_t(desktop.width), int32_t(desktop.height)}, {0, 0, kWidth, kHeight},
                                            desktop.width, desktop.height);
    static uint64_t serial;
    gopcompose::Job job;
    job.kind = cursorOnly ? gopcompose::Job::kCursor : gopcompose::Job::kFull;
    job.serial = ++serial;
    job.flip = true;
    job.base = &desktop;
    job.overlay = pointer;
    job.x1 = tip.x - 10;
    job.y1 = tip.y - 12;
    job.overlayChanged = pointer != nullptr;
    job.frameAll = false;
    job.frameDamage = {0, 0, 16, 16};   // a small part changed, in whatever pixels
    job.scaledWidth = size.width;
    job.scaledHeight = size.height;
    return job;
}
static void run(NativeGopDisplay &d, const gopcompose::Job &job)
{
    bool flipped = false, shown = false;
    CHECK(d.runJob(job, true, true, &flipped, &shown) && shown && !flipped, "%ux%u", job.scaledWidth, job.scaledHeight);
}

// A desktop of the panel's own size whose tiles did not decode when the pipe took it (W-457).
static void faulted(const char *what, uint64_t offered, uint64_t drawnBy, std::vector<uint64_t> later, void (*set)(NativeGopDisplay &),
                    bool settles, bool onPipe, unsigned offers)
{
    Desktop desktop(kWidth, kHeight);
    std::memset(splash.data(), 0, splash.size());
    NativeGopDisplay d;
    d.pipeTakes = true;
    d.fPanel.current = d.fPanel.flipped = true;
    d.state.acquiredFence = d.gpuDone = offered;
    d.drawnBy = drawnBy;
    d.later = later;
    if (set) set(d);
    auto j = job(desktop, nullptr, {});
    j.scaledWidth = j.scaledHeight = 0;
    j.surfaceAcquire = j.fenced = true;
    j.fence = uint32_t(j.fenceSequence = offered);
    bool flipped = false, shown = false;
    const bool settled = d.runJob(j, true, true, &flipped, &shown);
    CHECK(settled == settles && shown == settles, "%s: settled %d shown %d", what, settled, shown);
    CHECK(flipped == onPipe && (d.onPipe == &desktop) == onPipe, "%s: flipped %d", what, flipped);
    CHECK(d.offers == offers, "%s: %u offers", what, d.offers);
    CHECK(d.fCopies == (settles && !onPipe), "%s: %llu copies", what, static_cast<unsigned long long>(d.fCopies));
    if (onPipe) CHECK(d.gpuDone >= d.drawnBy && d.state.acquiredFence == d.drawnBy, "%s: shown before it was whole", what);
}

// runDirectJob's composition of a frame that got no lease: its rows, then the pointer's new place, and only then the framebuffer.
using gopdirect::ShadowResult;
static ShadowResult composeOverDirect(NativeGopDisplay &d, const gopcompose::Job &frame, bool live = true)
{
    const auto before = splash;
    auto *base = static_cast<IOSurface *>(const_cast<void *>(frame.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(frame.overlay));
    gopcompose::Overlay overlay;
    CHECK(d.overlayOf(cursor, frame.x1, frame.y1, &overlay, frame.cursor), "no pointer");
    auto onPanel = gopcompose::overlayOnPanel(overlay, kWidth, kHeight);
    d.state.shadow = frame;
    bool complete = false;
    d.state.composeCursor.begin(live);
    const bool deferred = d.state.composeCursor.active;
    const auto plan = gopcompose::fullCopyPlan(gopcompose::panelRect(kWidth, kHeight));
    const bool aborted = d.compose(plan, d.state.shadow, base, cursor, overlay, onPanel, &complete, nullptr, false, nullptr, false, deferred);
    if (aborted) {
        d.state.composeCursor.active = false;
        return ShadowResult::aborted;
    }
    CHECK(!d.state.composeCursor.active, "a look after the last row");
    if (!complete) return ShadowResult::unsupported;
    const uint8_t *rows = deferred ? d.fDirectShadowPixels : d.fScanout;
    CHECK(d.sampled >= rows && d.sampled < rows + size_t(kStride) * kHeight, "statistics of another picture, deferred %d", deferred);
    if (deferred) {
        CHECK(splash == before, "rows on the framebuffer before the pointer has its place");
        const auto pointerDrawn = d.redrawMovedCursor(frame, base, cursor, overlay, onPanel);
        CHECK(splash == before, "the pointer on the framebuffer before its frame");
        if (pointerDrawn != ShadowResult::complete) return pointerDrawn;
        if (!gopdirect::publishShadow(plan, d.fScanout, d.fDirectShadowPixels, kStride, [&] { return d.directSourcesCurrent(d.state.shadow); }))
            return ShadowResult::unsupported;
    }
    const auto now = gopcompose::overlayOnPanel({.visible = true, .x = frame.x1, .y = frame.y1, .glyph = {0, 0, 64, 64}}, kWidth, kHeight);
    CHECK(onPanel == now, "the panel's pointer is not where the plane had it");
    return ShadowResult::complete;
}

static void pointerDuringComposition(Pointer &pointer)
{
    Desktop desktop(kWidth, kHeight);
    const std::vector<std::pair<int32_t, int32_t>> path{{1000, 900}, {1010, 905}, {1400, 30}, {3170, 2100}, {-20, 1200}};
    const auto drawnAt = [&](int32_t x, int32_t y) {   // the same frame, composed with the pointer there from the start
        NativeGopDisplay d;
        std::memset(splash.data(), 0, splash.size());
        auto frame = job(desktop, &pointer, {x + 10, y + 12});
        CHECK(composeOverDirect(d, frame, false) == ShadowResult::complete && !d.looks, "looked with no direct frame on the panel");
        return splash;
    };
    const auto first = drawnAt(400, 300), last = drawnAt(path.back().first, path.back().second);
    CHECK(first != last, "the pointer is not in the picture");
    struct Case { const char *what; unsigned threads, late; };
    for (const auto &c : {Case{"one thread", 1, 0}, {"three threads", 3, 0}, {"others late", 3, 4}, {"others very late", 4, 40}}) {
        gCopyThreads = c.threads;
        lateSleeps = c.late;
        sleptFor = 0;
        std::memset(splash.data(), 0, splash.size());
        NativeGopDisplay d;
        auto frame = job(desktop, &pointer, {410, 312});
        d.state.composeCursor.enabled = true;
        d.moving = &frame;
        d.places = path;
        CHECK(composeOverDirect(d, frame) == ShadowResult::complete && d.places.empty() && d.looks > path.size(), "%s: %u looks", c.what, d.looks);
        CHECK(sleptFor >= c.late, "%s: slept %u", c.what, sleptFor);
        CHECK(splash == last, "%s: not the frame with the pointer at its last place alone", c.what);
        CHECK(d.state.composeCursor.redrawn == 1 && d.fCopies == 2, "%s: %llu compositions", c.what, (unsigned long long)d.fCopies);
    }
    lateSleeps = 0;
    gCopyThreads = 3;
    // Nothing moved: the picture is done with its rows. Switched off, or no plane to move: no look, or no second one.
    // Looks that take long end: the picture does not wait for the pointer.
    struct Quiet { const char *what; bool enabled, eligible; uint64_t ticks; unsigned looks; };
    for (const auto &c : {Quiet{"off", false, true, 0, 0}, {"no plane", true, false, 0, 1}, {"slow", true, true, 9000000, 1},
                          {"two of them", true, true, 5000000, 2}}) {
        std::memset(splash.data(), 0, splash.size());
        NativeGopDisplay d;
        auto frame = job(desktop, &pointer, {410, 312});
        d.state.composeCursor.enabled = c.enabled;
        d.eligible = c.eligible;
        d.lookTicks = c.ticks;
        CHECK(composeOverDirect(d, frame) == ShadowResult::complete && d.looks == c.looks, "%s: %u looks", c.what, d.looks);
        CHECK(splash == first && !d.state.composeCursor.redrawn && d.fCopies == 1, "%s: composed again", c.what);
    }
    // The desktop is written again under its rows, before the pointer's rectangles are drawn again, or before all of it is published; or
    // its pixels cannot be had for the rows or for the rectangles. The framebuffer keeps the picture it had, every pixel of it.
    struct Refused { const char *what; unsigned staleFrom, heldAt, checks; ShadowResult result; };
    for (const auto &c : {Refused{"written under the rows", 0, 0, 1, ShadowResult::unsupported},
                          {"written again", 1, 0, 2, ShadowResult::unsupported}, {"written at the last", 2, 0, 3, ShadowResult::unsupported},
                          {"no rows", UINT32_MAX, 1, 0, ShadowResult::aborted}, {"no rectangles", UINT32_MAX, 2, 1, ShadowResult::aborted}}) {
        for (size_t i = 0; i < splash.size(); ++i) splash[i] = uint8_t(i * 7 + 5);
        const auto old = splash;
        NativeGopDisplay d;
        auto frame = job(desktop, &pointer, {410, 312});
        d.fDirectEnabled = true;
        d.staleFrom = c.staleFrom;
        d.heldAt = c.heldAt;
        d.state.composeCursor.enabled = true;
        d.moving = &frame;
        d.places = path;
        const auto result = composeOverDirect(d, frame);
        CHECK(result == c.result && d.sourceChecks == c.checks, "%s: result %d, %u checks", c.what, int(result), d.sourceChecks);
        CHECK(splash == old, "%s: the last picture is gone", c.what);
    }
}

int main()
{
    faulted("a whole frame", 7, 7, {}, nullptr, true, true, 1);
    faulted("a job drew it after its fence", 7, 9, {}, nullptr, true, true, 2);
    faulted("another one while the first was waited for", 7, 9, {12}, nullptr, true, true, 3);
    faulted("no job explains the fault: composed", 7, 7, {}, [](NativeGopDisplay &d) { d.broken = true; }, true, false, 1);
    faulted("the job does not end: held", 7, 9, {}, [](NativeGopDisplay &d) { d.hangs = true; }, false, false, 1);
    faulted("the GPU gave the job up: held", 7, 9, {}, [](NativeGopDisplay &d) { d.discarded = true; }, false, false, 1);

    Pointer pointer;
    pointerDuringComposition(pointer);
    // An off-centre crop stretches independently of the backing resolution.
    for (bool hardware : {true, false}) {
        Desktop desktop(2400, 1602);
        NativeGopDisplay d;
        d.scalerTakes = hardware;
        auto j = job(desktop, &pointer, {210, 212});
        j.cursor = {{6, 8, 10, 10}, 40, 30};
        run(d, j);
        CHECK(d.screen(225, 218) == 0xffffffu && d.screen(207, 207) == 0xffffffu,
              "missing scaled cursor, scaler %d", hardware);
        CHECK(d.screen(235, 218) != 0xffffffu && d.screen(218, 227) != 0xffffffu,
              "oversized cursor, scaler %d", hardware);
        j.kind = gopcompose::Job::kCursor;
        j.x1 = -10;
        run(d, j);
        CHECK(d.screen(0, 218) == 0xffffffu && d.screen(225, 218) != 0xffffffu,
              "clipped move or old glyph, scaler %d", hardware);
    }
    // Exercise the four non-native eighths as well as existing arbitrary desktop sizes.
    for (const auto &size : {pianodpu::overlay::BaseSize{4266, 2848}, {3658, 2442}, {2844, 1898}, {2560, 1708},
                             {3600, 2403}, {2800, 1869}, {2400, 1602}, {2000, 1335}, {2048, 1368}}) {
        Desktop desktop(size.width, size.height);
        const bool fits = pianodpu::overlay::scaledStride(size);
        std::memset(splash.data(), 0, splash.size());
        NativeGopDisplay d;
        // The scaler takes it (one larger than the reserved framebuffer it never does).
        run(d, job(desktop, &pointer, {3100, 2050}));
        CHECK(d.presented == fits, "%u presents", d.presented);
        look(d, "scaler", desktop, {3100, 2050});
        run(d, job(desktop, &pointer, {400, 300}, true));
        look(d, "scaler, pointer moved", desktop, {400, 300});
        // The panel changes to a rate at which it does not: the copy draws it, over the packed desktop still scanned.
        d.scalerTakes = false;
        const unsigned presented = d.presented;
        run(d, job(desktop, &pointer, {3190, 2130}));
        CHECK(d.presented == presented && !d.scanned.size.scaled() && !d.fScaledPixels, "%ux%u still scaled", size.width, size.height);
        look(d, "copy", desktop, {3190, 2130});
        run(d, job(desktop, &pointer, {1600, 1068}, true));
        look(d, "copy, pointer moved", desktop, {1600, 1068});
        d.fGpuPresenterActive = true;   // the GPU's copy is one to one
        run(d, job(desktop, nullptr, {}));
        look(d, "copy beside the GPU presenter", desktop, {});
        d.fGpuPresenterActive = false;
        // Back at the first rate.
        d.scalerTakes = true;
        run(d, job(desktop, &pointer, {20, 2100}));
        CHECK(d.presented == presented + fits, "%u presents", d.presented);
        look(d, "scaler again", desktop, {20, 2100});
        // Flips given up with it on the panel: PianoDpu asks for the panel's own pixels (Pipeline::nativeRecoveryJob).
        gopcompose::Pipeline pipe;
        pipe.layers.surface[0] = &desktop;
        pipe.layers.surface[1] = &pointer;
        pipe.layers.x1 = 700 - 10;
        pipe.layers.y1 = 900 - 12;
        const auto last = job(desktop, nullptr, {});
        pipe.layers.scaledWidth = last.scaledWidth;
        pipe.layers.scaledHeight = last.scaledHeight;
        CHECK(d.runNativeRecovery(pipe.nativeRecoveryJob(), true) && !d.scanned.size.scaled(), "%ux%u", size.width, size.height);
        look(d, "native recovery", desktop, {700, 900});
    }
    std::printf("NativeGopDisplay scaled desktops: %d of %d checks failed\n", failures, checks);
    return failures != 0;
}
