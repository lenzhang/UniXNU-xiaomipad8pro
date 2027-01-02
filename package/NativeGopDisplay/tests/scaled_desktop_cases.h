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

// runDirectJob's composition of a frame that got no lease. live: the pointer is on its plane, and the picture is without one.
enum class Composed { whole, refused, aborted };
static Composed composeOverDirect(NativeGopDisplay &d, const gopcompose::Job &frame, bool live)
{
    auto *base = static_cast<IOSurface *>(const_cast<void *>(frame.base));
    auto *cursor = live ? nullptr : static_cast<IOSurface *>(const_cast<void *>(frame.overlay));
    gopcompose::Overlay overlay;
    if (cursor) CHECK(d.overlayOf(cursor, frame.x1, frame.y1, &overlay, frame.cursor), "no pointer");
    d.fDirectEnabled = true;
    bool complete = false;
    d.state.composeCursor.active = live;
    const bool aborted = d.compose(gopcompose::fullCopyPlan(gopcompose::panelRect(kWidth, kHeight)), frame, base, cursor, overlay,
                                   gopcompose::overlayOnPanel(overlay, kWidth, kHeight), &complete);
    d.state.composeCursor.active = false;
    return aborted ? Composed::aborted : complete ? Composed::whole : Composed::refused;
}

static void pointerDuringComposition(Pointer &pointer)
{
    Desktop desktop(kWidth, kHeight);
    const auto frame = job(desktop, &pointer, {410, 312});
    const auto desktopAlone = [] {
        for (uint32_t y = 0; y < uint32_t(kHeight); ++y)
            for (uint32_t x = 0; x < uint32_t(kWidth); ++x) {
                uint32_t shown;
                std::memcpy(&shown, splash.data() + size_t(y) * kStride + size_t(x) * 4, 4);
                if ((shown ^ ramp(x, y, kWidth, kHeight)) & 0xffffffu) return false;
            }
        return true;
    };
    struct Case { const char *what; bool live; unsigned threads, late, planeLooks, refusedThreads, looks, started; };
    const unsigned all = UINT32_MAX;
    for (const auto &c : {Case{"no direct frame on the panel", false, 3, 0, all, 0, 0, 2}, {"no direct frame, others late", false, 3, 1, all, 0, 0, 2},
                          {"others done at once", true, 3, 0, all, 0, 0, 3}, {"one thread", true, 1, 2, all, 0, 2, 1},
                          {"others late", true, 3, 4, all, 0, 4, 3}, {"others very late", true, 4, 40, all, 0, 40, 4},
                          {"the plane goes", true, 3, 40, 2, 0, 3, 3}, {"a thread is missing", true, 3, 4, all, 1, 4, 2},
                          {"no thread", true, 3, 4, all, 3, 0, 0}}) {
        std::memset(splash.data(), 0, splash.size());
        gCopyThreads = c.threads;
        lateWakes = c.late;
        refusedThreads = c.refusedThreads;
        timedSleeps = plainSleeps = threadsStarted = 0;
        NativeGopDisplay d;
        d.planeLooks = c.planeLooks;
        d.lookTicks = 7000;
        CHECK(composeOverDirect(d, frame, c.live) == Composed::whole && d.fCopies == 1 && d.sampled, "%s", c.what);
        CHECK(d.looks == c.looks && threadsStarted == c.started && lateBands.empty(), "%s: %u looks, %u threads", c.what, d.looks, threadsStarted);
        CHECK(plainSleeps == ((!c.live && c.late) || c.planeLooks != all), "%s: %u waits without a look", c.what, plainSleeps);
        CHECK(!c.live || desktopAlone(), "%s: not the desktop alone", c.what);
        CHECK(c.live || d.screen(410, 312) == 0xffffffu, "%s: no pointer in the picture", c.what);
        const auto &looked = d.state.composeCursor;
        CHECK(looked.us == c.looks * 7 && looked.maxUs == (c.looks ? 7 : 0), "%s: %llu us, %llu at most", c.what,
              (unsigned long long)looked.us, (unsigned long long)looked.maxUs);
    }
    lateWakes = refusedThreads = 0;
    gCopyThreads = 3;
    // The desktop is written again under its rows, or its pixels cannot be had. The framebuffer keeps the picture it had, every byte of
    // it, and a picture that was not shown is in no statistics and no thumbnail.
    for (bool live : {false, true})
        for (bool held : {false, true}) {
            for (size_t i = 0; i < splash.size(); ++i) splash[i] = uint8_t(i * 7 + 5);
            const auto old = splash;
            NativeGopDisplay d;
            d.fThumbPeriod = 1;
            d.stale = !held;
            d.held = held;
            CHECK(composeOverDirect(d, frame, live) == (held ? Composed::aborted : Composed::refused), "held %d", held);
            CHECK(d.sourceChecks == !held && splash == old, "held %d: the last picture is gone", held);
            CHECK(!d.fCopies && !d.sampled, "held %d: a refused picture was counted: %llu, %u rows", held, (unsigned long long)d.fCopies, d.sampled);
            d.stale = d.held = false;
            CHECK(composeOverDirect(d, frame, live) == Composed::whole && d.fCopies == 1 && d.sampled, "the next one is not counted");
            if (d.fThumbLuma) IOFree(d.fThumbLuma, kThumbCols * kThumbRows * 4), IOFree(d.fThumbCount, kThumbCols * kThumbRows * 4);
        }
}

