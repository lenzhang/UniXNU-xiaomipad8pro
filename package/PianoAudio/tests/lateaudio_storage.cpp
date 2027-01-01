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
#include <utility>
#include <vector>
#include "PianoFirmware.h"
#include "PianoAudioPd.h"
#include "AudioBoard.h"
#include "AudioPreset.h"
#include "AudioSha256.h"
#include "AudioSpkOwn.h"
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
    unsigned length = sizeof data;
    unsigned getLength() {return length;}
    const void *getBytesNoCopy() {return data;}
};
static bool pinned = true;      // false: a published build, which has no pin of the speakers' files
static const char *serial;      // what the bootloader named this (made-up) tablet
struct IORegistryEntry {
    static IORegistryEntry *fromPath(const char *, int) {static IORegistryEntry r; return &r;}
    OSData *getProperty(const char *key) {
        static OSData params = {{24}};
        static OSData re25 = {{16}};
        static OSData named;
        if (!std::strcmp(key, "piano-hw-serial") && serial) {
            named.length = unsigned(std::strlen(serial)) + 1;
            std::memcpy(named.data, serial, named.length);
            return &named;
        }
        if (!pinned) return nullptr;
        if (!std::strcmp(key, "piano-spk-prot-pin")) return &params;
        if (!std::strcmp(key, "piano-spk-re25-pin")) return &re25;
        return nullptr;
    }
    void release() {}
};

