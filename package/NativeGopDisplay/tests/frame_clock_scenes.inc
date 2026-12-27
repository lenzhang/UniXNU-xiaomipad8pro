// The scenes of test_gop_frame_clock.py, after the production text.
#undef CHECK
#define CHECK(x) do { ++gChecks; if (!(x)) { std::fprintf(stderr, "FAIL frame_clock_scenes.inc:%d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

void A830Irq::kickRetire() {}
bool A830Irq::probe(uint32_t *, uint64_t *, uint32_t *, A830BvProgress *) { return false; }
void A830Irq::escalate(A830FaultKind, uint16_t, uint64_t) {}
void A830Irq::fenceMissed(uint32_t, uint64_t, bool) {}

static constexpr Adreno830Level kBin2[] = PIANO_GPU_BIN2_LEVELS;
static constexpr uint32_t kBin2Ddr[] = PIANO_GPU_DDR_KBPS;
static constexpr A830DcvsTable kPiano = {kBin2, PIANO_GPU_BIN2_COUNT, kBin2Ddr, PIANO_GPU_DDR_KBPS_COUNT};
static constexpr uint64_t kStep = 50000, kMs = 1000000;
static const Sm8750TsensIo kCool = {nullptr, [](void *, uint32_t) -> uint32_t { return 450 | 1u << 21; }};

struct Scene {
    A830PowerState power;
    A830Recovery recovery;
    A830Dcvs dcvs;
    A830Fence fence;
    volatile uint32_t memptrs[4] = {};
    struct Work { uint32_t seq; double kcycles; };
    std::deque<Work> gpu;
    uint64_t tick = 0;
    double busyTicks = 0, khzNs = 0, ns = 0;
    uint32_t highest = 0;
    unsigned late[2] = {}, shown[2] = {};
    PianoA830 service;
    NativeGopDisplay panel, external;
} *gScene;

static uint32_t khzNow() { return gScene->dcvs.khz(gScene->dcvs.level()); }
static uint32_t submit(double kcycles)
{
    Scene &s = *gScene;
    const uint32_t seq = ++gOps.lastSubmitted;
    s.fence.queueSubmitted(seq, gEnv.now, NativeAdrenoRingSourceRender);
    s.gpu.push_back({seq, kcycles});
    s.dcvs.noteSubmit();
    s.tick = gEnv.now;
    return seq;
}
static void step()
{
    Scene &s = *gScene;
    if (gEnv.now >= s.tick) s.tick = s.dcvs.serviceTick(gEnv.now);
    const uint32_t khz = khzNow();
    s.khzNs += double(khz) * kStep;
    s.ns += kStep;
    if (khz > s.highest) s.highest = khz;
    gEnv.now += kStep;
    if (s.gpu.empty()) return;
    s.busyTicks += double(A830_XO_HZ) * kStep / 1e9;
    gHw.busyTicks = uint64_t(s.busyTicks);
    if ((s.gpu.front().kcycles -= double(khz) * kStep / 1e9) > 0) return;
    __atomic_store_n(&s.memptrs[1], s.gpu.front().seq, __ATOMIC_RELEASE);
    if (s.gpu.front().seq % 2) s.fence.queueCompleted(gEnv.now, false);   // every other waiter is there before the interrupt accounts
    s.gpu.pop_front();
    ++gOps.retired;
}
static void runTo(uint64_t t) { while (gEnv.now < t) step(); }

gopfence::Acquire NativeGopDisplay::waitProducerFence(const Job &job, bool, uint64_t)
{
    CHECK(lane == 0);   // the worker's wait opens no cursor lane (desktop: the pointer keeps its shape and size at every scale)
    state.acquiredFence = job.fence;
    if (const auto once = meanwhile) { meanwhile = nullptr; once(*this); }
    if (guard) { guard = false; return {false, false}; }
    while (!gScene->fence.passed(job.fence)) step();
    return {true, true};
}

