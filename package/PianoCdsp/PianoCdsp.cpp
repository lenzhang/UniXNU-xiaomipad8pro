// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano's compute DSP (CDSP, Hexagon HTP): a PIL bring-up on the ADSP driver's proven path, run-time firmware from the
// tablet's own firmware partition, the GLINK edge, the RPMh votes, and our votes off in a system sleep.
// PianoCdsp builds the shared protocol sources from PianoPower and imports the firmware reader.
//
// On by default (S47+): piano-cdsp=0 turns it off, and then the personality refuses to match and piano_cdsp_start
// refuses again, so no MMIO window is mapped, no vote sent and no secure call made. Never in the same boot as charging
// work (the ADSP rule), never anything but a RAM image for the first boots.
//
// Devicetree facts (linux-sm8750-piano's sm8750.dtsi, the upstream CDSP node the board leaves disabled; all of it is
// data in PianoCdspPlan.h and pinned by its host tests): remoteproc@32300000, PAS 18 (cdsp.mdt) and 0x25
// (cdsp_dtb.mdt) from modem_a image/ in place (modem:cdsp, modem:cdsp_dtb through PianoAdspFirmware's reader), the
// carve-outs cdsp@9d200000 + 25 MiB (the one the NPU lane's S0 freed: PianoDspMemory.h no longer puts anything inside
// it) and q6-cdsp-dtb@9eb00000 + 512 KiB, SMEM 0x81d00000 + 0x200000 (TCSR mutex 3), smp2p-cdsp items 432 (out,
// "master-kernel", bit 0 stop) and 94 (in, "slave-kernel": fatal 0, ready 1, handover 2, stop-ack 3, shutdown-ack 7),
// remote pid 5, crash reason SMEM item 601 (global), IPCC mailbox@406000 client 6 (IPCC_CLIENT_CDSP) with signal 0
// GLINK and 2 SMP2P, AOP client 0 signal 0, AOSS message RAM 0xc300000 + 0x400 with the load_state "cdsp", apps RSC
// drv-2 at 0x16520000 (tcs-offset 0xd00), cmd-db 0x81c60000 + 0x20000; proxy power domains cx/mxc/nsp (each the
// highest cmd-db levels until handover, with CX arbitrated by PianoA830); RPMH_CXO_CLK through xo.lvl.
// The nsp_noc ICC path MASTER_CDSP_PROC -> SLAVE_EBI1 uses the CO0 BCM's enable mask for the whole session.
//
// The bring-up order is the ADSP's: firmware, our SMP2P item, the IPCC doorbells, the AOSS load_state, the votes, the
// DTB image (PAS 0x25) and then the DSP image (PAS 18), "ready" on SMP2P, then the GLINK edge; at handover the proxy
// votes go off (the nsp_noc vote stays). The stop is the reverse: master-kernel stop bit, wait stop-ack, PAS shutdown
// of 18 then 0x25, the BCM vote dropped.
// System sleep (setPowerState(kOff)) leaves a CDSP that is up and handed over running, as Linux does, and takes only our
// votes for it back (DDR, nsp_noc); kOn puts them back. Any other state gets the whole stop, and kOn queues a restart
// after the withdrawal. Both are acknowledged on completion or at a bounded deadline.
//
// Boot arguments (read once): piano-cdsp=1 (the gate), piano-cdsp-delay=S (default 15), piano-cdsp-stop=N,
// piano-cdsp-qmp=0, piano-cdsp-rpmh=0, piano-cdsp-trace=0, piano-cdsp-map=N (0 write-combined, 1 Device-nGnRE,
// 2 Device-nGnRnE), piano-cdsp-load-first=1; the RSC completion rule shares the ADSP's piano-rpmh-irq-only.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <kern/cpu_number.h>
#include <machine/machine_routines.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <PianoAossMailbox.h>
#include <PianoDspMemory.h>
#include <PianoMmVotes.h>
#include <PianoBoardTemps.h>
#include <PianoObserveSysctl.h>
#include <PianoDdrGears.h>
#include <PianoRam.h>
#include <PianoRpmhIrqOnly.h>
#include <PianoPowerContract.h>
#include "PianoCdspIrq.h"
#include "PianoCdspDdr.h"
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>
extern "C" {
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "Sm8750Scm.h"
#include <PianoScmBridge.h>
#include "Sm8750Rpmh.h"
#include "PianoAdsp.h"   // the firmware partition reader PianoAdspFirmware.c provides (piano_fw_*)
#include "PianoCdspPlan.h"
#include "PianoCdspGlink.h"
}

class PianoCdsp : public IOService {
    OSDeclareDefaultStructors(PianoCdsp)
    friend struct PianoCdspPower;
    PianoCdspPower power;
    void queuePower(uint64_t at) {
        if (at) thread_call_enter_delayed(powerCall, at);
        else thread_call_enter(powerCall);
    }
    void rejected(IOReturn result, bool retry);
    void expired();
    thread_call_t powerCall = nullptr;
    bool resume = false;
    static void powerAck(void *, void *);
public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *provider) override;
};

extern "C" int adreno830_cdsp_cx_proxy(int enabled);
extern "C" volatile uint32_t piano_mm_votes_owner;
extern "C" volatile uint32_t piano_mm_votes[PIANO_MM_WORDS];

namespace {
// IPCC doorbell ids (UniXNU-sheng QcomScm.h): client << 16 | signal.
constexpr uint32_t kIpccSend = 0x0c;
constexpr uint32_t kClientAop = 0, kClientCdsp = PIANO_CDSP_IPCC_CLIENT, kSignalGlinkQmp = 0, kSignalSmp2p = 2;
constexpr uint32_t ipccId(uint32_t client, uint32_t signal) { return client << 16 | (signal & 0xffff); }

constexpr uint64_t kSmem = 0x81d00000, kSmemSize = 0x200000, kMutex = 0x1f40000 + 3 * 0x1000, kIpcc = 0x406000, kAoss = 0xc300000;
constexpr uint64_t kRscDrv = 0x16520000, kCmdDb = 0x81c60000, kCmdDbSize = 0x20000;
constexpr uint32_t kRemotePid = PIANO_CDSP_REMOTE_PID, kItemIn = PIANO_CDSP_SMP2P_IN, kItemOut = PIANO_CDSP_SMP2P_OUT;
constexpr uint32_t kItemCrash = PIANO_CDSP_CRASH_ITEM;
constexpr uint32_t kItemGlinkDesc = PIANO_CDSP_GLINK_DESC, kItemGlinkTx = PIANO_CDSP_GLINK_TX, kItemGlinkRx = PIANO_CDSP_GLINK_RX;
constexpr uint32_t kGlinkFifo = PIANO_CDSP_GLINK_FIFO;
constexpr uint32_t kFatal = PIANO_CDSP_SLAVE_FATAL, kReady = PIANO_CDSP_SLAVE_READY, kHandover = PIANO_CDSP_SLAVE_HANDOVER;
constexpr uint32_t kEvSmp2p = adspipcc::kEvSmp2p, kEvGlink = adspipcc::kEvGlink, kEvSend = 8, kEvStop = 16, kEvRestart = 32;
static_assert(kClientCdsp == adspipcc::kClientCdsp && kSignalSmp2p == adspipcc::kSignalSmp2p &&
              kSignalGlinkQmp == adspipcc::kSignalGlinkQmp);
constexpr uint32_t kDrv2Tag = 0x43445350;  // "CDSP"

PianoCdspKnobs gKnobs = piano_cdsp_knobs_default();

struct Window {IOMemoryMap *map; volatile uint8_t *va;};
bool mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
    if (w.va) return true;
    IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
    w.map = memory ? memory->map(kIOMapAnywhere | cache) : nullptr;
    if (memory) memory->release();
    w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}
void unmap(Window &w) {if (w.map) w.map->release(); w = {};}
uint32_t rd(const Window &w, uint64_t at) {return *reinterpret_cast<volatile uint32_t *>(w.va + at);}
void wr(const Window &w, uint64_t at, uint32_t value) {*reinterpret_cast<volatile uint32_t *>(w.va + at) = value; __asm__ volatile("dsb sy" ::: "memory");}

// ---- status for the sysctl and the console ----
volatile int32_t gStage, gError, gSlaveBits = -1;
volatile uint32_t gReadyMs, gRestarts, gStops, gSleepsUp;
int64_t gScmX0;
uint64_t gScmX1;
volatile uint32_t gUp, gEdgeUp, gBringingUp, gStopRequested, gHandedOver, gStarted;
bool gServiceStopping;
PianoCdspStopWait gActive, gThreadRunning;

struct StopClock {
    uint64_t now() const { return mach_absolute_time(); }
    uint64_t ticks(unsigned ms) const {
        uint64_t interval;
        clock_interval_to_absolutetime_interval(ms, kMillisecondScale, &interval);
        return interval;
    }
    uint64_t deadline(unsigned ms) const {
        uint64_t at;
        clock_interval_to_deadline(ms, kMillisecondScale, &at);
        return at;
    }
    void sleepUntil(PianoCdspStopWait &event, uint64_t at) const {
        if (assert_wait_deadline(&event, THREAD_UNINT, at) != THREAD_WAITING) return;
        if (event.active()) thread_block(THREAD_CONTINUE_NULL);
        else clear_wait(current_thread(), THREAD_AWAKENED);
    }
    void finish(PianoCdspStopWait &event) const {
        event.finish();
        thread_wakeup(&event);
    }
};
constexpr StopClock kStopClock = {};
char gText[96];
PianoCdspRetryState gRetry;  // the one bounded bring-up retry per boot (PianoCdspPlan.c; sysctl bringup_retries)

// All formats are literals. Let IOLog format directly, including under the non-sleeping SCM lock.
#define say(fmt, ...) IOLog("PianoCdsp: " fmt "\n", ##__VA_ARGS__)
// A newline-separated report printed one console line at a time: each line keeps the "PianoCdsp: " prefix, and the
// formatters keep every line within the console line budget (PianoCdspPlan.h, Sm8750Scm.h).
static void __attribute__((unused)) sayLines(char *text) {
    char *line = text;
    for (char *p = text;; ++p) {
        if (*p != '\n' && *p != '\0') continue;
        const char end = *p;
        *p = '\0';
        if (*line) say("%s", line);
        if (!end) break;
        line = p + 1;
    }
}
void stage(int value) {gStage = value; say("step %d done: %s", value, piano_cdsp_stage_name(value));}
void fail(int step, int error) {
    gError = error;
    gStage = -step;
    say("FAILED at step %d (%s): error %d%s%s", step, piano_cdsp_stage_name(step), error, gText[0] ? ", " : "", gText);
}
// Announced like the ADSP driver's: every hardware-touching step prints its line before it touches anything. A stop
// asked during the bring-up refuses the step in progress and undoes what the earlier steps did.
bool begin(int step, const char *detail) {
    if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) && __atomic_load_n(&gBringingUp, __ATOMIC_ACQUIRE)) {
        say("step %d (%s) not started: a sleep stop was asked during the bring-up; undoing what was done", step,
            piano_cdsp_stage_name(step));
        return false;
    }
    if (!piano_cdsp_step_allowed(&gKnobs, step)) {
        say("step %d (%s) not started: piano-cdsp-stop=%u%s", step, piano_cdsp_stage_name(step), gKnobs.stop,
            step == PIANO_CDSP_LOAD_STATE ? " (or piano-cdsp-qmp=0)" : step == PIANO_CDSP_RAILS ? " (or piano-cdsp-rpmh=0)" : "");
        return false;
    }
    say("step %d (%s): begin%s%s", step, piano_cdsp_stage_name(step), detail[0] ? ": " : "", detail);
    IOSleep(20);
    return true;
}
void note(const char *prefix, const char *text) {
    size_t at = 0;
    for (; prefix[at] && at < sizeof gText - 1; ++at) gText[at] = prefix[at];
    for (size_t i = 0; text[i] && at < sizeof gText - 1; ++i) gText[at++] = text[i];
    gText[at] = 0;
}

