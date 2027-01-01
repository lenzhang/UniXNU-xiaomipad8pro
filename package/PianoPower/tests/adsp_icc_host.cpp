// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../AdspIcc.h"
#include "../AdspHealth.h"
#include "../AdspTrace.h"
#include "../PianoMca.h"
#include "../QcomGlink.h"
#include <chrono>
#include <mutex>
#include <semaphore>
#include <thread>
#include "../PianoAdsp.h"
#include "../QcomMdt.h"
#include "../QcomRpmh.h"
#include "../Sm8750Scm.h"
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

static void put(uint8_t *at, uint32_t value, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i)
        at[i] = uint8_t(value >> (8 * i));
}

static std::unique_ptr<Sm8750CmdDb> fixture(uint32_t unit)
{
    auto db = std::make_unique<Sm8750CmdDb>();
    db->bytes = Sm8750CmdDbBytes;
    auto *p = db->snapshot;
    put(p + 4, Sm8750CmdDbMagic, 4);
    put(p + 8, Sm8750CmdDbSlaveBcm, 2);
    put(p + 12, 7 * 24, 2);
    put(p + 14, 7, 2);
    constexpr const char *names[] = {"LP0", "CE0", "SN3", "SN0", "SH1", "SH0", "MC0"};
    constexpr unsigned vcd[] = {2, 4, 1, 1, 3, 3, 0};
    for (unsigned i = 0; i < 7; ++i) {
        auto *entry = p + Sm8750CmdDbDataOffset + 24 * i;
        std::memcpy(entry, names[i], 3);
        put(entry + 16, 0x50000 + 4 * i, 4);
        put(entry + 20, 8, 2);
        put(entry + 22, 8 * i, 2);
        auto *aux = p + Sm8750CmdDbDataOffset + 7 * 24 + 8 * i;
        put(aux, unit, 4);
        put(aux + 4, 16, 2);
        put(aux + 6, vcd[i], 1);
    }
    return db;
}

static void testVoteWords()
{
    adspicc::Vote vote;
    auto db = fixture(UINT32_MAX); // Keep x and y below saturation to check width, channels and both paths.
    assert(adspicc::build(*db, vote) == 0);
    constexpr unsigned order[] = {6, 2, 3, 0, 4, 5, 1};
    constexpr uint32_t expected[] = {
        0x61f40fa0, 0x20fa03e8, 0x60fa03e8, 0x60fa03e8, 0x20000001, 0x607cc3e8, 0x61f407d0,
    };
    assert(vote.request.count == 7 && vote.request.wait_mask == 0x6d && vote.maskVotes == 0x10);
    for (unsigned i = 0; i < 7; ++i) {
        assert(!std::strcmp(vote.names[i], adspicc::kPathBcms[order[i]].name));
        assert(vote.request.cmd[i].addr == 0x50000 + 4 * order[i]);
        assert(vote.request.cmd[i].data == expected[i]);
    }

    db = fixture(4800000);
    assert(adspicc::build(*db, vote) == 0);
    for (unsigned i = 0; i < 7; ++i) {
        const uint32_t word = vote.request.cmd[i].data;
        assert((word & 0x3fffffffu) == (i == 4 ? 0x20000001u : 0x2fffffffu));
    }

    auto *snapshot = db->snapshot;
    snapshot[Sm8750CmdDbDataOffset + 24 * 6] = 'X'; // Missing MC0, before any write.
    assert(adspicc::build(*db, vote) == Sm8750RpmhNotFound);
    db = fixture(0);
    assert(adspicc::build(*db, vote) == Sm8750RpmhCorrupt);

    std::puts("PASS: ADSP ICC path values and command database validation");
}