// Frames for both displays over `ms`: at every refresh of a lit one, its frame's job, then its worker's wait.
static void show(double ms, double panelKcycles, double externalKcycles)
{
    Scene &s = *gScene;
    NativeGopDisplay *const heads[] = {&s.panel, &s.external};
    const double kcycles[] = {panelKcycles, externalKcycles};
    const uint64_t end = gEnv.now + uint64_t(ms * 1e6), phase[] = {0, 3 * kMs};
    uint64_t period[2], next[2];
    s.khzNs = s.ns = 0;
    s.highest = 0;
    for (unsigned i = 0; i < 2; ++i) {
        s.late[i] = s.shown[i] = 0;
        period[i] = goprefresh::periodNs(heads[i]->fRefreshHz);
        next[i] = ((gEnv.now - phase[i]) / period[i] + 1) * period[i] + phase[i];
    }
    for (;;) {
        const unsigned i = next[1] < next[0];
        NativeGopDisplay &d = *heads[i];
        const uint64_t vsync = next[i];
        if (vsync >= end) break;
        runTo(vsync + kMs / 2);
        next[i] = (gEnv.now / period[i] + 1) * period[i] + phase[i];
        const bool lit = (!d.fPowerPublished || d.fPowerPublishedOn) && (i == 0 || d.fPlugged);
        if (!lit || !kcycles[i]) continue;
        d.fTimedVblankStamp = vsync;
        const Job job{submit(kcycles[i])};
        CHECK(d.waitJobFence(job, true, gEnv.now).covered && !d.lane);
        ++s.shown[i];
        s.late[i] += gEnv.now > vsync + period[i] - kMs / 2;
    }
    runTo(end);
}
static double mhz() { return gScene->khzNs / gScene->ns / 1000; }
static unsigned timed() { return gScene->dcvs.stats().frames; }

static void boot(uint32_t externalHz)
{
    delete gScene;
    resetAll();
    adreno830_profile_value = A830ProfileAnnibale;
    adreno830_dcvs_set_ceiling(0);
    gFrameTimed = false;
    gScene = new Scene;
    Scene &s = *gScene;
    A830DcvsConfig c;
    c.acd = c.maxGiven = true;
    c.maxMhz = 1100;
    c.minMhz = 222;
    c.initialLevel = 2;
    CHECK(s.power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
    CHECK(s.recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, gRecoveryOps, &s.power) == kIOReturnSuccess);
    s.power.start(c.initialLevel, c.initialBus);
    CHECK(s.dcvs.init(c, kPiano, gIo, gPowerEnv, gDcvsOps, &s.power, &s.recovery, &kCool) == kIOReturnSuccess);
    CHECK(s.dcvs.start() == kIOReturnSuccess);
    A830FenceConfig f{};
    f.memptrs = s.memptrs;
    CHECK(s.fence.start(f) == kIOReturnSuccess);
    s.panel.fRefreshHz = 120;
    s.external.fRefreshHz = externalHz;
    s.external.fExternal = true;
    s.panel.fGpu = s.external.fGpu = &s.service;
    NativeGopDisplay::sDisplays[0] = &s.panel;
    NativeGopDisplay::sDisplays[1] = &s.external;
}
static void lit(NativeGopDisplay &d, bool on) { d.fPowerPublished = true; d.fPowerPublishedOn = on; }

// The panel at 120 Hz and a heavier 60 Hz display on one GPU: the panel's deadlines set the clock and are kept, the other's job is work.
static void testTwoDisplays()
{
    boot(60);
    Scene &s = *gScene;
    show(1000, 1000, 3000);
    const unsigned before = timed();
    show(2000, 1000, 3000);
    std::printf("panel 120 Hz and external 60 Hz: %u + %u frames, %u + %u late, %u timed, %.0f MHz on average, %u at most\n",
                s.shown[0], s.shown[1], s.late[0], s.late[1], timed() - before, mhz(), s.highest / 1000);
    CHECK(s.shown[0] >= 235 && timed() - before == s.shown[0]);
    CHECK(s.shown[1] >= 115 && s.late[0] + s.late[1] == 0 && s.highest <= 734000);

    // The panel dark: the external display's own refreshes, half as many, let the same work run lower.
    const double both = mhz();
    lit(s.panel, false);
    show(1000, 0, 3000);
    unsigned from = timed();
    show(2000, 0, 3000);
    std::printf("the panel dark: %u frames, %u late, %u timed, %.0f MHz on average\n", s.shown[1], s.late[1], timed() - from, mhz());
    CHECK(s.shown[1] >= 115 && !s.late[1] && timed() - from == s.shown[1] && mhz() < both);

    // Both lit, then the cable out: the panel again, and nothing of a head that shows nothing.
    lit(s.panel, true);
    s.external.fPlugged = false;
    from = timed();
    show(500, 1000, 0);
    CHECK(s.shown[0] >= 55 && timed() - from == s.shown[0]);
    from = timed();
    s.external.waitJobFence({submit(100)}, true, gEnv.now);
    CHECK(timed() == from && !gFrameTimed);
    s.panel.online = false;
    s.panel.waitJobFence({submit(100)}, true, gEnv.now);
    CHECK(timed() == from);
}

