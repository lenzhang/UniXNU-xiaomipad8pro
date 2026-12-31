// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopBootCover.h"
#include "../GopCompose.h"
#include "../../PianoDpu/DpuOverlayPlan.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <vector>

constexpr unsigned width = 128, height = 96, pitch = width * 4 + 16;
constexpr int kIOReturnSuccess = 0;
static uint64_t clockUs = 10000000;
inline uint64_t ticketNowUs() { return clockUs; }
inline void invalidateForRead(const uint8_t *, uint64_t) {}
#define GOPLOG(...) do {} while (0)

class IOMemoryMap {
public:
    uint8_t *bytes = nullptr;
    size_t length = 0;
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(bytes); }
    size_t getLength() const { return length; }
    unsigned getMapOptions() const { return 0; }
};
constexpr unsigned kIOMapCacheMask = 0xf00, kIOMapCopybackCache = 0x300;
class OSObject {};
class IOSurface : public OSObject {
public:
    std::vector<uint8_t> pixels = std::vector<uint8_t>(pitch * height, 0);
    uint32_t format = gopcompose::kFormatBGRA;
};
inline uint32_t ioSurfacePixelFormat(const IOSurface *surface) { return surface->format; }
inline uint32_t ioSurfaceWidth(const IOSurface *) { return width; }
inline uint32_t ioSurfaceHeight(const IOSurface *) { return height; }

struct Dpu {
    IOSurface artwork;
    size_t length = pitch * height;
    int result = kIOReturnSuccess;
    unsigned reads = 0;
    int callPlatformFunction(const char *, bool, PianoDpuScanoutRequest *request, void *, void *, void *)
    {
        ++reads;
        IOMemoryMap map{artwork.pixels.data(), length};
        request->error = request->read(request->context, &artwork, &map, 0, pitch);
        return result;
    }
};

class NativeGopDisplay {
public:
    using Job = gopcompose::Job;
    struct Mapped { bool cached; };
    struct {
        gopbootcover::State bootCover{true};
        bool bootCoverInterrupted = false, frameHeld = false;
        PianoDpuFlipRequest fallbackFlip{};
    } state, *fSwapTimeline = &state;
    struct { uint64_t v_width, v_height, v_rowBytes; } fVideo{width, height, pitch};
    IOSurface boot;
    uint8_t *fScanout = boot.pixels.data();
    Dpu dpu;
    Dpu *fDpu = &dpu;
    bool fCursorPlaneShown = false, fScaledPixels = false, fUnfinished = false, canFlip = true;
    gopcompose::PanelState fPanel{};
    unsigned bootFlips = 0, opens = 0;

    bool findFlipService() { return true; }
    bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *)
    {
        assert(!surface);
        ++bootFlips;
        return canFlip;
    }
    bool openSource(IOSurface *s, gopcompose::RowSource *source, Mapped *mapped, bool base)
    {
        assert(base);
        ++opens;
        *source = {s->pixels.data(), pitch, width, height, s->format};
        mapped->cached = true;
        return true;
    }
    bool coverBootSwap(const Job &, IOSurface *, bool covered);
    static int copyBootArtwork(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t);
    static int decodeBootArtwork(void *, OSObject *, OSObject *, const PianoDpuCompressed &) { std::abort(); }   // linear artwork here
    int saveBootArtwork(IOMemoryMap *, uint64_t, uint32_t);
    int saveStretched(IOMemoryMap *, uint64_t, uint32_t, pianodpu::overlay::BaseSize) { std::abort(); }   // the panel's own size here
    bool fCopyAnyPicture = false;
};

inline void paint(IOSurface &surface, unsigned left, unsigned top, unsigned right, unsigned bottom, uint8_t grey)
{
    for (unsigned y = top; y < bottom; ++y) {
        for (unsigned x = left; x < right; ++x) {
            auto *pixel = &surface.pixels[y * pitch + 4 * x];
            std::fill(pixel, pixel + 3, grey);
            pixel[3] = 255;
        }
    }
}