Window gSmemW, gMutex, gIpcc, gAoss, gRsc;
// The boot baseline and stall diagnostic's GICv3 views (mapped in piano_cdsp_start): distributor 0x16000000 and the 8 redistributor frames.
constexpr uint64_t kDiagGicd = 0x16000000, kDiagGicr = 0x16080000, kDiagGicrStride = 0x40000;
constexpr unsigned kDiagCpus = 8;
Window gDiagGicd, gDiagGicr;
QcomSmem gSmem;
QcomSmemPartition gPart;
bool gHavePart;
QcomSmp2p gP2p;
int gStopEntry = -1;
QcomQmp gQmp;
bool gLoadStateSent;
// gStarted admits one allocator. Keep the edge for the kext lifetime: stop can
// return before the worker and its callbacks, and restart resets it in place.
QcomGlink *gGlink;
// Only the worker samples the live edge. The sysctl can run before allocation,
// during qcom_glink_init or after shutdown and still report the last poll.
struct {
    uint32_t agreed, broken, rx, tx, unknown, late;
} gGlinkStatus;
bool gGlinkStarted;
volatile uint32_t gPending;
bool gPollEdge;
bool gIrqArmed;
pianoirq::MissGuard gIrqMiss = pianoirq::missGuard(adspipcc::kMissLimit);
uint64_t gIrqWatchdogs, gPollWakes;
cdspirq::GlinkWakes gGlinkWakes;
uint32_t gIrqMisses;
bool gBridgeRetrying;  // a bridge send or close stayed queued in the last pass: keep the short watchdog

void wake(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

void cdspDoorbell(uint32_t bits, bool fromIrq) {
    wake(fromIrq ? bits : cdspirq::kPolledBell);
}

void updateDoorbells();
uint32_t waitEvents(uint32_t ms) {
    if (ms) updateDoorbells();
    const bool armed = __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE);
    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    bool timedOut = false;
    if (!bits) {
        const bool quiet = cdspirq::quietWatchdog(armed, gIrqMiss, __atomic_load_n(&gBridgeRetrying, __ATOMIC_ACQUIRE));
        if (ms) assert_wait_timeout((event_t)&gPending, THREAD_UNINT, cdspirq::sliceMs(ms, gPollEdge, quiet), kMillisecondScale);
        else assert_wait((event_t)&gPending, THREAD_UNINT);
        if (__atomic_load_n(&gPending, __ATOMIC_ACQUIRE)) clear_wait(current_thread(), THREAD_AWAKENED);
        else timedOut = thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT;
        bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    }
    if (gPollEdge && timedOut) {
        uint64_t &count = armed ? gIrqWatchdogs : gPollWakes;
        __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED);
    }
    return cdspirq::events(bits, gPollEdge, armed, timedOut);
}

void ipccWrite(uint32_t at, uint32_t value, const char *what) {
    if (gKnobs.trace) say("ipcc: write %s (+%#x) = %#x", what, at, value);
    wr(gIpcc, at, value);
    if (gKnobs.trace) say("ipcc: written %s", what);
}

void disarmDoorbells() {
    if (!__atomic_exchange_n(&gIrqArmed, false, __ATOMIC_ACQ_REL)) return;
    ipccWrite(adspipcc::kRecvDisable, ipccId(kClientCdsp, kSignalSmp2p), "RECV_DISABLE CDSP SMP2P");
    ipccWrite(adspipcc::kRecvDisable, ipccId(kClientCdsp, kSignalGlinkQmp), "RECV_DISABLE CDSP GLINK");
    piano_adsp_ipcc_set_cdsp_handler(nullptr);
    __atomic_fetch_and(&gPending, ~(cdspirq::kDoorbells | cdspirq::kPolledBell), __ATOMIC_ACQ_REL);
}

void updateDoorbells() {
    if (!gPollEdge) return;
    const bool live = cdspirq::shouldArm(gPollEdge, gKnobs.irq, piano_adsp_ipcc_cdsp_irq_live(), gIrqMiss);
    const bool armed = __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE);
    if (live == armed) return;
    if (!live) {
        disarmDoorbells();
        say("ipcc: shared receive IRQ offline, polling at %u ms", cdspirq::kPollMs);
        return;
    }
    piano_adsp_ipcc_set_cdsp_handler(cdspDoorbell);
    ipccWrite(adspipcc::kRecvEnable, ipccId(kClientCdsp, kSignalSmp2p), "RECV_ENABLE CDSP SMP2P");
    ipccWrite(adspipcc::kRecvEnable, ipccId(kClientCdsp, kSignalGlinkQmp), "RECV_ENABLE CDSP GLINK");
    __atomic_store_n(&gIrqArmed, true, __ATOMIC_RELEASE);
    say("ipcc: using the shared SPI %u receive IRQ with a %u ms watchdog", adspipcc::kSpi, cdspirq::kPollMs);
}

void ring(uint32_t client, uint32_t signal) {wr(gIpcc, kIpccSend, ipccId(client, signal));}
void kickAop(void *) {ring(kClientAop, kSignalGlinkQmp);}
void kickGlink(void *) {ring(kClientCdsp, kSignalGlinkQmp);}
void kickSmp2p() {ring(kClientCdsp, kSignalSmp2p);}

// ---- SMEM helpers (allocation under the TCSR hardware mutex) ----
bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        wr(gMutex, 0, 1);
        if (rd(gMutex, 0) == 1) return true;
        IODelay(10);
    }
    return false;
}
void unlockSmem() {wr(gMutex, 0, 0);}
int allocItem(uint16_t item, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, item, size);
    unlockSmem();
    return rc == QcomSmemExists ? 0 : rc;
}
volatile uint8_t *item(uint16_t id, uint32_t *size) {
    uint32_t at = 0, bytes = 0;
    if (!gHavePart || qcom_smem_find(&gSmem, &gPart, id, &at, &bytes)) return nullptr;
    if (size) *size = bytes;
    return gSmemW.va + at;
}

void readCrashReason(char *out, size_t capacity) {
    QcomSmemPartition global;
    uint32_t at = 0, size = 0;
    out[0] = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) ||
        qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) || !size)
        return;
    size_t n = 0;
    for (; n < capacity - 1 && n < size; ++n) {const char c = (char)gSmemW.va[at + n]; if (!c) break; out[n] = c >= 32 && c < 127 ? c : '.';}
    out[n] = 0;
}
void noteCrash() {
    char text[80];
    readCrashReason(text, sizeof text);
    if (text[0]) {note("crash: ", text); say("crash reason: %s", text);}
}

bool mapAll() {
    int which = 0;
    if (!mapWindow(gSmemW, kSmem, kSmemSize)) which = 1;
    else if (!mapWindow(gMutex, kMutex, 0x1000)) which = 2;
    else if (!mapWindow(gIpcc, kIpcc, 0x1000)) which = 3;
    else if (!mapWindow(gAoss, kAoss, 0x1000)) which = 4;
    else if (!mapWindow(gRsc, kRscDrv, 0x10000)) which = 5;
    if (which) {gError = which; return false;}
    gSmem = {gSmemW.va, (uint32_t)kSmemSize};
    return true;
}

// ---- the survey: reads only ----
__attribute__((noinline)) void survey() {
    gPart = {};
    gHavePart = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, kRemotePid, &gPart) == 0;
    unsigned items = 0;
    if (gHavePart) {
        const uint16_t ids[5] = {kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx};
        for (unsigned i = 0; i < 5; ++i) if (item(ids[i], nullptr)) items |= 1u << i;
    }
    int32_t slave = -1;
    uint32_t inBytes = 0;
    if (volatile uint8_t *in = item(kItemIn, &inBytes); in && inBytes >= QCOM_SMP2P_ITEM_BYTES) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(in);
        view.local_pid = 0; view.remote_pid = kRemotePid;
        const int index = qcom_smp2p_check_in(view.in, 0, kRemotePid) ? -1 : qcom_smp2p_find_in(&view, "slave-kernel");
        if (index >= 0) slave = (int32_t)qcom_smp2p_in_value(&view, index);
    }
    __atomic_store_n(&gSlaveBits, slave, __ATOMIC_RELEASE);
    char crash[80];
    readCrashReason(crash, sizeof crash);
    say("survey: CDSP partition %s, items %#x, slave-kernel %d, aoss %#x/%#x, rsc id %#x%s%s", gHavePart ? "open" : "absent",
        items, slave, rd(gAoss, 0), rd(gAoss, 0xc), rd(gRsc, 0), crash[0] ? ", last crash: " : "", crash);
}
// ---- RPMh: cmd-db resources, the proxy rails and the nsp_noc BCM ----
bool readCmdDb(uint8_t *copy) {
    Window db = {};
    if (!mapWindow(db, kCmdDb, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize; i += 4) {const uint32_t w = rd(db, i); memcpy(copy + i, &w, 4);}
    unmap(db);
    return true;
}
QcomRpmhResource gMxc, gNsp;
uint32_t gMxcIdx, gNspIdx, gCo0Address, gXoAddress, gXoPrevious;
bool gCxHeld, gMxcHeld, gNspHeld, gBcmHeld, gXoHeld;

// PianoA830 owns the DRV-2 transport, including IRQ setup before trigger and
// reclamation under the shared owner lock. Use the same entry point as PianoDpu.
uint32_t rscRead(void *, uint32_t offset) {return rd(gRsc, offset);}
void rscWrite(void *, uint32_t offset, uint32_t value) {
    if (gKnobs.trace) say("rsc: write +%#x = %#x", offset, value);
    wr(gRsc, offset, value);
}
void rscDelay(void *, uint32_t us) {if (us >= 1000) IOSleep(us / 1000); else IODelay(us);}
const Sm8750RpmhIo kRscIo = {nullptr, rscRead, rscWrite, rscDelay};
uint32_t gRpmhIrqOnly = 1;

int vote(uint32_t address, uint32_t value, const char *why) {
    const Sm8750RpmhCmd cmd = {address, value};
    Sm8750RpmhResult result = {};
    const int rc = Sm8750RpmhWriteActive(&kRscIo, &cmd, 1, 1, &result);
    say("rsc: %s: addr %#x word %#x, DRV id %#x TCS %d step %u rc %d, "
        "IRQ_ENABLE %#x IRQ_STATUS %#x DRV_STATUS %#x CMD_STATUS %#x (%u polls)",
        why, address, value, result.hardware, (int)result.tcs, result.step, rc,
        result.irq_enable, result.irq_status, result.status, result.command[0], result.polls);
    return rc;
}

// MXC is shared with PianoCamera and PianoVideo on the same RPMh voter. CX is
// managed by PianoA830 alongside its GPU and CPU/display requirements.
uint32_t mxcAddress(void *, unsigned resource) {return resource == PIANO_MM_MXC ? gMxc.address : 0;}
int mxcLevel(void *, unsigned resource, uint32_t vlvl, uint32_t *level) {
    return resource == PIANO_MM_MXC ? qcom_rpmh_level_index(&gMxc, vlvl, level) : PianoMmArgument;
}
int mxcSend(void *, const PianoMmCmd *cmds, unsigned count) {
    if (count != 1) return PianoMmArgument;
    return vote(cmds[0].addr, cmds[0].data, "shared MXC proxy");
}
void mxcSleep(void *, uint32_t ms) {IOSleep(ms);}
const PianoMmVotesOps gMmOps = {nullptr, mxcAddress, mxcLevel, mxcSend, mxcSleep, nullptr};
PianoMmVotes gMm = {
    .words = piano_mm_votes, .lock = &piano_mm_votes_owner, .tag = kDrv2Tag,
    .client = PIANO_MM_CDSP, .ops = &gMmOps,
};

int setMxcProxy(uint32_t level) {
    const uint32_t need[PIANO_MM_RESOURCES] = {level, 0, 0};
    const int rc = piano_mm_votes_update(&gMm, 1u << PIANO_MM_MXC, need);
    if (!rc) gMxcHeld = level != 0;
    return rc;
}

int voteNsp(bool on) {
    if (on) gNspHeld = true; // an incomplete request may still take effect
    const uint32_t level = on ? gNspIdx : 0;
    const int rc = vote(gNsp.address, level, "NSP proxy");
    if (!rc) gNspHeld = on;
    return rc;
}

int voteBcm(bool on) {
    const uint32_t word = on ? PIANO_CDSP_CO0_ON : PIANO_CDSP_CO0_OFF;
    if (on) gBcmHeld = true;
    const int rc = vote(gCo0Address, word, "CO0 enable mask");
    if (!rc) gBcmHeld = on;
    return rc;
}

int setCxProxy(bool on) {
    if (on) gCxHeld = true;
    const int rc = adreno830_cdsp_cx_proxy(on);
    if (!rc || rc == Sm8750RpmhNoData) gCxHeld = on && !rc;
    say("CX proxy %s through PianoA830 (%d)", on ? "acquire" : "release", rc);
    return rc == Sm8750RpmhNoData ? 0 : rc;  // an inactive GPU leaves CX at its firmware vote
}

// The PAS DT names RPMH_CXO_CLK, which is the xo.lvl ARC (enable index 3).
// Restore the standing active vote at handover. A firmware vote that cannot
// be read remains undisturbed.
int acquireXo() {
    if (!gXoAddress) {
        say("XO proxy: no xo.lvl in cmd-db, using the firmware clock vote");
        return 0;
    }
    if (!gXoHeld) {
        Sm8750RpmhResult result = {};
        const int rc = Sm8750RpmhReadActive(&kRscIo, gXoAddress, &gXoPrevious, &result);
        if (rc || gXoPrevious > 0xff) {
            say("XO proxy: standing vote unavailable (rc %d, step %u), using the firmware clock vote", rc, result.step);
            return 0;
        }
        if (gXoPrevious >= PIANO_CDSP_XO_ON) return 0;
        gXoHeld = true;
    }
    return vote(gXoAddress, PIANO_CDSP_XO_ON, "XO proxy");
}

void dropProxyVotes() {
    if (gXoHeld && !vote(gXoAddress, gXoPrevious, "restore XO")) gXoHeld = false;
    if (gNspHeld) voteNsp(false);
    if (gMxcHeld) setMxcProxy(0);
    if (gCxHeld) setCxProxy(false);
}

// ---- the active-session DDR bandwidth vote (PianoCdspPlan.h) ----
// FastRPC publishes live DSP processes independently of GLINK. The DSP thread alone applies votes.
PianoCdspDdr gDdr;
unsigned gSessionCount;

// Reserve one call before the first vote, so final exit cannot fail to hand
// off an uncertain TCS under memory pressure. gRsc and kRscIo are boot-lived.
// ONCE serializes retries and the final callback frees its own call.
struct Withdrawal {
    thread_call_t call;
    void schedule(unsigned ms) { thread_call_enter_delayed(call, kStopClock.deadline(ms)); }
    void dispose() { if (call) thread_call_free(call); call = nullptr; }
} gWithdrawal;

void retryWithdrawal(void *, void *) {
    if (gDdr.retryWithdrawal(kRscIo, gWithdrawal)) say("rsc: deferred DDR withdrawal confirmed");
}

// The hottest fresh skin reading PianoThermal last published (its platform function is lock-free), 1 when valid.
int thermalMilli(int32_t *milli) {
    OSDictionary *match = IOService::serviceMatching("PianoThermal");
    if (!match) return 0;
    IOService *svc = IOService::copyMatchingService(match);
    match->release();
    if (!svc) return 0;
    piano_skin_temps skin = {};
    skin.version = PIANO_SKIN_TEMPS_VERSION;
    const IOReturn rc = svc->callPlatformFunction("piano-thermal-skin-temps", false, &skin, nullptr, nullptr, nullptr);
    svc->release();
    if (rc != kIOReturnSuccess || skin.state != PIANO_BOARD_TEMPS_RUNNING) return 0;
    if (skin.virtual_valid) {*milli = skin.virtual_milli_c; return 1;}
    int valid = 0;
    int32_t hottest = -1000000;
    for (unsigned i = 0; i < PIANO_SKIN_COUNT; ++i)
        if (skin.valid & (1u << i)) {
            if (!valid || skin.milli_c[i] > hottest) hottest = skin.milli_c[i];
            valid = 1;
        }
    if (valid) *milli = hottest;
    return valid;
}

// Recheck temperature once a second and whenever FastRPC demand changes.
__attribute__((noinline)) void ddrTick() {
    if (!gKnobs.rpmh || !gDdr.bcms.valid) return;
    static uint32_t seenSessions = ~0u;
    static uint64_t next;
    if (__atomic_load_n(&gSessionCount, __ATOMIC_ACQUIRE) == seenSessions && mach_absolute_time() < next) return;
    clock_interval_to_deadline(1000, kMillisecondScale, &next);
    int32_t milli = 0;
    const bool valid = thermalMilli(&milli);
    const bool suspended = !__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) || __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE);
    const int before = gDdr.installed;
    // Clients can change while querying the thermal service. Remember exactly the count used for this vote.
    seenSessions = __atomic_load_n(&gSessionCount, __ATOMIC_ACQUIRE);
    const int rc = gDdr.tick(kRscIo, seenSessions, suspended, milli, valid);
    if (rc || before != gDdr.installed)
        say("rsc: DDR state %d rc %d step %u sessions %u hot %d valid %d", gDdr.installed, rc, gDdr.last.step,
            seenSessions, gDdr.hot, valid);
}

