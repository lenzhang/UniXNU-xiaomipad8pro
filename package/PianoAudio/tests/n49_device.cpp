// SPDX-License-Identifier: GPL-2.0-or-later
// Compile the real StartIO, StopIO, ready and pull methods over host memory.
#include "AudioPcm.h"
#include "AudioPeriod.h"
#include "AudioTiming.h"
#include "AudioIoClients.h"
#include <cassert>
#include <initializer_list>
#include <new>
#include <cstring>
#include <cstdlib>
#include <cstdio>
using TimingProfile = PianoAudioTiming;
static const TimingProfile &timingProfile(unsigned mode) { return *piano_audio_timing_profile(mode); }
static unsigned selectedTimingMode() { return 0; }
static uint64_t absolute(uint64_t frames) { return piano_audio_frames_to_ns(frames) / 1000; }
static uint64_t piano_audio_dev_periods, piano_audio_dev_played;
PianoOutputCounts piano_audio_dev_output;
struct EngineStatus { uint64_t sampleTime, hostTime, seed, reserved, writeEnd; };
struct Memory {
    int16_t samples[PIANO_AUDIO_RING_FRAMES * 2];
    void *getBytesNoCopy() { return samples; }
    size_t getLength() const { return sizeof samples; }
};
enum { OutputChannels = 2, kIOReturnSuccess = 0, kIOReturnNotOpen, kIOReturnNoDevice, kIOReturnNotReady,
       kIOReturnNoResources, KERN_SUCCESS, THREAD_UNINT, THREAD_TIMED_OUT, kMillisecondScale };
using IOReturn = int;
using thread_t = int;
static bool gDeviceSleep, kOSBooleanFalse = false, kOSBooleanTrue = true;
static void IOLockLock(bool *l) { assert(!*l); *l = true; }
static void IOLockUnlock(bool *l) { assert(*l); *l = false; }
static void IOLockWakeup(bool *, void *, bool) {}
static void IOLockSleep(bool *, void *, int) { std::abort(); }
static void clock_interval_to_deadline(uint32_t ms, int, uint64_t *deadline) { *deadline = ms; }
static void (*reply)();
static int IOLockSleepDeadline(bool *l, void *, uint64_t deadline, int) {
    assert(deadline == 2000);
    IOLockUnlock(l);
    if (reply) reply();
    IOLockLock(l);
    return reply ? 0 : THREAD_TIMED_OUT;
}
static int kernel_thread_start_priority(int, void *, int, thread_t *) { std::abort(); }
static void thread_deallocate(int) {}
static uint64_t mach_absolute_time() { std::abort(); }
static void IOLog(const char *, ...) {}
struct PianoAudioDevice {
    Memory storage, *ring = &storage;
    EngineStatus data;
    bool busy = false, *lock = &busy;
    unsigned seed = 0, timingMode = 0;
    const uint32_t *outputEpoch;
    PianoOutputClock paced{};
    int64_t lag = 0;
    uint64_t wrapTicks = absolute(PIANO_AUDIO_ZERO_TIME_PERIOD), stepTicks = PIANO_OUTPUT_STEP_NS / 1000, startTime;
    bool isInput = false, isDisplay = false, running = false, stopping = false, gone = false;
    bool powerParked = false, engineExited = false, reanchor = false, requested = false;
    int startResult = 0, engineMain = 0;
    PianoAudioIoClients clients;
    PianoAudioIoClient *starting = nullptr;
    EngineStatus *status() { return &data; }
    bool parked() const { return gDeviceSleep; }
    unsigned channels() const { return 2; }
    void transportRun(bool on) { requested = on; }
    void setProperty(const char *, bool) {}
    void outputReady(uint32_t, uint64_t);
    void outputStopped(uint32_t);
    uint32_t pullOutput(uint32_t, int16_t *, uint32_t, uint64_t);
    IOReturn startIO(PianoAudioIoClient &);
    void stopIO(PianoAudioIoClient &, bool);
    void stopEngine();
};
#include "device.inc"