#ifdef PUBLISHED                // build-native-piano-audio.sh without any private file
#define PIANO_AUDIO_SPK_FILES 0
#define PIANO_AUDIO_DOLBY_FILE 0
#define PIANO_AUDIO_MIC_NS_FILE 0
#define PIANO_AUDIO_FLUENCE_FILE 0
#else
#define PIANO_AUDIO_SPK_FILES 1
#define PIANO_AUDIO_DOLBY_FILE 1
#define PIANO_AUDIO_MIC_NS_FILE 1
#define PIANO_AUDIO_FLUENCE_FILE 1
#endif
#define PIN(id, name) \
    [[maybe_unused]] static const PianoFirmwarePin piano_fw_pianoaudio_##id##_pin = {PIANO_FW_PIN_MAGIC_INIT, name, 8, 0, {}}; \
    [[maybe_unused]] static const uint8_t *piano_fw_pianoaudio_##id; \
    [[maybe_unused]] static const uint64_t piano_fw_pianoaudio_##id##_size = 0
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
static const uint8_t *own;
static unsigned ownBytes, ownReads;
static int ownResult;
int piano_fw_read_esp(const char *path, uint32_t most, uint32_t wait, PianoFirmware *out)
{
    CHECK(!pinned && !wait && !std::strcmp(path, "PianoAudio/spk-own.bin") && most == SPK_OWN_MAX);
    *out = {};
    ++ownReads;
    if (ownResult) return ownResult;
    out->data = own;
    out->size = ownBytes;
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

#ifdef PUBLISHED
// A file as tooling/installer/speaker_tuning.py packs it, of made-up bytes.
static std::vector<uint8_t> packed(const char *tablet, unsigned params, unsigned dolby)
{
    std::vector<uint8_t> f(SPK_OWN_HEADER + params + 16 + dolby);
    std::memcpy(f.data(), "PSPKOWN1", 8);
    const uint32_t sizes[4] = {params, 16, dolby, 0};
    std::memcpy(&f[8], sizes, sizeof sizes);
    CHECK(spk_own_mark(tablet, uint32_t(std::strlen(tablet)), &f[24]));
    for (size_t i = SPK_OWN_HEADER; i < f.size(); ++i) f[i] = uint8_t(i * 7);
    return f;
}
static std::vector<uint8_t> sealed(std::vector<uint8_t> f)
{
    uint8_t digest[32];
    audio_sha256(f.data(), uint32_t(f.size()), digest);
    f.insert(f.end(), digest, digest + 32);
    return f;
}
static const char *why;
static SpkOwn parsed;
static bool takes(const std::vector<uint8_t> &f, const uint8_t *mark) {return !spk_own_parse(&parsed, f.data(), uint32_t(f.size()), mark, &why);}

static void form()
{
    uint8_t here[16], there[16];
    CHECK(spk_own_mark("0A1B2C3D", 9, here) && !spk_own_mark("", 1, there) && !spk_own_mark("", 0, there));
    CHECK(!spk_own_mark("123456789012345678901234567890123", 34, there));
    CHECK(spk_own_mark("0a1b2c3d", 8, there) && !std::memcmp(here, there, 16));    // either case, with or without its NUL
    CHECK(spk_own_mark("0a1b2c3e", 9, there) && std::memcmp(here, there, 16));
    const auto raw = packed("0a1b2c3d", 64, 48), good = sealed(raw);
    CHECK(takes(good, here) && !why && parsed.params == &good[40] && parsed.params_bytes == 64 && parsed.re25 == &good[104] &&
          parsed.re25_bytes == 16 && parsed.dolby == &good[120] && parsed.dolby_bytes == 48);
    const auto plain = sealed(packed("0a1b2c3d", 64, 0));
    CHECK(takes(plain, here) && parsed.params && !parsed.dolby && !parsed.dolby_bytes);
    CHECK(takes(good, nullptr));                                                    // a device tree without the serial number
    CHECK(!takes(good, there) && std::strstr(why, "another tablet") && !parsed.params && !parsed.re25 && !parsed.dolby);
    for (size_t i = 0; i < good.size(); ++i) {                                      // one bit anywhere
        auto bad = good;
        bad[i] ^= 1;
        CHECK(!takes(bad, here) && std::strstr(why, "damaged") && !parsed.params);
    }
    for (size_t n = 0; n < good.size(); ++n) CHECK(!takes({good.begin(), good.begin() + long(n)}, here) && !parsed.params);
    CHECK(!takes(std::vector<uint8_t>(SPK_OWN_MAX + 1), here));
    for (const auto &[at, value] : std::vector<std::pair<size_t, uint32_t>>{      // whole, and not of this form
             {0, 0}, {8, 0}, {8, 60}, {8, 68}, {8, 0xfffffff8u}, {12, 12}, {12, 20}, {16, 44}, {16, 52}, {16, 0xfffffffcu}, {20, 1}}) {
        auto bad = raw;
        std::memcpy(&bad[at], &value, 4);
        CHECK(!takes(sealed(bad), here) && std::strstr(why, "another form") && !parsed.params);
    }
}

// A published build as it starts: the storage is there at once (ATONCE) or comes later, and the file is as FIRST leaves it.
static void start(const std::vector<uint8_t> &file, int result, bool atOnce, bool params, bool dolby, const char *reason)
{
    gLate = {};
    gStopReader = 0;
    wakes = 0;
    ownReads = releaseCount = 0;
    own = file.data();
    ownBytes = unsigned(file.size());
    ownResult = atOnce ? result : PIANO_FW_NO_ESP;
    AudioSessionOps ops{};
    calibrationSetup(ops);
    const AudioSessionOps *got = &ops;
    if (atOnce) CHECK(!gLate.missing && ownReads == 1);
    else {
        CHECK(!ops.spk_params && !ops.spk_re25 && !ops.spk_dolby && ops.spk_why && gLate.missing == (AudioProtectionFiles | AudioDolbyFile));
        startReader(ops);
        CHECK(ops.late);
        for (unsigned turn = 1; turn <= 3; ++turn) {                                // read error, then the file
            ownResult = turn == 1 ? PIANO_FW_NO_ESP : turn == 2 ? PIANO_FW_READ : result;
            audio_calibration_tick(&gLate, turn * 130000, turn, 0, 0);
            for (unsigned i = 0; i < 3000 && __atomic_load_n(&gLate.state, __ATOMIC_ACQUIRE) != AudioDelivered; ++i) IOSleep(1);
            CHECK(__atomic_load_n(&gLate.state, __ATOMIC_ACQUIRE) == AudioDelivered);
            audio_calibration_tick(&gLate, turn * 130000 + 1, turn, 0, 0);
            if (turn < 3) CHECK(gLate.missing == (AudioProtectionFiles | AudioDolbyFile) && !gLate.pending && !gLate.files.spk_params);
        }
        CHECK(!gLate.missing && gLate.pending == (AudioProtectionFiles | AudioDolbyFile) && ownReads == 4);
        got = &gLate.files;
    }
    CHECK(!!got->spk_params == params && !!got->spk_re25 == params && !!got->spk_dolby == dolby);
    CHECK(params ? !got->spk_why : got->spk_why && std::strstr(got->spk_why, reason));
    CHECK(dolby ? !got->spk_dolby_why : got->spk_dolby_why && std::strstr(got->spk_dolby_why, reason));
    calibrationTeardown();
    if (worker.joinable()) worker.join();
    CHECK(!gOwn.data && releaseCount == (result ? 0 : 1));
}

int main()
{
    pinned = false;
    serial = "0a1b2c3d";
    gArgs.level = 10;
    gArgs.wakeOwner = [] {++wakes;};
    form();
    const auto good = sealed(packed("0A1B2C3D", 64, 48)), plain = sealed(packed("0a1b2c3d", 64, 0)), other = sealed(packed("0a1b2c3e", 64, 48));
    auto bad = good;
    bad[50] ^= 4;
    for (bool atOnce : {true, false}) {
        start(good, PIANO_FW_OK, atOnce, true, true, "");
        start(plain, PIANO_FW_OK, atOnce, true, false, "no Dolby");
        start(other, PIANO_FW_OK, atOnce, false, false, "another tablet");
        start(bad, PIANO_FW_OK, atOnce, false, false, "damaged");
        start(good, PIANO_FW_NOT_FOUND, atOnce, false, false, "on the EFI partition");
        start(good, PIANO_FW_SIZE, atOnce, false, false, "cannot be read");
    }
    serial = nullptr;
    start(good, PIANO_FW_OK, true, true, true, "");
    pinned = true;                                                                  // a pack's pins come before the file
    gLate = {};
    gStopReader = 0;
    ownReads = 0;
    AudioSessionOps ops{};
    calibrationSetup(ops);
    CHECK(!gOwnWanted && !ownReads && gLate.missing == AudioProtectionFiles && !ops.spk_params);
    std::printf("PASS speaker file of the tablet's own: %u checks\n", checks);
}
#else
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
#endif