void readDdrBcms(const uint8_t *db) {
    gDdr.bcms = {};
    if (!gWithdrawal.call) return;  // no safe way to retire a stalled vote on service stop
    uint32_t ao = 0, al = 0, unit = 0;
    uint16_t width = 0;
    uint8_t vcd = 0;
    int rc = piano_mm_cmd_db(db, kCmdDbSize, PIANO_CDSP_DDR_SH_NAME, PIANO_MM_SLAVE_BCM, &gDdr.bcms.sh0_addr, &ao, &al);
    if (!rc) rc = piano_cdsp_bcm_aux(db + ao, al, &gDdr.bcms.sh0_unit, &gDdr.bcms.sh0_width, &vcd);
    if (!rc) {
        gDdr.bcms.sh0_vcd = vcd;
        rc = piano_mm_cmd_db(db, kCmdDbSize, PIANO_CDSP_DDR_MC_NAME, PIANO_MM_SLAVE_BCM, &gDdr.bcms.mc0_addr, &ao, &al);
    }
    if (!rc) rc = piano_cdsp_bcm_aux(db + ao, al, &gDdr.bcms.mc0_unit, &gDdr.bcms.mc0_width, &vcd);
    if (!rc) {
        gDdr.bcms.mc0_vcd = vcd;
        rc = piano_mm_cmd_db(db, kCmdDbSize, PIANO_CDSP_DDR_ACV_NAME, PIANO_MM_SLAVE_BCM, &gDdr.bcms.acv_addr, &ao, &al);
    }
    if (!rc) rc = piano_cdsp_bcm_aux(db + ao, al, &unit, &width, &vcd);
    if (!rc && (!gDdr.bcms.sh0_unit || !gDdr.bcms.sh0_width || !gDdr.bcms.mc0_unit || !gDdr.bcms.mc0_width ||
                gDdr.bcms.sh0_addr == gDdr.bcms.mc0_addr || gDdr.bcms.sh0_addr == gDdr.bcms.acv_addr ||
                gDdr.bcms.mc0_addr == gDdr.bcms.acv_addr))
        rc = Sm8750RpmhCorrupt;
    if (!rc) {
        gDdr.bcms.acv_vcd = vcd;
        pianoDdrGears(gDdr.bcms.mc0_addr, gDdr.bcms.mc0_unit, gDdr.bcms.mc0_width);
        gDdr.bcms.valid = 1;
        say("DDR vote: %s at %#x (unit %u, width %u, vcd %u), %s at %#x (unit %u, width %u, vcd %u), %s at %#x (vcd %u)",
            PIANO_CDSP_DDR_SH_NAME, gDdr.bcms.sh0_addr, gDdr.bcms.sh0_unit, gDdr.bcms.sh0_width, gDdr.bcms.sh0_vcd,
            PIANO_CDSP_DDR_MC_NAME, gDdr.bcms.mc0_addr, gDdr.bcms.mc0_unit, gDdr.bcms.mc0_width, gDdr.bcms.mc0_vcd,
            PIANO_CDSP_DDR_ACV_NAME, gDdr.bcms.acv_addr, gDdr.bcms.acv_vcd);
    } else {
        say("DDR vote: cmd-db %s/%s/%s unavailable (%d): no active-session DDR vote", PIANO_CDSP_DDR_SH_NAME,
            PIANO_CDSP_DDR_MC_NAME, PIANO_CDSP_DDR_ACV_NAME, rc);
    }
}

// ---- secure world calls (Sm8750Scm from PianoPower) ----
Sm8750Scm gScm;
IOLock *gScmLock;
uint64_t nowUs(void *) {uint64_t ns = 0; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000;}
void sleepUs(void *, uint32_t us) {if (us >= 1000) IOSleep(us / 1000); else IODelay(us);}
// The kernel-wide secure-call lock (package/include/PianoScmLock.h, docs/scm-lock.md): the tag CDSP is ours; taken
// around every yielding request and once around each image's PAS sequence, as PianoPower's startImage does.
PIANO_SCM_KERNEL_LOCK(gScmShared, PianoScmTagCdsp, "PianoCdsp");
void scmLock(void *) {IOLockLock(gScmLock); piano_scm_kernel_take(&gScmShared);}
void scmUnlock(void *) {piano_scm_kernel_give(&gScmShared); IOLockUnlock(gScmLock);}
// Sm8750ScmOps.alive: the holder's liveness beat on the kernel-wide lock (every INTERRUPTED resume and WAITQ slice).
void scmAlive(void *) {piano_scm_lock_beat(&gScmShared.lock);}
// Sm8750ScmOps.log: the layer's diagnostics, called with the SCM lock held (no sleeping). The start baseline and a stall print
// identity at EL1: CPU, DAIF, ICC_PMR_EL1 and ICC_HPPIR1_EL1, GICR_ISPENDR0/ISACTIVER0/ISENABLER0 of that CPU and the
// distributor's pending/active SPI words, the GICD_ISENABLER bit, priority and GICD_IROUTER of the first pending SPIs, the
// session x6 and min/max resume us. The register walk and the newline-separated report (each line "smc: gic baseline P/N: "
// or "smc: stall P/N: ", at most 200 printed bytes) are PianoCdspPlan.c's pure functions (F1: every read aligned and in its
// window); a mapping that failed is named "unmapped" and the rest is still printed.
uint32_t gicDiagRead32(void *, int window, uint32_t offset) {
    const Window &w = window == PIANO_CDSP_GIC_GICR ? gDiagGicr : gDiagGicd;
    return *reinterpret_cast<volatile uint32_t *>(w.va + offset);
}
uint64_t gicDiagRead64(void *, int window, uint32_t offset) {
    const Window &w = window == PIANO_CDSP_GIC_GICR ? gDiagGicr : gDiagGicd;
    return *reinterpret_cast<volatile uint64_t *>(w.va + offset);
}
// One walk for the boot baseline and the interrupted-stall line. The per-CPU part is masked so cpu_number, the ICC
// registers and the GICR frame belong to one CPU; the previous mask state is restored before the distributor walk.
void scmGicLog(bool baseline, const Sm8750SmcResult *r) {
    uint64_t daif = 0;
    __asm__ volatile("mrs %0, daif" : "=r"(daif) :: "memory");  // the caller's interrupt-mask state, before masking
    // The baseline runs before the worker starts. Subsequent walks run only in its serialized SCM callback.
    static PianoCdspGicSnapshot snapshot;
    const boolean_t irq = ml_set_interrupts_enabled(FALSE);
    const uint64_t pmr = __builtin_arm_rsr64("S3_0_C4_C6_0");      // ICC_PMR_EL1
    const uint64_t hppir1 = __builtin_arm_rsr64("S3_0_C12_C12_2");  // ICC_HPPIR1_EL1
    const unsigned cpu = unsigned(cpu_number());
    piano_cdsp_gic_cpu(gicDiagRead32, nullptr, cpu, gDiagGicr.va != nullptr, &snapshot);
    ml_set_interrupts_enabled(irq);
    piano_cdsp_gic_dist(gicDiagRead32, gicDiagRead64, nullptr, gDiagGicd.va != nullptr, &snapshot);
    const PianoCdspGicLine line = {cpu, daif, pmr, hppir1, baseline ? 0 : r->interrupted, baseline ? 0 : r->calls,
                                   baseline ? 0 : r->session, baseline ? 0 : r->resume_min_us,
                                   baseline ? 0 : r->resume_max_us};
    // The report is longer than a kernel stack frame may be (2 KiB, build-native-kext.py).
    char *text = static_cast<char *>(IOMallocData(PIANO_CDSP_GIC_REPORT_MAX));
    if (!text) return;
    if (baseline) piano_cdsp_gic_baseline_format(text, PIANO_CDSP_GIC_REPORT_MAX, &line, &snapshot);
    else piano_cdsp_gic_format(text, PIANO_CDSP_GIC_REPORT_MAX, &line, &snapshot);
    sayLines(text);
    IOFreeData(text, PIANO_CDSP_GIC_REPORT_MAX);
}
void scmLog(void *, const char *event, const Sm8750SmcResult *r) {
    if (strcmp(event, SM8750_SCM_EVENT_STALL) != 0) {
        static char text[384];  // serialized by the SCM lock, no allocation in the callback
        Sm8750ScmFormatEvent(text, sizeof text, event, r);
        sayLines(text);
        return;
    }
    scmGicLog(false, r);
}
const Sm8750ScmOps gScmOps = {nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs, scmLock, scmUnlock, nullptr, nullptr, scmLog,
                              scmAlive};