int main()
{
    IOSurface blank, splash, login, dim;
    paint(blank, 0, 0, width, height, 0);
    paint(splash, 60, 42, 67, 55, 240);
    paint(splash, 54, 88, 73, 91, 160);
    paint(login, 0, 0, width, height, 80);
    paint(dim, 60, 42, 67, 55, 45);
    auto job = NativeGopDisplay::Job{};
    job.kind = NativeGopDisplay::Job::kFull;
    {
        // The Apple logo is already composited. Copy its actual progress to
        // the GOP plane once, even if the producer recycles its surfaces.
        NativeGopDisplay d;
        d.fPanel.flipped = true;
        d.dpu.artwork = splash;
        assert(!d.coverBootSwap(job, &splash, true));
        assert(d.coverBootSwap(job, &dim, true));
        assert(d.fUnfinished && !d.fPanel.flipped && d.dpu.reads == 1 && d.bootFlips == 1);
        assert(d.boot.pixels == splash.pixels);
        d.dpu.artwork = blank;
        assert(d.coverBootSwap(job, &splash, true));
        assert(d.coverBootSwap(job, &blank, true));
        assert(d.boot.pixels == splash.pixels && d.dpu.reads == 1 && d.bootFlips == 1);
        assert(!d.coverBootSwap(job, &login, true) && !d.state.bootCover.enabled);
    }
    {
        // An initial black producer frame can leave the loader's picture in
        // place, then allow the real logo to resume.
        NativeGopDisplay d;
        d.boot = splash;
        d.fScanout = d.boot.pixels.data();
        assert(d.coverBootSwap(job, &blank, true));
        assert(d.bootFlips == 0);
        assert(!d.coverBootSwap(job, &splash, true));
        assert(d.state.bootCover.enabled && !d.state.bootCover.coveredUs);
    }
    {
        NativeGopDisplay d;
        assert(!d.coverBootSwap(job, &blank, true) && !d.state.bootCover.enabled);
    }
    {
        // A static dark swap is retried without reading its IOSurface again.
        NativeGopDisplay d;
        d.boot = splash;
        d.fScanout = d.boot.pixels.data();
        assert(d.coverBootSwap(job, &blank, true));
        auto refresh = job;
        refresh.refresh = true;
        clockUs += gopbootcover::State::kCoverWindowUs - 1;
        assert(d.coverBootSwap(refresh, &blank, false) && d.opens == 1);
        ++clockUs;
        assert(!d.coverBootSwap(refresh, &blank, false) && !d.state.bootCover.enabled);
    }
    {
        NativeGopDisplay d;
        assert(!d.coverBootSwap(job, &splash, true));
        clockUs += gopbootcover::State::kBootWindowUs;
        assert(!d.coverBootSwap(job, &blank, true) && d.opens == 1);
    }
    {
        NativeGopDisplay d;
        d.fPanel.flipped = true;
        d.dpu.length = pitch * height - 17; // final visible row is truncated
        d.dpu.artwork = splash;
        assert(!d.coverBootSwap(job, &blank, true) && !d.bootFlips);
        assert(d.boot.pixels == IOSurface{}.pixels);
    }
    {
        NativeGopDisplay d;
        d.fPanel.flipped = true;
        d.dpu.artwork = splash;
        d.dpu.result = 1; // snapshot invalidated during the copy
        assert(!d.coverBootSwap(job, &blank, true) && !d.bootFlips);
    }
    {
        NativeGopDisplay d;
        d.fPanel.flipped = true;
        d.dpu.artwork = splash;
        d.canFlip = false;
        assert(!d.coverBootSwap(job, &blank, true) && !d.fUnfinished && d.bootFlips == 1);
    }
    {
        NativeGopDisplay d;
        d.state.bootCoverInterrupted = true;
        assert(!d.coverBootSwap(job, &blank, true) && !d.opens);
    }
    {
        NativeGopDisplay d;
        assert(!d.coverBootSwap(job, &blank, false) && !d.opens);
    }
    std::puts("GOP pre-login boot cover: 10 scenarios passed");
}