// Of two equals the panel, of two others the faster, whichever it is.
static void testElection()
{
    boot(120);
    show(500, 1000, 1000);
    CHECK(gScene->shown[1] >= 50 && timed() == gScene->shown[0]);
    boot(144);
    show(500, 1000, 1000);
    CHECK(gScene->shown[0] >= 50 && timed() == gScene->shown[1]);
}

// The display that sets the clock changes inside a wait: the frame under way keeps it, the next one is the new display's. A wait the
// guard ends gives it back and tells nothing.
static void testOneAtATime()
{
    boot(60);
    Scene &s = *gScene;
    s.panel.meanwhile = [](NativeGopDisplay &panel) {
        lit(panel, false);
        gScene->external.waitJobFence({submit(500)}, true, gEnv.now);
        CHECK(timed() == 0 && gFrameTimed);
    };
    s.panel.waitJobFence({submit(500)}, true, gEnv.now);
    CHECK(timed() == 1 && !gFrameTimed);
    s.external.waitJobFence({submit(500)}, true, gEnv.now);
    CHECK(timed() == 2);
    s.external.guard = true;
    CHECK(!s.external.waitJobFence({submit(500)}, true, gEnv.now).covered && timed() == 2 && !gFrameTimed);
    runTo(gEnv.now + 20 * kMs);
    s.external.waitJobFence({submit(500)}, true, gEnv.now);
    CHECK(timed() == 3);
}

// Low Power bounds both displays' frames, also the ones it makes late; off, the work's own clock again.
static void testLowPower()
{
    boot(60);
    Scene &s = *gScene;
    adreno830_dcvs_set_ceiling(342000);
    show(200, 1000, 0);
    show(1000, 3200, 0);
    CHECK(s.highest == 342000 && s.late[0]);
    lit(s.panel, false);
    show(1000, 0, 7000);
    CHECK(s.highest == 342000);
    adreno830_dcvs_set_ceiling(0);
    lit(s.panel, true);
    show(200, 3200, 0);
    show(1000, 3200, 0);
    std::printf("3.2 Mcycles at 120 Hz after Low Power: %u late of %u, %.0f MHz on average\n", s.late[0], s.shown[0], mhz());
    CHECK(!s.late[0] && s.highest > 342000);
}

// A repaint and an animation after a second of nothing: the first frame in time, no vote left when it is over.
static void testColdStart()
{
    boot(60);
    Scene &s = *gScene;
    s.external.fPlugged = false;
    show(500, 1000, 0);
    for (unsigned i = 0; i < 4; ++i) {
        s.panel.fTimedVblankStamp = 0;   // the tick sleeps and took its stamp with it
        runTo(gEnv.now + 1000 * kMs);
        CHECK(khzNow() == 222000);
        const uint64_t asked = gEnv.now;
        s.panel.waitJobFence({submit(4200)}, true, asked);
        CHECK(gEnv.now - asked < goprefresh::periodNs(120));
    }
    runTo(gEnv.now + 1000 * kMs);
    CHECK(khzNow() == 222000);
    show(1000, 4200, 0);
    std::printf("an animation of 4.2 Mcycles from idle: %u late of %u, %.0f MHz on average\n", s.late[0], s.shown[0], mhz());
    CHECK(s.late[0] == 0);
    const unsigned votes = s.dcvs.stats().votes;
    runTo(gEnv.now + 2000 * kMs);
    CHECK(khzNow() == 222000 && s.dcvs.stats().votes - votes <= 2);
}

int main()
{
    testTwoDisplays();
    testElection();
    testOneAtATime();
    testLowPower();
    testColdStart();
    std::printf("PASS: the GPU's clock for the frames of two displays (%u checks)\n", gChecks);
}