template <typename F> __attribute__((noinline)) bool secure(const char *what, F call) {
    say("smc: %s: calling", what);
    IOSleep(20);
    Sm8750SmcResult r = {};
    const uint64_t t0 = nowUs(nullptr);
    const Sm8750ScmStatus status = call(&r);
    const uint64_t us = nowUs(nullptr) - t0;
    gScmX0 = r.x0;
    gScmX1 = r.x1;
    say("smc: %s: %s (status %d, x0 %lld, x1 %#llx, %u SMCs: %u interrupted, %u wait-queue, %u busy; %llu us)", what,
        status == Sm8750ScmOk ? "ok" : "FAILED", (int)status, (long long)r.x0, (unsigned long long)r.x1, r.calls, r.interrupted,
        r.waitq, r.busy, (unsigned long long)us);
    return status == Sm8750ScmOk;
}
bool shutdownPas(uint32_t pas) {
    const uint64_t args[4] = {pas, 0, 0, 0};
    char what[32];
    snprintf(what, sizeof what, "PAS %u shutdown", pas);
    return secure(what, [&](Sm8750SmcResult *out) {
        const auto status = Sm8750ScmCall(&gScm, SM8750_SCM_FID(0, Sm8750ScmSvcPil, 0x06), SM8750_SCM_ARGS(1, 0, 0, 0, 0),
                                          args, out);
        return status == Sm8750ScmOk && (uint32_t)out->x1 ? Sm8750ScmResultError : status;
    });
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4) << ((ctr >> 16) & 15);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// Linux assigns memory-region[2], independently of the DTB and image PAS
// carveouts. A shared assignment lives across subsystem stop/start. Firmware
// may have shared it already, so an SCM rejection remains diagnostic.
bool gGlobalSyncSent;
IOBufferMemoryDescriptor *gPendingGlobalSync;
void shareGlobalSync() {
    if (gGlobalSyncSent) return;
    const char *why = nullptr;
    if (!pianoram::firmwareReserved(PIANO_CDSP_GLOBAL_SYNC, PIANO_CDSP_GLOBAL_SYNC_BYTES,
                                    pianoram::managedPageNumber, nullptr, &why)) {
        say("global-sync: reservation unavailable (%s)", why ? why : "unknown");
        return;
    }
    auto *memory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(  // PIANOMEM-CONTIG: QTEE SCM PIANO_CDSP_SHARE_FID reads the PianoCdspShare argument block by a single physical address.
        kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone | kIOMapWriteCombineCache,
        sizeof(PianoCdspShare), 0xfffffffffffff000ull);
    if (!memory || memory->prepare() != kIOReturnSuccess) {
        if (memory) memory->release();
        say("global-sync: could not wire the SCM arguments");
        return;
    }

    IOByteCount contiguous = 0;
    const uint64_t phys = memory->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    auto *share = static_cast<PianoCdspShare *>(memory->getBytesNoCopy());
    if (share && phys && !(phys & 0xfff) && contiguous >= sizeof *share) {
        uint64_t regs[4];
        piano_cdsp_share(share, phys, regs);
        cleanToPoc(share, sizeof *share);
        gGlobalSyncSent = true;
        Sm8750ScmStatus status = Sm8750ScmError;
        int made = 0;
        piano_scm_kernel_take(&gScmShared);   // the bridge word must not change between the look and the call
        const bool done = piano_scm_bridge_around(&gScm, &sm8750_scm_bridged, phys, 4096, [](void *context) {
            const uint64_t *words = static_cast<const uint64_t *>(context);
            Sm8750ScmStatus answer = Sm8750ScmArgument;
            secure("share reserved global-sync with CDSP and HLOS", [&](Sm8750SmcResult *r) {
                answer = Sm8750ScmCallIndirect(&gScm, PIANO_CDSP_SHARE_FID, PIANO_CDSP_SHARE_ARGINFO, words, r);
                return answer;
            });
            return answer;
        }, regs, &made, &status);
        piano_scm_kernel_give(&gScmShared);
        if (!made) say("global-sync: the argument page has no SHM bridge: not shared");
        if (!done) {
            // The secure world may still hold the request or the page's bridge. Keep the one page wired.
            say("global-sync: the argument page stays wired (status %d)", int(status));
            gPendingGlobalSync = memory;
            return;
        }
    } else {
        say("global-sync: the SCM payload has no contiguous physical backing");
    }
    memory->complete();
    memory->release();
}

// ---- a firmware image: parsed from its file, metadata handed over, segments written into the carve-out ----
struct Image {
    void *file;
    uint64_t size;
    QcomMdtImage mdt;
    IOBufferMemoryDescriptor *meta;
    bool metaPrepared;
    bool pasInitialized;
};
Image gDtbImage, gDspImage;
int fileRead(void *context, uint64_t offset, void *to, size_t length) {return piano_fw_read(context, offset, to, length);}
void release(Image &image) {
    if (image.file) piano_fw_close(image.file);
    if (image.meta) {
        if (image.metaPrepared) image.meta->complete();
        image.meta->release();
    }
    image.file = nullptr;
    image.meta = nullptr;
    image.metaPrepared = false;
}
int openImage(Image &image, const char *path) {
    int rc = piano_fw_open(path, &image.file, &image.size);
    if (rc) {image.file = nullptr; return rc;}
    rc = qcom_mdt_parse(&image.mdt, image.size, fileRead, image.file);
    return rc ? 1000 - rc : 0;
}
int prepareMetadata(Image &image, uint64_t *phys) {
    const uint64_t bytes = qcom_mdt_metadata_size(&image.mdt);
    image.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(  // PIANOMEM-CONTIG: QTEE PAS init_image reads the MDT ELF and hash metadata by a single physical address.
        kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone | kIOMapWriteCombineCache,
        bytes, 0xfffffffffffff000ull);
    if (!image.meta || image.meta->prepare() != kIOReturnSuccess) return -12;
    image.metaPrepared = true;
    uint8_t *va = static_cast<uint8_t *>(image.meta->getBytesNoCopy());
    IOByteCount contiguous = 0;
    *phys = image.meta->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    if (!va || !*phys || (*phys & 0xfff) || contiguous < bytes) return -EFAULT;
    if (qcom_mdt_metadata(&image.mdt, fileRead, image.file, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    say("metadata: %llu bytes at %#llx (%s image, cleaned)", (unsigned long long)bytes, (unsigned long long)*phys,
        image.mdt.relocatable ? "a relocatable" : "a fixed");
    return 0;
}
IOOptionBits carveoutCache() {
    return gKnobs.map == 1 ? kIOMapPostedWrite : gKnobs.map == 2 ? kIOMapInhibitCache : kIOMapWriteCombineCache;
}
const char *carveoutCacheName() {
    return gKnobs.map == 1 ? "Device-nGnRE" : gKnobs.map == 2 ? "Device-nGnRnE" : "write-combined (Normal non-cacheable)";
}
// Stores of 8 aligned bytes (bytes at the ends), no memcpy/bzero: the copy works on every mapping type and uses no DC ZVA.
void copyOut(volatile uint8_t *to, const uint8_t *from, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) {*to++ = *from++; --n;}
    for (; n >= 8; n -= 8, to += 8, from += 8) {
        uint64_t v;
        memcpy(&v, from, 8);
        *reinterpret_cast<volatile uint64_t *>(to) = v;
    }
    while (n--) *to++ = *from++;
}
void zeroOut(volatile uint8_t *to, uint64_t n) {
    while (n && (reinterpret_cast<uintptr_t>(to) & 7)) {*to++ = 0; --n;}
    for (; n >= 8; n -= 8, to += 8) *reinterpret_cast<volatile uint64_t *>(to) = 0;
    while (n--) *to++ = 0;
}
int loadSegments(Image &image, uint64_t base, uint64_t size) {
    Window region = {};
    const uint64_t span = image.mdt.relocatable ? qcom_mdt_span(&image.mdt) : size;
    if (span < size) size = span;
    say("carveout %#llx + %#llx: mapping %s", (unsigned long long)base, (unsigned long long)size, carveoutCacheName());
    if (!mapWindow(region, base, size, carveoutCache())) return -12;
    constexpr size_t kChunk = 256 * 1024;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    unsigned written = 0;
    for (unsigned i = 0; !rc && i < image.mdt.count; ++i) {
        const QcomMdtSegment &s = image.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&image.mdt, i, base, size, &at)) {rc = -7; break;}
        if (gKnobs.trace && (written < 3 || i + 1 == image.mdt.count))
            say("segment %u: %llu bytes from the file, %llu zero, at +%#llx", i, (unsigned long long)s.file_size,
                (unsigned long long)(s.memory_size > s.file_size ? s.memory_size - s.file_size : 0), (unsigned long long)at);
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = s.file_size - done < kChunk ? (size_t)(s.file_size - done) : kChunk;
            if (piano_fw_read(image.file, s.file_offset + done, bounce, n)) {rc = -5; break;}
            copyOut(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) zeroOut(to + s.file_size, s.memory_size - s.file_size);
        written++;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    unmap(region);
    say("carveout: %u segments written, unmapped (%d)", written, rc);
    return rc;
}

// One image: metadata, init_image, mem_setup (relocatable), segments, auth_and_reset - the PAS sequence the plan
// computes and the host tests pin, held across by the kernel-wide secure-call lock.
bool serviceSmp2p();
uint32_t gSmp2pEvents;

template <typename F> bool imageStep(int step, const PianoCdspImage &plan, F run) {
    if (!begin(step, plan.name)) return false;
    const int rc = run();
    if (rc) {fail(step, rc); return false;}
    stage(step);
    return true;
}

bool startImageHeld(Image &image, const PianoCdspImage &plan, int firstStep) {
    const uint64_t span = image.mdt.relocatable ? qcom_mdt_span(&image.mdt) : plan.size;
    uint64_t phys = 0;
    if (!imageStep(firstStep, plan, [&] {
        if (!span || span > plan.size) return -EINVAL;
        for (unsigned i = 0; i < image.mdt.count; ++i) {
            uint64_t offset;
            if (image.mdt.segment[i].load && qcom_mdt_place(&image.mdt, i, plan.base, span, &offset)) return -EINVAL;
        }
        if (plan.pas == PIANO_CDSP_PAS_DTB) shareGlobalSync();
        return prepareMetadata(image, &phys);
    })) return false;

    auto segments = [&] {
        return imageStep(firstStep + 3, plan, [&] {return loadSegments(image, plan.base, plan.size);});
    };
    if (gKnobs.loadFirst && !segments()) return false;

    char what[80];
    if (!imageStep(firstStep + 1, plan, [&] {
        snprintf(what, sizeof what, "PAS init_image (%s, PAS %u)", plan.name, plan.pas);
        Sm8750ScmStatus status = Sm8750ScmArgument;
        const bool initialized = secure(what, [&](Sm8750SmcResult *r) {
            status = Sm8750ScmPasInitImage(&gScm, plan.pas, phys, r);
            return status;
        });
        image.pasInitialized = initialized || status == Sm8750ScmTimeout || status == Sm8750ScmWaitqError;
        return initialized ? 0 : -EIO;
    })) return false;

    if (image.mdt.relocatable) {
        if (!imageStep(firstStep + 2, plan, [&] {
            snprintf(what, sizeof what, "PAS mem_setup (%s, PAS %u, %#llx + %#llx)", plan.name, plan.pas,
                     (unsigned long long)plan.base, (unsigned long long)span);
            return secure(what, [&](Sm8750SmcResult *r) {
                return Sm8750ScmPasMemSetup(&gScm, plan.pas, plan.base, span, r);
            }) ? 0 : -EIO;
        })) return false;
    } else {
        say("step %d (%s): skipped for a fixed image", firstStep + 2, piano_cdsp_stage_name(firstStep + 2));
    }

    if (!gKnobs.loadFirst && !segments()) return false;
    return imageStep(firstStep + 4, plan, [&] {
        if (plan.pas == PIANO_CDSP_PAS) {
            serviceSmp2p();
            gSmp2pEvents = 0;  // ready/fatal from the new reset, after sampling any stale state
        }
        snprintf(what, sizeof what, "PAS auth_and_reset (%s, PAS %u)", plan.name, plan.pas);
        return secure(what, [&](Sm8750SmcResult *r) {
            return Sm8750ScmPasAuthAndReset(&gScm, plan.pas, r);
        }) ? 0 : -EIO;
    });
}