namespace {
constexpr uint64_t kCmdDb = 0x81c60000, kCmdDbSize = Sm8750CmdDbBytes;
constexpr uint32_t kPasAdsp = 1, kPasDtb = 36;
constexpr uint32_t kIrqStatus = Sm8750RpmhTcsBase + 4, kIrqClear = Sm8750RpmhTcsBase + 8;
constexpr uint32_t kControl = Sm8750RpmhTcsBase + 0x24, kStatus = Sm8750RpmhTcsBase + 0x28;
constexpr uint32_t kCmdEnable = Sm8750RpmhTcsBase + 0x2c;

struct Window { const uint8_t *db = nullptr; };
struct Image { QcomMdtImage mdt{}; };
struct { uint32_t stop = 0, loadFirst = 0; } gKnobs;
int gStage, gCurrent;
int64_t gScmX0;
uint64_t gScmX1;
Window gRsc;
Sm8750Scm gScm;

struct Fixture {
    std::vector<std::string> events;
    std::unique_ptr<Sm8750CmdDb> db = fixture(UINT32_MAX);
    uint32_t regs[(Sm8750RpmhTcsBase + Sm8750RpmhActiveTcs * Sm8750RpmhTcsStride) / 4]{};
    int bootArg = -1;
    unsigned reads = 0, writes = 0, maps = 0;
    bool failPas = false;
};
Fixture *host;

bool PE_parse_boot_argn(const char *name, uint32_t *value, size_t size)
{
    assert(std::strcmp(name, "piano-adsp-icc") == 0 && size == sizeof *value);
    if (host->bootArg < 0) return false;
    *value = static_cast<uint32_t>(host->bootArg);
    return true;
}

void IOLog(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    const int length = std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    assert(length >= 0 && static_cast<size_t>(length) < sizeof line);
    static std::mutex logLock;
    std::lock_guard guard(logLock);
    host->events.emplace_back(line);
}

void *IOMallocData(size_t bytes) { return std::malloc(bytes); }
void IOFreeData(void *buffer, size_t) { std::free(buffer); }
// Each proxy gets one release request at startup exit. One rail is still busy until the next timed wait.
using kern_return_t = int;
constexpr int KERN_OPERATION_TIMED_OUT = 49, KERN_RESOURCE_SHORTAGE = 6;
QcomRpmhResource gCx, gMx;
constexpr uint32_t cxAddr = 0x30000, mxAddr = 0x30010;
uint32_t busyRail, releases[2];
thread_local uint32_t elapsed;
std::thread worker;
unsigned launchFailures;
uint32_t workerMs;
int installResult[2];
bool held[2];

// The GPU owns DRV-2 for 500 ms beginning at the one-second retry deadline.
// Synchronize on contention so the test cannot pass by running the retry late.
using Clock = std::chrono::steady_clock;
struct Foldback {
    std::mutex drv2;
    std::binary_semaphore locked{0}, retryDue{0}, contended{0}, hold{0};
    std::thread gpu;
    Clock::time_point folded, sent, unlocked;
    bool waited = false;
};
Foldback *fold;

int piano_rpmh_proxy_arc(uint32_t addr, uint32_t level)
{
    assert(addr == cxAddr || addr == mxAddr);
    const unsigned i = addr == mxAddr;
    if (level != UINT32_MAX) {
        assert(level == 1);
        held[i] = installResult[i] != KERN_RESOURCE_SHORTAGE;
        return installResult[i];
    }
    ++releases[i];
    assert(held[i] && releases[i] <= 2);
    if (addr == busyRail && !elapsed) return KERN_RESOURCE_SHORTAGE;
    if (fold && addr == busyRail) {
        assert(elapsed == 1000 && !fold->drv2.try_lock());
        fold->hold.release();
        fold->contended.release();
        std::lock_guard guard(fold->drv2);
        fold->waited = true;
    }
    held[i] = false;
    return 0;
}

// Advance the independent thread clocks to the same deadline without a real one-second sleep.
void IOSleep(unsigned ms)
{
    elapsed += ms;
    assert(elapsed <= 5000);
    if (fold) {
        assert(ms == 1000);
        assert(fold->retryDue.try_acquire_for(std::chrono::seconds(5)));
    }
}
// The pre-fix transport can be run against this same fixture without the worker adapters.
using thread_t = std::thread *;
using wait_result_t = int;
constexpr int KERN_SUCCESS = 0;
[[maybe_unused]] std::thread::id current_thread() { return std::this_thread::get_id(); }
[[maybe_unused]] void thread_set_thread_name(std::thread::id, const char *) {}
[[maybe_unused]] void thread_deallocate(thread_t thread) { assert(thread == &worker); }
[[maybe_unused]] int kernel_thread_start(void (*entry)(void *, wait_result_t), void *arg, thread_t *out)
{
    if (launchFailures) {
        --launchFailures;
        return KERN_RESOURCE_SHORTAGE;
    }
    assert(!worker.joinable());
    *out = &worker;
    worker = std::thread([=] {
        entry(arg, 0);
        workerMs = elapsed;
    });
    return KERN_SUCCESS;
}
uint64_t nowMs() { return elapsed; }
constexpr uint32_t kPasSoccp = 51, kFatal = 1;
uint32_t gSoccpBits;
bool gSoccpWatch;
int startImage(Image &, const char *, uint32_t, uint64_t, uint64_t, int) { return host->failPas ? -1 : 0; }
void release(Image &) {}
uint32_t piano_soccp_dstate() { return 8; } // D3
uint32_t serviceSoccpSmp2p(int) { return 0; }
uint32_t gSliceMs;
constexpr uint32_t kSteadySliceMs = 20, kItemGlinkRx = 480;
namespace pianodark { constexpr unsigned kSlotAdsp = 0; }
void adspDarkChanged() {}
struct { void start(unsigned, void (*)(), void *) {} } gDarkAdsp;

using IOLock = std::mutex;
IOLock clientMutex, offerMutex, *gOfferLock = &offerMutex;
IOLock *clientLock() { return &clientMutex; }
void IOLockLock(IOLock *lock) { lock->lock(); }
void IOLockUnlock(IOLock *lock) { lock->unlock(); }
using event_t = void *;
void thread_wakeup(event_t) {}
uint32_t gPending, gWatching;
PianoMcaOfferWatch gOffer;
PianoAdspChannel *gOfferChannel;
struct { uint64_t offerAt, zeroAt; } gTimes;
bool gGlinkStarted, gTraceEnabled;
QcomGlink gGlink;
AdspLinkTrack gLinkTrack;
char gText[96];
struct ObserveWrite { ~ObserveWrite() {} };
void serviceSmp2p() {}
void watchSoccp() {}
void applyClients() {}
void linkChanged() {}
void note(const char *, const char *) {}
void piano_qrtr_poll() {}
void replySent(PianoAdspChannel *, const uint8_t *, uint32_t) {}
volatile uint8_t *item(uint32_t, uint32_t *) { return nullptr; }
struct SteadyWait {};
uint32_t waitEvents(uint32_t ms);
void IODelay(unsigned) {}
uint64_t nowUs(void *) { return 0; }
void probeCarveout(const char *, uint64_t) {}
int prepareMetadata(Image &, uint64_t *phys) { *phys = 0x1000; return 0; }
int loadSegments(Image &, uint64_t, uint64_t) { return 0; }

bool mapWindow(Window &window, uint64_t base, uint64_t bytes)
{
    assert(base == kCmdDb && bytes == kCmdDbSize);
    ++host->maps;
    window.db = host->db ? host->db->snapshot : nullptr;
    return window.db != nullptr;
}
void unmap(Window &window) { window = {}; }

uint32_t rd(const Window &window, uint32_t offset)
{
    assert(offset % 4 == 0);
    if (!window.db) {
        assert(&window == &gRsc && offset < sizeof host->regs);
        return host->regs[offset / 4];
    }
    assert(offset < kCmdDbSize);
    uint32_t value;
    std::memcpy(&value, window.db + offset, sizeof value);
    return value;
}

void wr(const Window &window, uint32_t offset, uint32_t value)
{
    assert(&window == &gRsc && offset % 4 == 0 && offset < sizeof host->regs);
    host->regs[offset / 4] = value;
    if (offset == kIrqClear) host->regs[kIrqStatus / 4] &= ~value;
    if (offset != kControl || !(value & Sm8750RpmhAmcTrigger)) return;
    const uint32_t count = host->regs[kCmdEnable / 4];
    if (count == 1) {
        ++host->reads;
    } else {
        assert(count == (1u << adspicc::kCount) - 1);
        ++host->writes;
        host->events.emplace_back("RSC: seven BCM writes triggered");
    }
    host->regs[kIrqStatus / 4] |= 1;
}

int smc(void *, uint64_t regs[8])
{
    if (regs[0] == SM8750_SCM_PAS_AUTH_AND_RESET) {
        assert(regs[2] == kPasAdsp || regs[2] == kPasDtb);
        host->events.emplace_back(regs[2] == kPasAdsp ? "SMC: DSP reset" : "SMC: DTB reset");
        regs[1] = host->failPas ? 1 : 0;
    } else {
        assert(regs[0] == SM8750_SCM_PAS_INIT_IMAGE || regs[0] == SM8750_SCM_PAS_MEM_SETUP);
        regs[1] = 0;
    }
    regs[0] = 0;
    return 0;
}

// PianoDdrGears.h: the gears this tablet must not use are judged by their own tests; here every gear is allowed.
void pianoDdrGears(uint32_t, uint32_t, uint16_t) {}

#include "AdspPasSource.inc"

uint32_t waitEvents(uint32_t ms)
{
    if (gPending) return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (fold && !elapsed) {
        assert(ms >= 1000);
        elapsed = 1000;
        fold->gpu = std::thread([] {
            std::lock_guard guard(fold->drv2);
            fold->locked.release();
            assert(fold->hold.try_acquire_for(std::chrono::seconds(5)));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            fold->unlocked = Clock::now();
        });
        fold->locked.acquire();
        // A 9 V / 3 A request no longer fits the source's 2.95 A APDO.
        piano_mca_watch_set(&gOffer, (9000u / 20) << 16 | 3000u / 50);
        uint8_t request[PIANO_MCA_REQUEST_BYTES], reply[PIANO_MCA_RESPONSE_BYTES]{};
        assert(piano_mca_watch_next(&gOffer, elapsed, request) == sizeof request);
        assert(atr32(request + 12) == PIANO_MCA_PDOS);
        std::memcpy(reply, request, 16);
        std::memcpy(reply + 20, request + 16, 4);
        put(reply + 24, 5000, 4);
        put(reply + 28, 11000, 4);
        put(reply + 32, 2950, 4);
        fold->folded = Clock::now();
        assert(piano_mca_watch_receive(&gOffer, reply, sizeof reply) && gOffer.folded);
        fold->retryDue.release();
        if (worker.joinable()) assert(fold->contended.try_acquire_for(std::chrono::seconds(5)));
        gWatching = 1;
        return kEvGlink;
    }
    if (ms > 5000 || fold) throw SteadyWait{};
    IOSleep(ms);
    return 0;
}

void setupRails(Fixture &state)
{
    // Two ARC resources, each with levels 0 and 1.
    auto *db = state.db->snapshot;
    put(db + 8, Sm8750CmdDbSlaveArc, 2);
    put(db + 12, 48, 2);
    put(db + 14, 2, 2);
    for (unsigned i = 0; i < 2; ++i) {
        auto *entry = db + Sm8750CmdDbDataOffset + i * 24;
        std::memcpy(entry, i ? "mx.lvl" : "cx.lvl", 7);
        put(entry + 16, i ? mxAddr : cxAddr, 4);
        put(entry + 20, 4, 2);
        put(entry + 22, 4 * i, 2);
        put(db + Sm8750CmdDbDataOffset + 48 + 4 * i, 0x10000, 4);
    }
}

void testFoldback()
{
    Fixture state;
    host = &state;
    setupRails(state);
    PianoMca mcaState;
    piano_mca_init(&mcaState, 1, 1);
    Foldback run;
    fold = &run;
    busyRail = cxAddr;
    elapsed = releases[0] = releases[1] = 0;
    installResult[0] = installResult[1] = 0;
    static Message queue[kQueue];
    uint8_t fifo[1024]{};
    uint32_t head = 0, tail = 0, rxHead = 0, rxTail = 0;
    qcom_glink_init(&gGlink, {&head, &tail, fifo, sizeof fifo}, {&rxHead, &rxTail, nullptr, 0}, [](void *) {
        fold->sent = Clock::now();
    }, nullptr);
    gGlinkStarted = gGlink.version_sent = gGlink.version_agreed = true;
    auto &remote = gGlink.channel[0];
    remote.up = remote.lcid = 1;
    remote.remote[0] = {7, PIANO_MCA_REQUEST_BYTES, 1, 0};
    gClientLock = clientLock();
    gClientCount = 1;
    gOfferChannel = &gClients[0];
    gOfferChannel->glink = &remote;
    gOfferChannel->queue = queue;
    try { runSoccpThread(true); } catch (SteadyWait &) {}
    if (worker.joinable()) worker.join();
    run.gpu.join();
    assert(run.waited && releases[0] == 2 && releases[1] == 1 && !held[0] && !held[1]);
    assert(head == ((16 + PIANO_MCA_REQUEST_BYTES + 7) & ~7u) && !gOfferChannel->count);
    assert(atr16(fifo) == QCOM_GLINK_TX_DATA && atr16(fifo + 2) == 1 && atr32(fifo + 4) == 7);
    assert(atr32(fifo + 8) == PIANO_MCA_REQUEST_BYTES && !atr32(fifo + 12));
    const uint8_t *mca = fifo + 16;
    assert(atr32(mca) == PIANO_MCA_OWNER && atr32(mca + 8) == PIANO_MCA_OP_WRITE);
    assert(atr32(mca + 12) == PIANO_MCA_ICL && atr32(mca + 16) == gOffer.pending && !atr32(mca + 20));
    const auto latency = run.sent - run.folded;
    std::fprintf(stderr, "Foldback to GLINK TX_DATA (0 mA), DRV-2 held 500 ms: %.3f ms\n",
                 std::chrono::duration<double, std::milli>(latency).count());
    assert(run.sent >= run.folded && latency < std::chrono::milliseconds(200));
    assert(run.sent < run.unlocked);
    fold = nullptr;
    gGlink = {};
    gGlinkStarted = false;
    gWatching = gClientCount = 0;
    gOffer = {};
    gClients[0] = {};
}

void testSoccpRelease()
{
    for (bool dsp : {false, true}) {
        for (uint32_t addr : {cxAddr, mxAddr, 0u}) {
            Fixture state;
            host = &state;
            setupRails(state);
            state.failPas = addr == mxAddr;
            gSoccpWatch = false;
            busyRail = addr;
            installResult[0] = addr ? 0 : KERN_RESOURCE_SHORTAGE;
            installResult[1] = addr ? 0 : KERN_OPERATION_TIMED_OUT;
            elapsed = releases[0] = releases[1] = 0;
            const bool shortage = dsp && addr == mxAddr;
            launchFailures = shortage;
            try { runSoccpThread(dsp); } catch (SteadyWait &) { assert(dsp); }
            assert(worker.joinable() == dsp && !launchFailures);
            if (dsp) worker.join();
            assert(gSoccpWatch == !state.failPas);
            if (shortage) assert(elapsed == 1000);
            assert(!held[0] && !held[1] && !gCx.address && !gMx.address);
            if (addr) {
                assert(releases[0] == 1u + (addr == cxAddr) && releases[1] == 1u + (addr == mxAddr));
                assert((dsp ? workerMs : elapsed) == 1000);
            } else {
                assert(!releases[0] && releases[1] == 1 && !(dsp ? workerMs : elapsed));
            }
        }
    }
    std::puts("PASS: SoCCP retries only the busy proxy after a one-shot release, with or without the DSP");
}

size_t position(std::string_view prefix)
{
    const auto &events = host->events;
    return static_cast<size_t>(std::find_if(events.begin(), events.end(),
        [prefix](const std::string &line) { return line.starts_with(prefix); }) - events.begin());
}

void testPas(const char *test, int bootArg, int stop, bool dtb, int voteError, bool failPas = false)
{
    Fixture state;
    host = &state;
    state.bootArg = bootArg;
    state.failPas = failPas;
    if (voteError == -ENXIO) state.db.reset();
    state.regs[0] = 0x30800;
    state.regs[0xc / 4] = (7u << 12) | (16u << 27);
    state.regs[kStatus / 4] = voteError == Sm8750RpmhBusy ? 0 : 1;
    gKnobs.stop = static_cast<uint32_t>(stop);
    const Sm8750ScmOps ops{nullptr, smc, nowUs, [](void *, uint32_t) {}, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    Sm8750ScmInit(&gScm, &ops);
    Image image;
    image.mdt.relocatable = 1;
    image.mdt.min_address = 0x1000;
    image.mdt.max_address = 0x2000;
    const int rc = startImageHeld(image, dtb ? "DTB" : "DSP", dtb ? kPasDtb : kPasAdsp, 0x1000, 0x1000,
                                  dtb ? PianoAdspDtbMeta : PianoAdspMeta);
    const size_t missing = state.events.size();
    const size_t decision = position("PianoPower: adsp: ICC before DSP PAS step 17:");
    const size_t result = position("PianoPower: adsp: ICC rproc_ddr/crypto_ddr");
    const size_t begin = position("PianoPower: adsp: step 17 (DSP PAS auth_and_reset): begin: DSP");
    const size_t reset = position("SMC: DSP reset");
    const size_t done = position("PianoPower: adsp: step 17 done:");
    const bool voted = !stop && !dtb && bootArg != 0;
    assert(state.maps == unsigned(voted));
    assert(state.writes == unsigned(voted && !voteError));
    assert(state.reads == (voted && !voteError ? adspicc::kCount : 0));
    if (stop || dtb) {
        assert(decision == missing && result == missing && begin == missing && reset == missing && done == missing);
        assert(rc == (stop ? 1 : 0));
        assert((position("SMC: DTB reset") < missing) == dtb);
        assert((position("PianoPower: adsp: step 17 (DSP PAS auth_and_reset) not started:") < missing) == bool(stop));
    } else {
        assert(decision < begin && begin < reset && reset < missing);
        assert(rc == (failPas ? -3 : 0));
        assert(failPas ? done == missing : reset < done && done < missing);
        const std::string source = bootArg < 0 ? "1 (default), voting" :
            (bootArg == 0 ? "0 (boot arg), skipped" : "1 (boot arg), voting");
        assert(state.events[decision] == "PianoPower: adsp: ICC before DSP PAS step 17: piano-adsp-icc=" + source + "\n");
        if (voted) {
            assert(decision < result && result < begin);
            const auto &line = state.events[result];
            assert(line.find("rc=" + std::to_string(voteError) + " RSC step=") != std::string::npos);
            if (!voteError) {
                const size_t trigger = position("RSC: seven BCM writes triggered");
                assert(decision < trigger && trigger < result && line.find(" MC0=0x") != std::string::npos);
            }
        } else {
            assert(result == missing);
        }
    }
    dropAdspIcc();
    assert(!gIccAttempted);
    std::printf("PASS: PAS path %s\n", test);
    if (decision < missing) std::fputs(state.events[decision].c_str(), stdout);
    if (result < missing) std::fputs(state.events[result].c_str(), stdout);
    if (begin < missing) std::fputs(state.events[begin].c_str(), stdout);
}
} // namespace

int main()
{
    testFoldback();
    testSoccpRelease();
    testVoteWords();
    testPas("default on", -1, 0, false, 0);
    testPas("explicit on", 1, 0, false, 0);
    testPas("explicit off", 0, 0, false, 0);
    testPas("step 17 stopped", -1, PianoAdspAuth, false, 0);
    testPas("DTB PAS 36", -1, 0, true, 0);
    testPas("cmd-db map failure", -1, 0, false, -ENXIO);
    testPas("no idle RSC TCS", -1, 0, false, Sm8750RpmhBusy);
    testPas("PAS rejection after ICC vote", -1, 0, false, 0, true);
}
