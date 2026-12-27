// SPDX-License-Identifier: GPL-2.0-or-later
// The cases of test_gop_skipped_frame.py, after the production methods.
#pragma once
static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("  FAIL line %d: %s\n", __LINE__, #x); ++failures; } } while (0)

// The desktop is opaque apart from a transparent hole at 8,4 16x8, where the movie shows (grey 235 -> white in limited range).
constexpr uint32_t kOld = 0xff102030, kNew = 0xff405060, kNewer = 0xff708090, kWhite = 0xffffff;
struct Screen {
    NativeGopDisplay d;
    IOSurface desktop, next, movie;
    static void paint(IOSurface &s, uint32_t pixel)
    {
        s.fill(pixel);
        for (int32_t y = 4; y < 12; ++y) std::memset(s.memory.bytes.data() + y * kStride + 8 * 4, 0, 16 * 4);
    }
    Screen()
    {
        paint(desktop, kOld);
        movie.luma(235);
        d.swap({.mask = 5, .surface = {&desktop, nullptr, &movie}, .dirty = {}});
        d.work();
        assert(d.pixel(0, 0) == (kOld & kWhite) && d.pixel(12, 6) == kWhite && !d.fUnfinished);
    }
    uint32_t base() const { return d.pixel(0, 0); }
    uint32_t film() const { return d.pixel(12, 6); }
    ~Screen()
    {
        CHECK(!desktop.refs && !next.refs && !movie.refs);
    }
};

static void lateFence()   // the GPU finishes the frame after the wait gave up, then nothing else changes
{
    Screen s;
    Screen::paint(s.next, kNew);
    ++s.d.issued;
    s.d.swap({.mask = 1, .surface = {&s.next}, .dirty = {}});
    s.d.work();
    CHECK(s.base() == (kOld & kWhite));
    s.d.vsyncs(3);
    CHECK(s.base() == (kOld & kWhite) && "never a frame the GPU has not finished");
    ++s.d.retired;
    CHECK(s.d.vsyncs() == 1);
    CHECK(s.base() == (kNew & kWhite) && s.film() == kWhite);
    CHECK(s.d.fUnfinishedJobs == 1 && s.d.fRetries >= 1);
}

static void rewrittenDesktop()   // written again after its swap: neither the swap's seed nor its fence covers the new revision
{
    Screen s;
    Screen::paint(s.next, kNew);
    s.d.swap({.mask = 1, .surface = {&s.next}, .dirty = {}});
    Screen::paint(s.next, kNewer);
    ++s.d.issued;
    s.d.work();
    s.d.vsyncs(3);
    CHECK(s.base() == (kOld & kWhite) && "the new revision waits for its own fence");
    ++s.d.issued;   // the GPU goes on with other work: the retry keeps the fence it took
    ++s.d.retired;
    CHECK(s.d.vsyncs() == 1);
    CHECK(s.base() == (kNewer & kWhite) && s.film() == kWhite);
}

static void rewrittenMovie()
{
    Screen s;
    s.movie.luma(16);
    s.d.swap({.mask = 4, .surface = {nullptr, nullptr, &s.movie}, .dirty = {}});
    s.movie.luma(235);
    s.movie.luma(16);
    s.d.work();
    CHECK(s.film() == kWhite);
    CHECK(s.d.vsyncs() == 1);
    CHECK(s.film() == 0 && s.base() == (kOld & kWhite));
}

static void lateMovie()   // the family had not signalled the movie's slot when its swap was programmed
{
    Screen s;
    Screen::paint(s.next, kNew);
    s.movie.luma(16);
    s.d.swap({.mask = 5, .surface = {&s.next, nullptr, &s.movie}, .dirty = {}}, false);
    s.d.work();
    CHECK(s.d.vsyncs() == 1);
    CHECK(s.base() == (kNew & kWhite) && s.film() == 0);
}

static void refusedMovie()   // a movie the CPU path cannot read: the desktop goes on without it
{
    for (int why = 0; why < 3; ++why) {
        Screen s;
        if (why == 0) s.movie.linear = false;
        if (why == 2) s.movie.format = 'x420';
        const Rect outside{4, 0, 16, 8};
        s.d.swap({.mask = 4, .surface = {nullptr, nullptr, &s.movie}, .dirty = {}}, true, why == 1 ? outside : Rect{0, 0, 16, 8});
        s.d.work();
        for (uint32_t color : {kNew, kNewer}) {
            Screen::paint(s.next, color);
            s.d.swap({.mask = 1, .surface = {&s.next}, .dirty = {}});
            s.d.work();
            CHECK(s.base() == (color & kWhite) && s.film() == 0);
        }
        CHECK(s.d.vsyncs() == 0 && "a refusal is final: no retry runs");
    }
}

static void unreadableCursor()
{
    Screen s;
    IOSurface glyph;
    glyph.readable = false;
    Screen::paint(s.next, kNew);
    s.d.swap({.mask = 3, .surface = {&s.next, &glyph}, .dirty = {}});
    s.d.work();
    CHECK(s.base() == (kNew & kWhite) && s.film() == kWhite);
    CHECK(s.d.vsyncs() == 0);
}

static void lostGpu()   // no fence to go by after a device loss: the desktop is drawn as without fences
{
    Screen s;
    s.d.gpuAnswers = false;
    Screen::paint(s.next, kNew);
    s.d.swap({.mask = 1, .surface = {&s.next}, .dirty = {}});
    s.d.work();
    s.d.vsyncs();
    CHECK(s.base() == (kNew & kWhite));
}

static void stoppedTick()   // a cursor move completes before its job runs, so the tick has stopped when the job is skipped
{
    Screen s;
    s.d.swap_begin_gated();
    CHECK(s.d.fVblIdle);
    IOSurface glyph;
    glyph.fill(0xffffffff);
    s.d.swap({.mask = 2, .surface = {nullptr, &glyph}, .dirty = {}});
    Screen::paint(s.desktop, kNew);
    s.d.event.count = 0;
    s.d.work(false);
    if (s.d.event.count) s.d.jobDone(false);
    CHECK(!s.d.fVblIdle);
    s.d.work();
    CHECK(s.d.vsyncs() == 0);
    CHECK(s.d.pixel(31, 15) == (kNew & kWhite) && s.base() == kWhite);
}

static void changedUnderFlip()   // no movie: the desktop is drawn again while the DPU is offered it
{
    NativeGopDisplay d;
    IOSurface desktop;
    desktop.fill(kOld);
    d.swap({.mask = 1, .surface = {&desktop}, .dirty = {}});
    d.work();
    CHECK(d.pixel(0, 0) == (kOld & kWhite));
    d.swap({.mask = 1, .surface = {&desktop}, .dirty = {}});
    const auto refs = desktop.refs;
    d.heldFlip = true;
    desktop.fill(kNew);
    d.work();
    // The frame on the panel stays, the swap is not reported done and its surface is still held.
    CHECK(d.held == 1 && d.retryJob.serial && !d.fUnfinished && desktop.refs == refs && d.pixel(0, 0) == (kOld & kWhite));
    d.work();
    CHECK(d.held == 1 && !d.retryJob.serial && d.pixel(0, 0) == (kNew & kWhite));
}

static void undecodedDesktop()   // a movie over the desktop's tiles while no GPU client answers
{
    Screen s;
    const auto before = s.d.panel;
    Screen::paint(s.desktop, kNew);
    s.d.readableTiles = false;
    s.d.swap({.mask = 1, .surface = {&s.desktop}, .dirty = {}});
    s.d.work();
    CHECK(s.d.held == 1 && s.d.panel == before && !s.d.fUnfinished);
    s.d.work();
    CHECK(s.d.held == 2 && s.d.panel == before);
    s.d.readableTiles = true;
    s.d.work();
    CHECK(!s.d.retryJob.serial && s.base() == (kNew & kWhite));
}

int main(int argc, char **argv)
{
    const struct { const char *name; void (*run)(); } cases[] = {
        {"late GPU fence", lateFence}, {"rewritten desktop", rewrittenDesktop}, {"rewritten movie", rewrittenMovie},
        {"movie signalled late", lateMovie}, {"refused movie", refusedMovie}, {"lost GPU", lostGpu},
        {"stopped tick", stoppedTick}, {"changed under its flip", changedUnderFlip}, {"undecoded desktop", undecodedDesktop},
        {"unreadable cursor", unreadableCursor}};
    const int only = argc > 1 ? std::atoi(argv[1]) : -1;
    int number = 0, failed = 0;
    for (const auto &c : cases) {
        const int index = number++;
        if (only >= 0 && index != only) continue;
        failures = 0;
        c.run();
        std::printf("%s %d %s\n", failures ? "FAIL" : "ok  ", index, c.name);
        failed += failures != 0;
    }
    std::printf("NativeGopDisplay skipped frames: %d of %d cases failed\n", failed, only >= 0 ? 1 : number);
    return failed != 0;
}