bool startImage(Image &image, const PianoCdspImage &plan, int firstStep) {
    piano_scm_kernel_take(&gScmShared);
    const bool ok = startImageHeld(image, plan, firstStep);
    piano_scm_kernel_give(&gScmShared);
    return ok;
}

// ---- events ----
uint32_t gSlave;
uint32_t gSlaveChanges, gHandoverAgain;
bool serviceSmp2p() {
    if (!gP2p.in) {
        uint32_t bytes = 0;
        volatile uint8_t *in = item(kItemIn, &bytes);
        if (!in || bytes < QCOM_SMP2P_ITEM_BYTES) return false;
        gP2p.in = reinterpret_cast<volatile uint32_t *>(in);
    }
    uint32_t value = 0, changed = 0;
    const bool negotiated = gP2p.negotiated;
    const bool reply = qcom_smp2p_service(&gP2p, "slave-kernel", &value, &changed);
    if (reply) kickSmp2p();
    if (value != gSlave && (++gSlaveChanges <= 16 || gSlaveChanges % 64 == 0)) say("slave-kernel bits %#x (change %u)", value, gSlaveChanges);
    gSlave = value;
    gSmp2pEvents |= changed & value;
    __atomic_store_n(&gSlaveBits, (int32_t)value, __ATOMIC_RELEASE);
    if ((changed & value & kFatal)) {
        __atomic_store_n(&gEdgeUp, 0u, __ATOMIC_RELEASE);
        gRestarts = gRestarts + 1;
        say("the DSP reports a FATAL error (%u since the start)", gRestarts);
        noteCrash();
    }
    if ((changed & ~value & kReady) && gStage >= PIANO_CDSP_READY) say("the DSP is no longer ready (slave-kernel %#x)", value);
    if (gDspImage.pasInitialized && gStage >= PIANO_CDSP_DSP_AUTH && (gSmp2pEvents & (kHandover | kFatal)) == kHandover &&
        !__atomic_load_n(&gHandedOver, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gHandedOver, 1u, __ATOMIC_RELEASE);
        say("handover: the DSP holds its own votes now (the nsp_noc vote stays)");
        dropProxyVotes();
        if (gStage == PIANO_CDSP_GLINK) stage(PIANO_CDSP_HANDOVER);
    } else if ((changed & value & kHandover) && __atomic_load_n(&gHandedOver, __ATOMIC_ACQUIRE) && ++gHandoverAgain <= 3)
        say("handover raised again (%u; a DSP power collapse): ignored, it is one-shot per DSP boot", gHandoverAgain);
    return changed || reply || (!negotiated && gP2p.negotiated);
}

// ---- the client bridge (PianoCdspGlink.h, the NPU lane's S3): a client kext's channel on this edge ----
// Requests queue under gBridgeLock and are drained by the DSP thread in serviceGlink (QcomGlink has one owner);
// a send that the DSP cannot take yet is retried on RX or watchdog wakes until the slot's deadline, then reported as -1.
constexpr unsigned kBridgeSlots = 8, kBridgeSendMs = 2000;
struct BridgeSlot {
    uint32_t cmd;             // 0 open, 1 send, 2 close
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size, intent_count;
    uint8_t *storage;
    PianoCdspGlinkClient client;
    void *client_context;
    const void *data;
    uint32_t length;
    uint64_t deadline;        // mach_absolute_time when the send retries stop
    uint32_t done;            // sends and closes complete under gBridgeLock
    int32_t status;
    uint8_t used;
};
BridgeSlot gBridge[kBridgeSlots];
IOLock *gBridgeLock;
unsigned gSlotWaiters;

// Caller and DSP worker hold gBridgeLock across every slot transition. The
// send buffer belongs to the caller until it removes its slot under that lock.
void bridgeComplete(BridgeSlot &slot, int status) {
    slot.status = status;
    slot.done = 1;
    IOLockWakeup(gBridgeLock, &slot.done, true);
}

void bridgeRelease(BridgeSlot &slot) {
    slot.used = 0;
    if (gSlotWaiters) IOLockWakeup(gBridgeLock, gBridge, false);
}

struct Bridge {PianoCdspGlinkClient client; void *context;};
Bridge *gBridgeByIndex[QCOM_GLINK_MAX_CHANNELS];  // live bridges, by QcomGlink channel index (freed at close/stop)

void bridgeState(void *context, QcomGlinkChannel *, int up) {
    Bridge *b = static_cast<Bridge *>(context);
    if (b->client.state) b->client.state(b->context, up);
}
void bridgeReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    Bridge *b = static_cast<Bridge *>(context);
    if (b->client.receive) b->client.receive(b->context, data, length);
}
const QcomGlinkClient gBridgeClient = {bridgeState, bridgeReceive};

// Called with the bridge lock held. Publish the complete command before unlocking.
BridgeSlot *bridgeSlot(uint32_t cmd, const char *name) {
    if (!name || (cmd != 2 && !piano_cdsp_glink_up())) return nullptr;
    const size_t length = strnlen(name, QCOM_GLINK_NAME);
    if (length == QCOM_GLINK_NAME) return nullptr;
    for (auto &slot : gBridge) {
        if (slot.used) continue;
        slot = {};
        memcpy(slot.name, name, length + 1);
        slot.cmd = cmd;
        slot.used = 1;
        return &slot;
    }
    return nullptr;
}

// The DSP thread's drain registers opens before processing sends and closes.
void bridgeDrain() {
    if (!gBridgeLock) return;
    IOLockLock(gBridgeLock);
    for (auto &s : gBridge) {
        if (!s.used || s.cmd != 0) continue;
        Bridge *b = static_cast<Bridge *>(IOMallocType(Bridge));
        if (b) {
            b->client = s.client;
            b->context = s.client_context;
            QcomGlinkChannel *ch = qcom_glink_channel(gGlink, s.name, s.intent_size, s.intent_count, s.storage,
                                                      &gBridgeClient, b, 1);
            if (ch) {
                gBridgeByIndex[ch - gGlink->channel] = b;
                // OPEN was queued after this pass's GLINK poll. Flush it on the next turn.
                __atomic_fetch_or(&gPending, kEvSend, __ATOMIC_RELEASE);
                if (ch->ack_due) say("GLINK: %s adopted a pending OPEN (remote %#x, local %#x)", s.name, ch->rcid, ch->lcid);
            } else {
                IOFreeType(b, Bridge);
            }
        }
        bridgeRelease(s);
    }
    bool retrying = false;
    for (auto &s : gBridge) {
        if (!s.used || s.done) continue;
        QcomGlinkChannel *ch = nullptr;
        for (auto &candidate : gGlink->channel)
            if (candidate.used && !strncmp(candidate.name, s.name, QCOM_GLINK_NAME)) {ch = &candidate; break;}
        if (s.cmd == 2) {
            if (ch) {
                const bool notify = mach_absolute_time() < s.deadline;
                if (qcom_glink_unregister(gGlink, ch, notify) == QcomGlinkAgain) {retrying = true; continue;}
                Bridge *&bridge = gBridgeByIndex[ch - gGlink->channel];
                if (bridge) {IOFreeType(bridge, Bridge); bridge = nullptr;}
            }
            bridgeComplete(s, 0);
            continue;
        }
        // A send stays queued until both an intent and FIFO room are available.
        const int rc = ch ? qcom_glink_send(gGlink, ch, s.data, s.length) : QcomGlinkNotOpen;
        if (rc == QcomGlinkAgain && mach_absolute_time() < s.deadline) {retrying = true; continue;}
        bridgeComplete(s, rc == QcomGlinkOk ? 0 : rc == QcomGlinkAgain ? -1 : -2);
    }
    __atomic_store_n(&gBridgeRetrying, retrying, __ATOMIC_RELEASE);
    IOLockUnlock(gBridgeLock);
}

// The DSP is going down: every live bridge's client is told, and the bridges are freed (the channels go with the
// next bring-up's qcom_glink_init). On the DSP thread.
void bridgeTeardown() {
    if (!gBridgeLock) return;
    IOLockLock(gBridgeLock);
    for (unsigned k = 0; k < QCOM_GLINK_MAX_CHANNELS; ++k) {
        if (gGlink->channel[k].used) qcom_glink_unregister(gGlink, &gGlink->channel[k], 0);
        if (gBridgeByIndex[k]) {IOFreeType(gBridgeByIndex[k], Bridge); gBridgeByIndex[k] = nullptr;}
    }
    for (unsigned i = 0; i < kBridgeSlots; ++i)
        if (gBridge[i].used && !gBridge[i].done) {
            if (gBridge[i].cmd != 0) {
                bridgeComplete(gBridge[i], gBridge[i].cmd == 1 ? -2 : 0);
            } else {
                bridgeRelease(gBridge[i]);
            }
        }
    __atomic_store_n(&gSessionCount, 0u, __ATOMIC_RELAXED);
    IOLockUnlock(gBridgeLock);
}

bool serviceGlink() {
    if (!gGlinkStarted) return false;
    if (!gGlink->rx.data) {
        uint32_t size = 0;
        if (volatile uint8_t *rx = item(kItemGlinkRx, &size); rx && size >= 8 && !(size & 7)) {
            qcom_glink_set_rx(gGlink, rx, size);
            say("GLINK: the DSP's FIFO is there (%u bytes)", size);
        }
    }
    const bool agreed = gGlink->version_agreed;
    const int received = qcom_glink_poll(gGlink);
    if (gGlink->broken) __atomic_store_n(&gEdgeUp, 0u, __ATOMIC_RELEASE);
    else if (gGlink->version_agreed) bridgeDrain();
    __atomic_store_n(&gGlinkStatus.agreed, gGlink->version_agreed, __ATOMIC_RELAXED);
    __atomic_store_n(&gGlinkStatus.broken, gGlink->broken, __ATOMIC_RELAXED);
    __atomic_store_n(&gGlinkStatus.rx, gGlink->rx_messages, __ATOMIC_RELAXED);
    __atomic_store_n(&gGlinkStatus.tx, gGlink->tx_messages, __ATOMIC_RELAXED);
    __atomic_store_n(&gGlinkStatus.unknown, gGlink->unknown_opens, __ATOMIC_RELAXED);
    __atomic_store_n(&gGlinkStatus.late, gGlink->late_opens, __ATOMIC_RELAXED);
    if (gGlink->broken) return received != 0;
    if (!agreed && gGlink->version_agreed) say("GLINK: version agreed (features %#x)", gGlink->features);
    if (gGlink->unknown_opens) {static uint32_t seen; if (gGlink->unknown_opens != seen) {seen = gGlink->unknown_opens; note("open: ", gGlink->unknown_names);}}
    if (gGlink->version_agreed && gStage == PIANO_CDSP_READY) {
        __atomic_store_n(&gEdgeUp, 1u, __ATOMIC_RELEASE);
        stage(PIANO_CDSP_GLINK);
        if (__atomic_load_n(&gHandedOver, __ATOMIC_ACQUIRE)) stage(PIANO_CDSP_HANDOVER);
    }
    return received != 0;
}