static PianoAudioDevice dev;
static PianoAudioIoClient client;
static void start()
{
    dev.outputReady(*dev.outputEpoch, 10000);
    // A loss after ready but before the StartIO waiter runs belongs to
    // the running session. It must not undo an already delivered answer.
    dev.outputStopped(*dev.outputEpoch);
}
extern "C" void bind_test_device(PianoOutputSink *sink, const uint32_t *epoch)
{
    dev.outputEpoch = epoch;
    assert(dev.startIO(client) == kIOReturnNotReady && !dev.requested);
    reply = [] { dev.outputStopped(*dev.outputEpoch); };
    assert(dev.startIO(client) == kIOReturnNotReady && !dev.clients.count);
    reply = [] { dev.stopIO(client, false); };
    assert(dev.startIO(client) == kIOReturnNotReady && !dev.requested);
    reply = start;
    assert(dev.startIO(client) == kIOReturnSuccess && dev.requested && dev.clients.count == 1);
    PianoAudioIoClient other;
    assert(dev.startIO(other) == kIOReturnSuccess && dev.clients.count == 2);
    dev.stopIO(other, true);
    assert(dev.running && dev.clients.count == 1);
    sink->context = &dev;
    sink->ready = [](void *, uint32_t e, uint64_t h) {
        const auto seed = dev.seed;
        dev.outputReady(e - 1, h);
        assert(dev.seed == seed);
        dev.outputReady(e, h);
        assert(dev.seed == seed + 1 && dev.data.hostTime == h && !dev.data.sampleTime);
    };
    sink->stopped = [](void *, uint32_t e) { dev.outputStopped(e); };
    sink->pull = [](void *, uint32_t e, int16_t *b, uint32_t n, uint64_t h) {
        const auto before = dev.data;
        const auto pos = (dev.paced.done % PIANO_AUDIO_RING_FRAMES) * 2;
        auto *samples = dev.storage.samples + pos;
        for (unsigned i = 0; i < 2*n; i++) samples[i] = (i & 32) ? 4000 : -4000;
        assert(!dev.pullOutput(e - 1, b, n, h));
        const auto got = dev.pullOutput(e, b, n, h);
        assert(got == n && b[0] == -4000 && b[32] == 4000);
        for (unsigned i = 0; i < 2*n; i++) assert(!samples[i]);
        if (before.sampleTime != dev.data.sampleTime) {
            assert(dev.data.sampleTime == before.sampleTime + PIANO_AUDIO_ZERO_TIME_PERIOD);
            const auto delta = dev.data.hostTime - before.hostTime;
            assert(delta >= dev.wrapTicks - dev.stepTicks && delta <= dev.wrapTicks + dev.stepTicks);
        } else assert(before.hostTime == dev.data.hostTime);
        return got;
    };
}
// One minute of the real pullOutput at a time: the DSP plays four queued periods of 10 ms, its owner refills them and once stays away
// for stall_ms, the HAL writes `buffer` frames at a time along the published line, hal_late_ms after it should. Each frame carries its
// number. Returns the torn periods, without the refill that ends the stall. In the 250 ms after it up to four more may be silent (a
// stall longer than the ring: that refill took, and cleared, what the HAL had written there since); they are in `*after`.
static unsigned torn(unsigned stall_ms, unsigned buffer, unsigned hal_late_ms, unsigned *after = nullptr)
{
    static PianoAudioDevice d;
    static const uint32_t epoch = 7;
    new (&d) PianoAudioDevice{};   // in place: its pointers are to itself
    d.outputEpoch = &epoch;
    d.running = true;
    piano_audio_dev_output = {};
    d.outputReady(epoch, 0);
    uint64_t next = 10000, received = 0, written = 0;
    unsigned queued = 4, back = 0, bad = 0, settle = 0, soon = 0;
    const uint64_t stall = 2000000, resumed = stall + uint64_t(stall_ms) * 1000;
    uint32_t expect = 1;
    auto *ring = reinterpret_cast<uint32_t *>(d.storage.samples);
    for (uint64_t now = 100; now < 60000000; now += 100) {
        if (queued && now >= next) {
            --queued; ++back; received = now; next += 10000;
        }
        for (;;) {   // frame `written` is due one safety offset before its time
            const int64_t due = int64_t(d.data.hostTime) + (int64_t(written) - int64_t(d.data.sampleTime) - int64_t(PIANO_AUDIO_SAFETY_FRAMES)) * 1000 / 48;
            if (int64_t(now) < due + int64_t(hal_late_ms) * 1000) break;
            for (unsigned i = 0; i < buffer; ++i) ring[(written + i) % PIANO_AUDIO_RING_FRAMES] = uint32_t(written + i + 1);
            written += buffer;
        }
        if (!back || (now >= stall && now < resumed)) continue;
        if (!queued) {next = now + 10000; settle = 5;}
        for (; back; --back, ++queued) {
            uint32_t got[480];
            assert(d.pullOutput(epoch, reinterpret_cast<int16_t *>(got), 480, received) == 480);
            unsigned wrong = 0;
            for (uint32_t v : got) {wrong += v != expect; expect = v ? v + 1 : expect + 1;}
            if (settle) --settle;
            else if (now > 100000) (stall_ms > 130 && now >= resumed && now < resumed + 250000 ? soon : bad) += wrong != 0;
        }
    }
    if (after) *after = soon;
    return bad;
}
static void stalls()
{
    const auto &n = piano_audio_dev_output;
    for (unsigned buffer : {256u, 512u, 1024u, 2048u}) {
        assert(!torn(0, buffer, 0) && !n.clock_gaps && !n.catch_ups && !n.hal_late_periods && !n.lag_max_ticks);
        assert(!torn(0, buffer, 8) && !n.hal_late_periods);
        assert(!torn(25, buffer, 0) && !n.clock_gaps && !n.catch_ups);          // the queue held
        assert(!torn(60, buffer, 0) && n.clock_gaps == 1 && !n.catch_ups);      // a short silence, nothing after it
        for (unsigned ms : {100u, 180u, 240u, 320u, 430u}) {
            unsigned after = 0;
            assert(!torn(ms, buffer, 0, &after) && after <= 4);                  // was seconds of torn sound, up to a minute later
            assert(n.catch_ups == 1 && n.clock_gaps && n.passed_frames % 480 == 0 && n.passed_frames / 48 + 90 > ms && n.passed_frames / 48 < ms);
        }
    }
    assert(torn(0, 512, 13) > 100 && n.hal_late_periods > 100 && n.hal_late_frames && !n.clock_gaps);   // the app's side
    std::puts("stalls: PASS (4 buffer sizes, 7 stalls, a late HAL)");
}

extern "C" void check_test_device(unsigned ready, unsigned periods)
{
    stalls();
    assert(dev.seed == 1 + ready && dev.paced.done == periods * PIANO_AUDIO_PERIOD_FRAMES && dev.data.sampleTime);
    dev.stopIO(client, true);
    assert(!dev.requested && !dev.running && !dev.clients.count);
}
