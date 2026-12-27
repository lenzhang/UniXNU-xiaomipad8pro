// SPDX-License-Identifier: GPL-2.0-or-later
// Run AudioBoard.cpp's storage section against memory-only firmware, FAT,
// /chosen and kernel-thread stand-ins. The include is made by lateaudio_host.sh.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include "PianoFirmware.h"
#include "PianoAudioPd.h"
#include "AudioBoard.h"
#include "AudioPreset.h"
#include "AudioSha256.h"
#include "synthetic_fsm.h"

static unsigned checks;
#define CHECK(x) do {if (!(x)) {std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); std::abort();} ++checks;} while (0)

static pianoaudio::BoardArgs gArgs;
static PianoAudioPd gPd;
static int *gRpcLock;
static int *IOLockAlloc() {static int lock; return &lock;}
static void recordRpc(const char *, int) {}
static void boardRequestFluence() {}
static void piano_audio_log(const char *, ...) {}
#define IOMallocType(t) new t
#define IOFreeType(p,t) delete (p)
#define IOMallocData(n) std::malloc(n)
#define IOFreeData(p,n) std::free(p)
#define OSDynamicCast(t, v) (v)
static int gIODTPlane;
struct OSData {
    uint8_t data[40];
    unsigned getLength() {return sizeof data;}
    const void *getBytesNoCopy() {return data;}
};
struct IORegistryEntry {
    static IORegistryEntry *fromPath(const char *, int) {static IORegistryEntry r; return &r;}
    OSData *getProperty(const char *key) {
        static OSData params = {{24}};
        static OSData re25 = {{16}};
        if (!std::strcmp(key, "piano-spk-prot-pin")) return &params;
        if (!std::strcmp(key, "piano-spk-re25-pin")) return &re25;
        return nullptr;
    }
    void release() {}
};

#define PIANO_AUDIO_SPK_FILES 1
#define PIANO_AUDIO_DOLBY_FILE 1
#define PIANO_AUDIO_MIC_NS_FILE 1
#define PIANO_AUDIO_FLUENCE_FILE 1
#define PIN(id, name) \
    static const PianoFirmwarePin piano_fw_pianoaudio_##id##_pin = {PIANO_FW_PIN_MAGIC_INIT, name, 8, 0, {}}; \
    static const uint8_t *piano_fw_pianoaudio_##id; \
    static const uint64_t piano_fw_pianoaudio_##id##_size = 0
PIN(fs19xx, "fsm");
PIN(spk_prot, "other-params");
PIN(spk_re25, "other-re25");
PIN(spk_dolby, "dolby");
PIN(mic_ns, "ns");
PIN(fluence_pd, "pd");

static uint8_t fsm[1024], dummy[32];
static unsigned fsmBytes, pass, paramsReads, re25Reads, nsReads, moduleReads, dolbyReads, releaseCount;
static const std::thread::id owner = std::this_thread::get_id();
int piano_fw_load(const PianoFirmwarePin *p, const uint8_t *, uint64_t, uint32_t wait, PianoFirmware *out)
{
    CHECK(!wait && (!pass || owner != std::this_thread::get_id()));
    *out = {};
    const char *name = p->path;
    if (!pass) return PIANO_FW_NO_ESP;
    if (!std::strcmp(name, "fsm")) {
        if (pass == 1) return PIANO_FW_NOT_FOUND;
        out->data = fsm;
        out->size = fsmBytes;
        return PIANO_FW_OK;
    }
    if (!std::strcmp(name, "PianoAudio/spk-prot.bin")) {
        CHECK(p->size == 24 && p->flags == PIANO_FW_PRIVATE);
        ++paramsReads;
    } else if (!std::strcmp(name, "PianoAudio/spk-re25.bin")) {
        ++re25Reads;
        CHECK(p->size == 16 && p->flags == PIANO_FW_PRIVATE);
        if (pass < 3) return pass == 1 ? PIANO_FW_SIZE : PIANO_FW_HASH;
    } else if (!std::strcmp(name, "dolby")) ++dolbyReads;
    else if (!std::strcmp(name, "ns")) {
        ++nsReads;
        if (pass < 2) return PIANO_FW_READ;
    } else if (!std::strcmp(name, "pd")) {
        ++moduleReads;
        if (pass < 3) return PIANO_FW_NO_ESP;
    } else CHECK(false); // never mix compiled pins with this unit's pair
    out->data = dummy;
    out->size = p->size;
    return PIANO_FW_OK;
}
void piano_fw_release(PianoFirmware *f) {if (f->data) ++releaseCount; *f = {};}
const char *piano_fw_error(int) {return "mock";}
const char *piano_fw_source(int) {return "mock";}
static int native_ufs_part_find(const char *, uint32_t *, uint64_t *, uint64_t *) {return 1;}
static int native_ufs_part_read(uint32_t, uint64_t, uint32_t, void *) {std::abort();}
int fat_mount(FatVolume *, uint64_t, FatRead, void *) {return 0;}
int audio_preset_load(FatVolume *, const char *, uint8_t *dst, uint32_t, uint32_t *size)
{
    *size = fsmBytes - 1;
    std::memcpy(dst, fsm, *size);
    return AP_OK;
}
const char *audio_preset_load_error(int) {return "mock";}