void service(uint32_t bits) {
    if (!(bits & (cdspirq::kPoll | cdspirq::kPolledBell | kEvSmp2p | kEvGlink | kEvSend))) return;
    const bool smp2p = serviceSmp2p();
    const bool glink = !(gSmp2pEvents & kFatal) && serviceGlink();
    if (gGlinkStarted) gGlinkWakes.record(bits, glink && !gGlink->broken);
    if (!__atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE)) return;
    // The handler can race the watchdog while it is reading the edge.
    const bool irq = (bits | __atomic_load_n(&gPending, __ATOMIC_ACQUIRE)) & cdspirq::kDoorbells;
    const bool fellBack = cdspirq::fellBack(gIrqMiss, bits, irq, smp2p || glink);
    __atomic_store_n(&gIrqMisses, gIrqMiss.total, __ATOMIC_RELAXED);
    if (fellBack) {
        // Mask CDSP's two receive IDs. PianoAdsp still owns the shared GIC line.
        disarmDoorbells();
        say("ipcc: %u consecutive missed doorbells, polling at %u ms", gIrqMiss.run, cdspirq::kPollMs);
    }
}

// Runs events until done() holds or ms pass; returns done(). A stop asked meanwhile ends the wait.
template <typename F> bool waitUntil(uint32_t ms, F done, bool interruptible = true, uint32_t maxSlice = UINT32_MAX) {
    uint64_t deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t left = 0;
        absolutetime_to_nanoseconds(deadline - now, &left);
        const uint32_t remaining = (uint32_t)(left / 1000000) + 1;
        service(waitEvents(remaining < maxSlice ? remaining : maxSlice));
        if (interruptible && __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) return done();
    }
    return true;
}

// ---- the bring-up ----
// The firmware comes from the device's own firmware partition ("modem:", modem_a then modem_b, read in place through
// PianoAdspFirmware's reader: image/cdsp_dtb.mdt + .bNN, image/cdsp.mdt + .bNN; never a blob in the repo).
int openPair(Image &dtb, Image &dsp, const char *&path) {
    path = "modem:cdsp_dtb";
    int rc = openImage(dtb, path);
    if (rc) return rc;
    path = "modem:cdsp";
    if ((rc = openImage(dsp, path))) release(dtb);
    return rc;
}
int openFirmware(Image &dtb, Image &dsp, const char *&path) {
    static const uint32_t pauses[] = {1, 2, 4, 8, 16, 30, 30, 30};
    for (unsigned i = 0;; ++i) {
        const int rc = openPair(dtb, dsp, path);
        if (!rc) return 0;
        if (rc != ENOENT && rc != ENXIO && rc != EIO) return rc;
        if (i == sizeof pauses / sizeof pauses[0]) return rc;
        if (!i) say("firmware not readable yet (%s: %d); trying again for about two minutes", path, rc);
        waitEvents(pauses[i] * 1000);
        if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) return -88;
    }
}

bool setLoadState(bool on) {
    PianoAossMailboxGuard mailbox;
    if (!mailbox.take()) return false;
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAoss.va), 0x400, kickAop, nullptr);
    if (!waitUntil(4000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0;}, on, cdspirq::kPollMs) ||
        gQmp.state != QcomQmpOpen) return false;

    const char *msg = on ? "{class: image, res: load_state, name: " PIANO_CDSP_LOAD_STATE_NAME ", val: on}"
                         : "{class: image, res: load_state, name: " PIANO_CDSP_LOAD_STATE_NAME ", val: off}";
    if (qcom_qmp_send(&gQmp, msg) != QcomQmpSending) return false;
    if (on) gLoadStateSent = true;  // the AOP can consume the request even if we miss the acknowledgment
    if (!waitUntil(1000, [] {return qcom_qmp_step(&gQmp) == QcomQmpOpen;}, on, cdspirq::kPollMs)) {
        qcom_qmp_abandon(&gQmp);
        return false;
    }
    gLoadStateSent = on;
    say("qmp: the AOP took load_state %s", on ? "on" : "off");
    return true;
}

bool shutdownDsp() {
    if (gDspImage.pasInitialized && shutdownPas(PIANO_CDSP_PAS)) gDspImage.pasInitialized = false;
    if (!gDspImage.pasInitialized && gDtbImage.pasInitialized && shutdownPas(PIANO_CDSP_PAS_DTB))
        gDtbImage.pasInitialized = false;
    return !gDspImage.pasInitialized && !gDtbImage.pasInitialized;
}

// Returns true when PAS, proxy votes, load_state and the images are down.
// DDR may still need asynchronous cleanup. A restart requires both.
// The order is the reverse of bring-up: PAS (DSP then DTB), votes, load_state, metadata.
bool tearDown() {
    __atomic_store_n(&gEdgeUp, 0u, __ATOMIC_RELEASE);
    bridgeTeardown();
    // Start withdrawal before PAS shutdown. A previously triggered TCS may still be completing.
    gDdr.stop(kRscIo);
    gGlinkStarted = false;
    disarmDoorbells();
    gPollEdge = false;
    gSmp2pEvents = 0;
    gSlave = 0;
    const bool pasDown = shutdownDsp();
    if (pasDown) {
        dropProxyVotes();
        if (gBcmHeld) voteBcm(false);
        if (gLoadStateSent && !setLoadState(false)) say("qmp: load_state off was not acknowledged");
        release(gDtbImage);
        release(gDspImage);
    } else {
        say("shutdown incomplete: keeping PAS state, metadata and votes for cleanup retry");
    }
    __atomic_store_n(&gHandedOver, 0u, __ATOMIC_RELEASE);
    gDdr.finishStop(kRscIo, [](unsigned ms) { IOSleep(ms); });
    __atomic_store_n(&gUp, 0u, __ATOMIC_RELEASE);
    const bool released = !gCxHeld && !gMxcHeld && !gNspHeld && !gBcmHeld && !gXoHeld && !gLoadStateSent &&
                          !gDtbImage.file && !gDtbImage.meta && !gDtbImage.metaPrepared && !gDspImage.file &&
                          !gDspImage.meta && !gDspImage.metaPrepared;
    const bool complete = pasDown && released;
    if (complete) __atomic_store_n(&gSlaveBits, -1, __ATOMIC_RELEASE);  // the cached inbound bits are stale after a full tear-down
    return complete;
}

// firstBoot: 1 only for the first bring-up of the boot; a restart after a stop and the one retry after a tear-down are
// not subject to the "DSP is running already" guard (PianoCdspPlan.c piano_cdsp_already_running).
bool bringUp(bool firstBoot) {
    gText[0] = 0;
    gError = 0;
    if (gDdr.installed || gDspImage.pasInitialized || gDtbImage.pasInitialized) {
        if (!tearDown() || gDdr.installed) {
            fail(PIANO_CDSP_STOPPED, -EIO);
            return false;
        }
    }
    const char *path = nullptr;
    PianoCdspImage images[2];
    piano_cdsp_images(images);
    if (!begin(PIANO_CDSP_FIRMWARE, "modem_a (else modem_b) image/ through NativeUfs, read only")) return false;
    int rc = openFirmware(gDtbImage, gDspImage, path);
    if (rc == -88) return false;  // a stop during the retries
    if (rc) {note("fw: ", path); fail(PIANO_CDSP_FIRMWARE, rc); return false;}
    say("firmware: %s (%u KiB, %u segments; DTB image %u segments)", path, (uint32_t)(gDspImage.size >> 10), gDspImage.mdt.count,
        gDtbImage.mdt.count);
    stage(PIANO_CDSP_FIRMWARE);
    const int32_t slave = __atomic_load_n(&gSlaveBits, __ATOMIC_ACQUIRE);
    if (piano_cdsp_already_running(firstBoot ? 1 : 0, slave)) {
        note("", "the DSP is running already");
        fail(PIANO_CDSP_FIRMWARE, -114);
        release(gDtbImage); release(gDspImage);
        return false;
    }

    // Our SMP2P item, before the DSP starts (it looks for it at boot).
    if (!begin(PIANO_CDSP_SMP2P, "SMEM item 432 (master-kernel outbound) under TCSR mutex 3 (0x1f43000)")) {release(gDtbImage); release(gDspImage); return false;}
    if ((rc = allocItem(kItemOut, QCOM_SMP2P_ITEM_BYTES))) {fail(PIANO_CDSP_SMP2P, rc); release(gDtbImage); release(gDspImage); return false;}
    uint32_t outBytes = 0;
    volatile uint8_t *out = item(kItemOut, &outBytes);
    if (!out || outBytes < QCOM_SMP2P_ITEM_BYTES) {fail(PIANO_CDSP_SMP2P, -EIO); return false;}
    qcom_smp2p_init_out(&gP2p, reinterpret_cast<volatile uint32_t *>(out), 0, kRemotePid);
    gStopEntry = qcom_smp2p_add_entry(&gP2p, "master-kernel");
    stage(PIANO_CDSP_SMP2P);
    if (!begin(PIANO_CDSP_DOORBELLS, "IPCC 0x406000: shared receive IRQ with a bounded SMEM poll")) {release(gDtbImage); release(gDspImage); return false;}
    gPollEdge = true;
    gIrqMiss.delivered();
    updateDoorbells();  // register before enabling either CDSP receive ID
    ipccWrite(kIpccSend, ipccId(kClientCdsp, kSignalSmp2p), "SEND CDSP SMP2P");
    stage(PIANO_CDSP_DOORBELLS);

    if (gKnobs.qmp) {
        if (!begin(PIANO_CDSP_LOAD_STATE, "AOSS QMP 0xc300000 (polled): open, then {class: image, res: load_state, name: cdsp, val: on}")) {
            release(gDtbImage); release(gDspImage); return false;
        }
        if (!setLoadState(true)) {fail(PIANO_CDSP_LOAD_STATE, -EIO); return false;}
        stage(PIANO_CDSP_LOAD_STATE);
    } else {
        say("step %d (%s) skipped: piano-cdsp-qmp=0", PIANO_CDSP_LOAD_STATE, piano_cdsp_stage_name(PIANO_CDSP_LOAD_STATE));
    }

    if (gKnobs.rpmh) {
        if (!begin(PIANO_CDSP_RAILS, "shared CX and MXC, NSP and CO0 through apps RSC DRV-2")) {
            release(gDtbImage); release(gDspImage); return false;
        }
        struct CmdDbCopy {uint8_t *bytes = static_cast<uint8_t *>(IOMallocData(kCmdDbSize)); ~CmdDbCopy() {if (bytes) IOFreeData(bytes, kCmdDbSize);}} copy;
        uint8_t *const db = copy.bytes;
        if (!db || !readCmdDb(db) || qcom_cmd_db_find(db, kCmdDbSize, "mxc.lvl", &gMxc) ||
            qcom_cmd_db_find(db, kCmdDbSize, "nsp.lvl", &gNsp) ||
            piano_mm_cmd_db(db, kCmdDbSize, PIANO_CDSP_BCM_NAME, PIANO_MM_SLAVE_BCM, &gCo0Address, nullptr, nullptr) ||
            qcom_rpmh_level_index(&gMxc, UINT32_MAX, &gMxcIdx) || qcom_rpmh_level_index(&gNsp, UINT32_MAX, &gNspIdx)) {
            fail(PIANO_CDSP_RAILS, -2); release(gDtbImage); release(gDspImage); return false;
        }
        if (!gXoHeld) {
            gXoAddress = 0;
            piano_mm_cmd_db(db, kCmdDbSize, "xo.lvl", PIANO_MM_SLAVE_ARC, &gXoAddress, nullptr, nullptr);
        }
        readDdrBcms(db);
        say("MXC proxy level %#x through shared votes, NSP proxy index %u, CO0 at %#x (enable word %#x)",
            gMxc.levels[gMxcIdx], gNspIdx, gCo0Address, PIANO_CDSP_CO0_ON);
        if ((rc = setMxcProxy(gMxc.levels[gMxcIdx])) || (rc = setCxProxy(true)) || (rc = voteNsp(true)) ||
            (rc = voteBcm(true)) || (rc = acquireXo())) {
            fail(PIANO_CDSP_RAILS, rc);
            dropProxyVotes();
            if (gBcmHeld) voteBcm(false);
            release(gDtbImage); release(gDspImage); return false;
        }
        stage(PIANO_CDSP_RAILS);
    } else {
        say("step %d (%s) skipped: piano-cdsp-rpmh=0 (the rails stay where the boot stages and the AOP left them)",
            PIANO_CDSP_RAILS, piano_cdsp_stage_name(PIANO_CDSP_RAILS));
    }

    if (!startImage(gDtbImage, images[0], PIANO_CDSP_DTB_META) ||
        !startImage(gDspImage, images[1], PIANO_CDSP_DSP_META)) return false;
    if (!begin(PIANO_CDSP_READY, "SMP2P item 94 slave-kernel ready (bit 1) or fatal (bit 0), at most 5 s")) {release(gDtbImage); release(gDspImage); return false;}
    const uint64_t began = mach_absolute_time();
    const bool ready = waitUntil(5000, [] {return (gSmp2pEvents & (kReady | kFatal)) != 0;});
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    gReadyMs = (uint32_t)(ns / 1000000);
    release(gDtbImage);
    release(gDspImage);  // the metadata may go once the images are authenticated
    if (!ready || (gSmp2pEvents & kFatal)) {
        noteCrash();
        fail(PIANO_CDSP_READY, ready ? -5 : -60);
        return false;
    }
    say("ready after %u ms", gReadyMs);
    stage(PIANO_CDSP_READY);
    return true;
}