// An application's full-screen frame of another shape than the panel: all of it on its part of the panel, black around it.
static void lookPlaced(const NativeGopDisplay &d, const char *what, gopcompose::Placement p, Tip tip)
{
    for (int32_t y : {0, int32_t(p.y) - 1, int32_t(p.y), p.y + p.h / 3, p.y + p.h - 1, p.y + p.h, kHeight - 1})
        for (int32_t x : {0, int32_t(p.x) - 1, int32_t(p.x), p.x + p.w / 3, p.x + p.w - 1, p.x + p.w, kWidth - 1}) {
            if (x < 0 || y < 0 || x >= kWidth || y >= kHeight || (std::abs(x - tip.x) < 70 && std::abs(y - tip.y) < 70)) continue;
            const bool inside = x >= p.x && x < p.x + p.w && y >= p.y && y < p.y + p.h;
            const uint32_t shown = d.screen(x, y), wanted = inside ? ramp(uint32_t(x - p.x), uint32_t(y - p.y), p.w, p.h) & 0xffffffu : 0;
            CHECK(near(shown, wanted), "%s at (%d, %d): %06x, not %06x", what, x, y, shown, wanted);
        }
    if (tip.x >= 0) CHECK(d.screen(tip.x, tip.y) == 0xffffffu, "%s: no pointer", what);
}
static void placedFrames(Pointer &pointer)
{
    const struct { uint32_t width, height; gopcompose::Placement at; } frames[] = {
        {1600, 1200, {176, 0, 2848, 2136}}, {1920, 1080, {0, 168, 3200, 1800}}, {1280, 720, {960, 708, 1280, 720}},
        {3840, 2160, {0, 168, 3200, 1800}}};
    for (const auto &f : frames)
        for (bool stretchedBefore : {false, true}) {
            Desktop frame(f.width, f.height), desktop(stretchedBefore ? 2400 : 2560, stretchedBefore ? 1602 : 1708);
            std::memset(splash.data(), 0x55, splash.size());
            NativeGopDisplay d;
            d.fGpuPresenterActive = true;   // the GPU's copy is one to one
            if (stretchedBefore) run(d, job(desktop, nullptr, {}));
            const auto placed = [&](Tip tip, bool cursorOnly) {
                auto j = job(frame, &pointer, tip, cursorOnly);
                j.scaledWidth = j.scaledHeight = 0;
                j.placed = f.at;
                return j;
            };
            run(d, placed({1500, 1000}, false));
            lookPlaced(d, "a frame on a part of the panel", f.at, {1500, 1000});
            run(d, placed({1700, 900}, true));
            lookPlaced(d, "its pointer moved", f.at, {1700, 900});
            run(d, job(desktop, nullptr, {}));
            look(d, "the desktop after it", desktop, {});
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
    placedFrames(pointer);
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