using thread_t = int;
using wait_result_t = int;
using event_t = void *;
enum {THREAD_UNINT, THREAD_CONTINUE_NULL, THREAD_AWAKENED, KERN_SUCCESS = 0};
static std::thread worker;
static std::mutex lock;
static std::condition_variable event;
static bool readerSignalled;
static std::atomic<unsigned> wakes;
static void thread_wakeup(event_t) {std::lock_guard guard(lock); readerSignalled = true; event.notify_one();}
static void assert_wait(event_t, int) {std::lock_guard guard(lock); readerSignalled = false;}
static void thread_block(int) {std::unique_lock guard(lock); event.wait(guard, [] {return readerSignalled;});}
static void clear_wait(int, int) {}
static int current_thread() {return 1;}
static void thread_deallocate(int) {}
static void IOSleep(unsigned ms) {if (ms != 1) std::abort(); std::this_thread::sleep_for(std::chrono::milliseconds(ms));}
static int kernel_thread_start(void (*fn)(void *, int), void *arg, thread_t *t)
{
    worker = std::thread(fn, arg, 0);
    *t = 1;
    return 0;
}

#include "lateaudio_loader.inc"

int main()
{
    gArgs.level = 10;
    gArgs.wakeOwner = [] {++wakes;};
    fsmBytes = sfsm_build(fsm, sizeof fsm, 1);
    AudioSessionOps ops{};
    static const Fs19xxBus bus{};
    ops.amps.bus = &bus;
    presetLoad(ops);
    calibrationSetup(ops);
    CHECK(!ops.preset && !ops.spk_params && !ops.spk_re25 && !ops.spk_dolby && !ops.mic_ns);
    CHECK(ops.mic_ns_listener == &gPd.listening && !gPd.data);
    startReader(ops);
    CHECK(ops.late && gLate.missing == 31);
    gLate.preset_any = 1;
    for (pass = 1; pass <= 3; ++pass) {
        audio_calibration_tick(&gLate, pass * 130000, pass, 0, 0);
        for (unsigned i = 0; i < 3000 && wakes.load() < pass; ++i) IOSleep(1);
        CHECK(wakes.load() == pass && __atomic_load_n(&gLate.state, __ATOMIC_ACQUIRE) == AudioDelivered);
        audio_calibration_tick(&gLate, pass * 130000 + 1, pass, 0, 0);
        CHECK(gLate.files.spk_dolby && dolbyReads == 1 && paramsReads == 1 && re25Reads == pass);
        if (pass < 3) CHECK(!gLate.files.spk_re25 && !gLate.files.spk_params && !gPd.data);
        if (pass == 1) CHECK(!gLate.files.preset && !gPreset && !gLate.files.mic_ns && !moduleReads);
        if (pass == 2) CHECK(gLate.files.preset && gLate.files.mic_ns && nsReads == 2 && moduleReads == 1);
    }
    CHECK(gLate.files.spk_params && gLate.files.spk_re25 && gPd.data && moduleReads == 2 && nsReads == 2);
    CHECK(gLate.pending == 31 && !gLate.missing);
    calibrationTeardown();
    worker.join();
    CHECK(!gReader && releaseCount == 5 && gModule.fw.data == gPd.data);
    std::printf("PASS lateaudio storage: %u checks\n", checks);
}