bool startGlink() {
    if (!begin(PIANO_CDSP_GLINK, "CDSP SMEM edge and version exchange")) return false;
    say("GLINK: SMEM items %u (descriptor) and %u (our FIFO, %u bytes); the DSP's FIFO is item %u", kItemGlinkDesc, kItemGlinkTx,
        kGlinkFifo, kItemGlinkRx);
    int rc = allocItem(kItemGlinkDesc, 32);
    if (!rc) rc = allocItem(kItemGlinkTx, kGlinkFifo);
    uint32_t size = 0, descBytes = 0;
    volatile uint8_t *desc = item(kItemGlinkDesc, &descBytes), *txf = item(kItemGlinkTx, &size);
    if (rc || !desc || descBytes < 4 * sizeof(uint32_t) || !txf || size < 32 || (size & 7)) {
        fail(PIANO_CDSP_GLINK, rc ? rc : -EIO);
        return false;
    }
    QcomGlinkFifo tx, rx;
    piano_cdsp_glink_wire(reinterpret_cast<const volatile uint32_t *>(desc), txf, size, &tx, &rx);
    qcom_glink_init(gGlink, tx, rx, kickGlink, nullptr);
    gGlinkStarted = true;
    say("GLINK: our FIFO %u bytes, starting version exchange", size);
    serviceGlink();
    return true;
}

// The stop handshake: master-kernel stop bit, wait for the slave's stop-ack, then the PAS shutdowns and the BCM vote
// off. Bounded (2 s for the ack); a DSP that does not answer is left to the shutdown calls.
void stopHandshake() {
    __atomic_store_n(&gEdgeUp, 0u, __ATOMIC_RELEASE);
    gGlinkStarted = false;
    bridgeTeardown();
    const bool running = __atomic_load_n(&gUp, __ATOMIC_ACQUIRE);
    if (gStopEntry >= 0 && running) {
        serviceSmp2p();
        gSmp2pEvents &= ~PIANO_CDSP_STOP_WAIT;
        say("stop: master-kernel stop bit, waiting for stop-ack (at most 2 s)");
        if (qcom_smp2p_update(&gP2p, gStopEntry, PIANO_CDSP_STOP_SET, PIANO_CDSP_STOP_SET)) kickSmp2p();
        const bool acked = waitUntil(2000, [] {return (gSmp2pEvents & (PIANO_CDSP_STOP_WAIT | kFatal)) != 0;});
        say("stop: stop-ack %s", acked && (gSmp2pEvents & PIANO_CDSP_STOP_WAIT) ? "seen" : "absent, proceeding to PAS shutdown");
    }
    if (gStopEntry >= 0 && qcom_smp2p_update(&gP2p, gStopEntry, PIANO_CDSP_STOP_SET, 0)) kickSmp2p();
    const bool complete = tearDown();
    gSlave = 0;
    gP2p = {};
    gStopEntry = -1;
    if (gDdr.installed) say("rsc: DDR withdrawal pending, retaining ownership and deferring restart");
    if (!complete) fail(PIANO_CDSP_STOPPED, -EIO);
    else {
        gStage = PIANO_CDSP_STOPPED;
        gStops = gStops + 1;
        say("stop: the CDSP is down");
    }
}

// A system sleep with the CDSP up (piano_cdsp_sleeps_running has the why): our votes for it go, it stays loaded, and its edge, its
// FastRPC processes and their memory with it. An idle CDSP has withdrawn its own votes. The kernel clears its doorbells while the
// tablet sleeps (k27 0206), so the edge is read once at the wake. False: the whole stop is due.
struct SleepPort {
    bool stopping() const { return __atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE); }
    void finish(PianoCdspStopWait &event) const { kStopClock.finish(event); }
    void clearStop() const { __atomic_store_n(&gStopRequested, 0u, __ATOMIC_RELEASE); }
    void wait() const { waitEvents(0); }
};
bool sleepWithCdspUp() {
    SleepPort port;
    if (port.stopping() || !piano_cdsp_sleeps_running(__atomic_load_n(&gUp, __ATOMIC_ACQUIRE), __atomic_load_n(&gHandedOver, __ATOMIC_ACQUIRE),
                                                      (gSmp2pEvents & kFatal) != 0, gGlink->broken))
        return false;
    const bool co0 = gBcmHeld;
    const bool ddrOff = gDdr.pause(kRscIo, [](unsigned ms) { IOSleep(ms); });
    const bool co0Off = !co0 || !voteBcm(false);
    gSleepsUp = gSleepsUp + 1;
    say("sleep %u: the CDSP stays up; our votes for it: DDR %s, CO0 %s", gSleepsUp, ddrOff ? "off" : "NOT CONFIRMED off",
        co0Off ? "off" : "NOT CONFIRMED off");
    if (!gActive.holdUntilRestart(port)) {
        __atomic_store_n(&gStopRequested, 1u, __ATOMIC_RELEASE);  // a wait of the sleep may have cleared the service's own request
        return false;
    }
    if (co0) voteBcm(true);
    service(kEvSend);
    return true;
}

void runCdsp() {
    thread_set_thread_name(current_thread(), "piano-cdsp");
    if (!gStage) {
        PianoCdspImage images[2];
        piano_cdsp_images(images);
        for (const auto &image : images) {
            const char *why = nullptr;
            if (!pianoram::firmwareReserved(image.base, image.size, pianoram::managedPageNumber, nullptr, &why)) {
                say("%s carve-out refused: %s", image.name, why);
                fail(PIANO_CDSP_MAPPED, -EINVAL);
                return;
            }
        }
        if (!mapAll()) {fail(PIANO_CDSP_MAPPED, gError); return;}
        stage(PIANO_CDSP_MAPPED);
        survey();
        stage(PIANO_CDSP_SURVEYED);
    }
    bool first = true;
    while (!__atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gBringingUp, 1u, __ATOMIC_RELEASE);
        if (first && gKnobs.delay) {
            say("waiting %u s before the bring-up (piano-cdsp-delay)", gKnobs.delay);
            for (uint32_t s = 0; s < gKnobs.delay && !__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE); ++s) waitEvents(1000);
        }
        first = false;
        bool up = false;
        if (bringUp(first)) {
            up = startGlink();
            if (!up) tearDown();
        } else {
            // One bounded retry after a full tear-down (PianoCdspPlan.c): once per boot, not after a stop, and only
            // when tearDown() released the PAS images, votes, load_state and metadata.
            const int firstStage = gStage, firstError = gError;
            const bool complete = tearDown() && !gDdr.installed;
            const bool stop = __atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) != 0;
            const int firstStep = firstStage < 0 ? -firstStage : firstStage;
            if (piano_cdsp_retry_after_teardown(&gRetry, complete ? 1 : 0, stop ? 1 : 0, firstStage, firstError)) {
                say("retrying bring-up (attempt 2/2): step %d (%s) failed, error %d; tear-down complete", firstStep,
                    piano_cdsp_stage_name(firstStage), firstError);
                up = bringUp(false) && startGlink();
                if (!up) {
                    const int secondStage = gStage, secondError = gError;
                    const bool complete2 = tearDown() && !gDdr.installed;
                    piano_cdsp_retry_after_teardown(&gRetry, complete2 ? 1 : 0, 0, secondStage, secondError);
                    say("bring-up retry failed: parking (step %d (%s), error %d; first failure step %d (%s), error %d%s)",
                        secondStage < 0 ? -secondStage : secondStage, piano_cdsp_stage_name(secondStage), secondError, firstStep,
                        piano_cdsp_stage_name(firstStage), firstError, complete2 ? "" : "; tear-down incomplete");
                }
            } else if (stop) {
                say("bring-up not retried: stop requested (first failure step %d (%s), error %d)", firstStep,
                    piano_cdsp_stage_name(firstStage), firstError);
            } else {
                say("bring-up not retried: tear-down incomplete (first failure step %d (%s), error %d)", firstStep,
                    piano_cdsp_stage_name(firstStage), firstError);
            }
        }
        if (up) __atomic_store_n(&gUp, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gBringingUp, 0u, __ATOMIC_RELEASE);
        // Service the edge until a stop is requested.
        while (__atomic_load_n(&gUp, __ATOMIC_ACQUIRE)) {
            service(waitEvents(1000));
            ddrTick();
            if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE) && !sleepWithCdspUp()) break;
            if ((gSmp2pEvents & kFatal) || gGlink->broken) {
                fail((gSmp2pEvents & kFatal) ? PIANO_CDSP_READY : PIANO_CDSP_GLINK, -EIO);
                tearDown();
                break;
            }
        }
        if (__atomic_load_n(&gStopRequested, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&gStopRequested, 0u, __ATOMIC_RELEASE);
            stopHandshake();
        }
        // Keep kOn queued through a timed-out suspend. No new bring-up can
        // replace the BCM parameters before the old vote is withdrawn.
        while (!__atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE)) {
            if (!gDdr.installed) {
                if (gActive.active()) kStopClock.finish(gActive);
                __atomic_store_n(&gStopRequested, 0u, __ATOMIC_RELEASE);
                if (gActive.takeRestart()) break;
            }
            waitEvents(gDdr.installed ? PianoCdspDdr::retryMs : 0);
            if (gDdr.installed && !__atomic_load_n(&gServiceStopping, __ATOMIC_ACQUIRE) && gDdr.stop(kRscIo))
                say("rsc: deferred DDR withdrawal confirmed");
        }
    }
}

void cdspThread(void *, wait_result_t) {
    runCdsp();
    if (gDdr.installed) say("stop: DDR withdrawal still pending, transferring to delayed retry");
    gDdr.handoff(gWithdrawal);
    kStopClock.finish(gActive);
    kStopClock.finish(gThreadRunning);
}

extern "C" void piano_cdsp_start(void) {
    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL)) return;
    PE_parse_boot_argn("piano-cdsp", &gKnobs.enabled, sizeof gKnobs.enabled);
    if (PIANO_DSP_MEMORY_CDSP_CARVEOUT || !piano_cdsp_requested(&gKnobs)) {
        IOLog("PianoCdsp: inert (piano-cdsp=%u; no window mapped, no vote, no secure call)\n", gKnobs.enabled);
        return;
    }
    PE_parse_boot_argn("piano-cdsp-delay", &gKnobs.delay, sizeof gKnobs.delay);
    PE_parse_boot_argn("piano-cdsp-stop", &gKnobs.stop, sizeof gKnobs.stop);
    PE_parse_boot_argn("piano-cdsp-qmp", &gKnobs.qmp, sizeof gKnobs.qmp);
    PE_parse_boot_argn("piano-cdsp-rpmh", &gKnobs.rpmh, sizeof gKnobs.rpmh);
    PE_parse_boot_argn("piano-cdsp-trace", &gKnobs.trace, sizeof gKnobs.trace);
    PE_parse_boot_argn("piano-cdsp-map", &gKnobs.map, sizeof gKnobs.map);
    PE_parse_boot_argn("piano-cdsp-load-first", &gKnobs.loadFirst, sizeof gKnobs.loadFirst);
    PE_parse_boot_argn("piano-cdsp-irq", &gKnobs.irq, sizeof gKnobs.irq);
    uint32_t fastrpc = 1, fastrpcIrq = 1;  // piano-fastrpc defaults on (S47+)
    PE_parse_boot_argn("piano-fastrpc", &fastrpc, sizeof fastrpc);
    PE_parse_boot_argn("piano-fastrpc-irq", &fastrpcIrq, sizeof fastrpcIrq);
    gKnobs.irq = cdspirq::requested(gKnobs.irq, fastrpc == 1, fastrpcIrq);
    PE_parse_boot_argn(PIANO_RPMH_IRQ_ONLY_ARG, &gRpmhIrqOnly, sizeof gRpmhIrqOnly);
    Sm8750RpmhSetIrqOnly(gRpmhIrqOnly);  // same board-wide setting, including when the GPU is inactive
    if (gKnobs.delay > 600) gKnobs.delay = 600;
    if (gKnobs.map > 2) gKnobs.map = 0;
    gKnobs.loadFirst = gKnobs.loadFirst == 1;
    say("bring-up: delay %u s, stop before step %u%s, AOSS load_state %s, votes %s, trace %s, carveouts %s, segments %s, doorbell irq %s",
        gKnobs.delay, gKnobs.stop, gKnobs.stop ? "" : " (none)", gKnobs.qmp ? "on" : "off", gKnobs.rpmh ? "on" : "off",
        gKnobs.trace ? "on" : "off", carveoutCacheName(), gKnobs.loadFirst ? "before init_image (load-first)" : "after mem_setup",
        gKnobs.irq ? "on (shared)" : "off (polled)");
    gGlink = IONewZero(QcomGlink, 1);
    if (!gGlink) {fail(PIANO_CDSP_MAPPED, -ENOMEM); return;}
    gScmLock = IOLockAlloc();
    if (!gScmLock) {fail(PIANO_CDSP_MAPPED, -12); return;}
    // Publish the edge to client entry points before starting the worker.
    __atomic_store_n(&gBridgeLock, IOLockAlloc(), __ATOMIC_RELEASE);
    if (!gBridgeLock) say("bridge lock: not allocated; no client kext channel");
    mapWindow(gDiagGicd, kDiagGicd, 0x10000);
    mapWindow(gDiagGicr, kDiagGicr, kDiagGicrStride * kDiagCpus);
    scmGicLog(true, nullptr);  // prove the diagnostic mappings and reads once on the good path, before any SCM wait
    Sm8750ScmInit(&gScm, &gScmOps);
    gScm.budget_us = 30u * 1000u * 1000u;  // a large image's authentication takes longer than the default second
    piano_cdsp_retry_init(&gRetry);
    thread_t thread = nullptr;
    gWithdrawal.call = thread_call_allocate_with_options(retryWithdrawal, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                         THREAD_CALL_OPTIONS_ONCE);
    if (!gWithdrawal.call) say("rsc: no withdrawal call, disabling active-session DDR votes");
    gActive.begin();
    gThreadRunning.begin();
    if (kernel_thread_start(cdspThread, nullptr, &thread) != KERN_SUCCESS) {
        gWithdrawal.dispose();
        kStopClock.finish(gActive);
        kStopClock.finish(gThreadRunning);
        fail(PIANO_CDSP_MAPPED, -7);
        return;
    }
    thread_deallocate(thread);
}

// Write directly to the sysctl reader's buffer. Split the lines to bound the outgoing varargs frame.
__attribute__((noinline)) void statusDetails(pianoobserve::Text &text) {
    char crash[80];
    readCrashReason(crash, sizeof crash);
    text.add("scm x0=%lld x1=%#llx crash=\"%s\" text=\"%s\"\n",
             (long long)gScmX0, (unsigned long long)gScmX1, crash, (const char *)gText);
    adspipcc::CdspStats irq;
    piano_adsp_ipcc_cdsp_stats(&irq);
    text.add("ipcc requested=%u armed=%u entries=%llu taken=%llu cdsp_smp2p=%llu cdsp_glink=%llu watchdogs=%llu poll_wakes=%llu misses=%u\n",
             gKnobs.irq, __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE) ? 1u : 0u, (unsigned long long)irq.entries,
             (unsigned long long)irq.taken, (unsigned long long)irq.smp2p, (unsigned long long)irq.glink,
             (unsigned long long)__atomic_load_n(&gIrqWatchdogs, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gPollWakes, __ATOMIC_RELAXED),
             __atomic_load_n(&gIrqMisses, __ATOMIC_RELAXED));
    char firstFail[48] = "none";
    if (gRetry.failures) {
        snprintf(firstFail, sizeof firstFail, "%d (%s) error=%d", gRetry.first_stage < 0 ? -gRetry.first_stage : gRetry.first_stage,
                 piano_cdsp_stage_name(gRetry.first_stage), (int)gRetry.first_error);
    }
    text.add("bringup retries=%u failures=%u first_fail=%s\n", gRetry.retries, gRetry.failures, firstFail);
}

void statusText(pianoobserve::Text &text) {
    text.add("piano-cdsp version=1 enabled=%u stage=%d (%s) error=%d up=%u bringing_up=%u handed_over=%u stops=%u sleeps_up=%u\n",
             gKnobs.enabled, (int)gStage, piano_cdsp_stage_name((int)gStage), (int)gError, __atomic_load_n(&gUp, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gBringingUp, __ATOMIC_ACQUIRE), __atomic_load_n(&gHandedOver, __ATOMIC_ACQUIRE), gStops, gSleepsUp);
    text.add("slave=%d ready_ms=%u fatal_reports=%u glink agreed=%u broken=%u rx=%u tx=%u unknown_opens=%u late_opens=%u\n",
             __atomic_load_n(&gSlaveBits, __ATOMIC_ACQUIRE), gReadyMs, gRestarts,
             __atomic_load_n(&gGlinkStatus.agreed, __ATOMIC_RELAXED), __atomic_load_n(&gGlinkStatus.broken, __ATOMIC_RELAXED),
             __atomic_load_n(&gGlinkStatus.rx, __ATOMIC_RELAXED), __atomic_load_n(&gGlinkStatus.tx, __ATOMIC_RELAXED),
             __atomic_load_n(&gGlinkStatus.unknown, __ATOMIC_RELAXED), __atomic_load_n(&gGlinkStatus.late, __ATOMIC_RELAXED));
    text.add("votes cx=%u mxc=%u nsp=%u co0=%u xo=%u mxc_idx=%u nsp_idx=%u bcm=%#x bcm_addr=%#x rpmh_irq_only=%u "
             "ddr=%u sessions=%u hot=%u ddr_votes=%u ddr_releases=%u ddr_errors=%u\n",
             gCxHeld ? 1u : 0u, gMxcHeld ? 1u : 0u, gNspHeld ? 1u : 0u, gBcmHeld ? 1u : 0u, gXoHeld ? 1u : 0u, gMxcIdx,
             gNspIdx, gCo0Address ? PIANO_CDSP_CO0_ON : 0, gCo0Address, gRpmhIrqOnly,
             (unsigned)__atomic_load_n(&gDdr.installed, __ATOMIC_RELAXED), __atomic_load_n(&gSessionCount, __ATOMIC_RELAXED),
             (unsigned)__atomic_load_n(&gDdr.hot, __ATOMIC_RELAXED), __atomic_load_n(&gDdr.votes, __ATOMIC_RELAXED),
             __atomic_load_n(&gDdr.releases, __ATOMIC_RELAXED), __atomic_load_n(&gDdr.errors, __ATOMIC_RELAXED));
    statusDetails(text);
}

extern "C" void piano_cdsp_status_text(char *out, size_t capacity) {
    pianoobserve::Text text = {out, capacity};
    statusText(text);
}
}  // namespace

int piano_cdsp_glink_open(const char *name, uint32_t intentSize, uint32_t intentCount, uint8_t *storage,
                         const PianoCdspGlinkClient *client, void *context) {
    if (!__atomic_load_n(&gBridgeLock, __ATOMIC_ACQUIRE) || !client || !client->receive || !storage) return -2;
    IOLockLock(gBridgeLock);
    BridgeSlot *slot = piano_cdsp_glink_up() ? bridgeSlot(0, name) : nullptr;
    if (slot) {
        slot->intent_size = intentSize;
        slot->intent_count = intentCount;
        slot->storage = storage;
        slot->client = *client;
        slot->client_context = context;
    }
    IOLockUnlock(gBridgeLock);
    if (slot) wake(kEvSend);
    return slot ? 0 : -2;
}

int piano_cdsp_glink_send(const char *name, const void *data, uint32_t length) {
    if (!__atomic_load_n(&gBridgeLock, __ATOMIC_ACQUIRE) || !data) return -2;
    IOLockLock(gBridgeLock);
    BridgeSlot *slot = piano_cdsp_glink_up() ? bridgeSlot(1, name) : nullptr;
    if (!slot) {IOLockUnlock(gBridgeLock); return -2;}
    slot->data = data;
    slot->length = length;
    clock_interval_to_deadline(kBridgeSendMs, kMillisecondScale, &slot->deadline);
    wake(kEvSend);
    while (!slot->done && piano_cdsp_glink_up() && mach_absolute_time() < slot->deadline)
        IOLockSleepDeadline(gBridgeLock, &slot->done, slot->deadline, THREAD_UNINT);
    const int status = slot->done ? (int32_t)slot->status : piano_cdsp_glink_up() ? -1 : -2;
    bridgeRelease(*slot);
    IOLockUnlock(gBridgeLock);
    return status;
}

void piano_cdsp_glink_fastrpc_clients(uint32_t count) {
    if (__atomic_exchange_n(&gSessionCount, count, __ATOMIC_RELEASE) != count) wake(kEvSend);
}

void piano_cdsp_glink_stats(PianoCdspGlinkStats *out) {
    out->irq_wakes = __atomic_load_n(&gGlinkWakes.irq, __ATOMIC_RELAXED);
    out->poll_fallbacks = __atomic_load_n(&gGlinkWakes.recovered, __ATOMIC_RELAXED);
    out->requested = gKnobs.irq;
    out->armed = __atomic_load_n(&gIrqArmed, __ATOMIC_ACQUIRE);
}

int piano_cdsp_glink_up(void) {
    return __atomic_load_n(&gEdgeUp, __ATOMIC_ACQUIRE) != 0;
}

int piano_cdsp_glink_close(const char *name) {
    if (!__atomic_load_n(&gBridgeLock, __ATOMIC_ACQUIRE) || !name || strnlen(name, QCOM_GLINK_NAME) == QCOM_GLINK_NAME) return -2;
    IOLockLock(gBridgeLock);
    BridgeSlot *slot = nullptr;
    while (!slot) {
        bool registered = false;
        for (unsigned i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i)
            if (gBridgeByIndex[i] && !strcmp(gGlink->channel[i].name, name)) registered = true;
        for (const auto &request : gBridge)
            if (request.used && request.cmd == 0 && !strcmp(request.name, name)) registered = true;
        if (!registered) {IOLockUnlock(gBridgeLock); return 0;}
        slot = bridgeSlot(2, name);
        if (slot) break;
        ++gSlotWaiters;
        IOLockSleep(gBridgeLock, gBridge, THREAD_UNINT);
        --gSlotWaiters;
    }
    clock_interval_to_deadline(kBridgeSendMs, kMillisecondScale, &slot->deadline);
    wake(kEvSend);
    // The worker forces local detach at the deadline, or on teardown.
    while (!slot->done) IOLockSleep(gBridgeLock, &slot->done, THREAD_UNINT);
    bridgeRelease(*slot);
    IOLockUnlock(gBridgeLock);
    return 0;
}

IOService *PianoCdsp::probe(IOService *provider, SInt32 *score)
{
    PE_parse_boot_argn("piano-cdsp", &gKnobs.enabled, sizeof gKnobs.enabled);
    if (PIANO_DSP_MEMORY_CDSP_CARVEOUT || !piano_cdsp_requested(&gKnobs) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
    return IOService::probe(provider, score);
}

// machdep.piano_cdsp_state (root only, read only): the state the console lines report, in one read.
int sysctlCdspState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return pianoobserve::readOnly(req, statusText);
}

bool PianoCdsp::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    setProperty("piano-cdsp", gKnobs.enabled, 32);
    powerCall = thread_call_allocate_with_options(powerAck, this, THREAD_CALL_PRIORITY_KERNEL_HIGH,
                                                  THREAD_CALL_OPTIONS_ONCE);
    if (!powerCall) return false;
    piano_cdsp_start();
    static struct sysctl_oid stateOid;
    pianoobserve::registerReadOnly(stateOid, "piano_cdsp_state", 0, sysctlCdspState);
    if (pianopower::join(this) != kIOReturnSuccess) say("power tree join failed: our votes for the CDSP stay in a system sleep");
    registerService();
    return true;
}

#include "PianoCdspPower.h"

OSDefineMetaClassAndStructors(PianoCdsp, IOService)
