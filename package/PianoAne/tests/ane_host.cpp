// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoAne host tests: the transport core, the bound rules, the no-helper replies, the open rules, the property tables
// and the trace ring. run-ane-host.sh builds and runs them under ASan+UBSan and under TSan; with an argument the binary
// also writes a version-2 trace snapshot there for read_trace.py. Standalone (scripts/ci/self-tests.py):
//   c++ -std=c++17 -Wall -Wextra -Werror -O1 -pthread -I.. ane_host.cpp -o /tmp/ane_host && /tmp/ane_host
#include "PianoAneAbi.h"
#include "PianoAneControl.h"
#include "PianoAneProperties.h"
#include "PianoAneTrace.h"
#include "PianoAneTransport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <variant>
#include <vector>

using namespace pianoane;
using namespace pianoane::transport;

static std::atomic<unsigned> checks{0};
#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::abort(); \
    } \
} while (false)

// ---------------------------------------------------------------------------------------------------------------
// The test Env: allocation and every IOKit side effect counted.

struct Ledger {
    std::mutex lock;
    long allocations = 0;
    long frees = 0;
    std::map<uint64_t, int> kextReleases;    // wake port -> releaseAsyncReference64 calls
    std::map<uint64_t, int> ipcReleases;     // wake port -> released by IPC (the call returned an error)
    struct Sent {
        uint32_t result;
        std::vector<uint64_t> args;
        uint64_t ref[8];                      // the reference after setAsyncReference64
    };
    std::map<uint64_t, std::vector<Sent>> sends;   // wake port -> messages
    long clientReleases = 0;
    long callerMapReleases = 0;
    long surfaceMapReleases = 0;
    std::vector<std::pair<uint32_t, uint32_t>> undoneLocks;
    std::vector<std::string> order;          // drain order of side-effect kinds
    bool recordOrder = false;
    uint64_t armedUs = 0;                    // the deadline timer's last arm (armTimer)
    long arms = 0;
};
static Ledger ledger;

// A model of IOSurfaceSharedEvent, as unkind as the tablet's binary (W-131 review): port names per task (the user
// client stands for its task), a completed value, the references (the client's own, one per retain of the kext, one
// per notification), the values the kext signalled, and the notifications: each fires once, when its value is
// reached, never inline (Harness::fire() is the IOSurface event work loop), and passes the value it was REGISTERED
// with. There is no cancel: a notification stays until it fires, a failed registration's too. Freeing the client's own
// reference signals the event to ~0 (every notification fires; the port name is gone).
struct FakeEvent {
    uint64_t value = 0;
    long refs = 1;
    bool clientHolds = true;                 // the client's own reference (its port name)
    std::vector<uint64_t> signals;
    struct Listener {
        uint64_t id;
        uint64_t value;
    };
    std::vector<Listener> listeners;
};
struct EventWorld {
    std::mutex lock;
    std::map<std::pair<const void *, uint32_t>, std::unique_ptr<FakeEvent>> ports;
    long resolves = 0;
    long releases = 0;
    long registrations = 0;
    long failRegistration = -1;              // this registration (0-based) fails with kReturnNoMemory
};
static EventWorld world;

struct TestEnv {
    // IOSurfaceSharedEvent::retainFromTask(task, port): a retained event of the task, or null.
    static void *resolveEvent(void *client, uint32_t port)
    {
        std::lock_guard<std::mutex> hold(world.lock);
        auto it = world.ports.find({client, port});
        if (it == world.ports.end() || !it->second->clientHolds) return nullptr;
        ++it->second->refs;
        ++world.resolves;
        return it->second.get();
    }
    static uint64_t eventValue(void *event)
    {
        std::lock_guard<std::mutex> hold(world.lock);
        return static_cast<FakeEvent *>(event)->value;
    }
    static void signalEvent(void *event, uint64_t value)
    {
        {
            std::lock_guard<std::mutex> hold(world.lock);
            auto *e = static_cast<FakeEvent *>(event);
            CHECK(e->refs > long(e->clientHolds));   // signalled only while the kext holds it
            if (value > e->value) e->value = value;  // signalCompleted: a compare-and-swap to the larger value
            e->signals.push_back(value);
        }
        std::lock_guard<std::mutex> hold(ledger.lock);
        if (ledger.recordOrder) ledger.order.push_back("signal");
    }
    static void releaseEvent(void *event)
    {
        std::lock_guard<std::mutex> hold(world.lock);
        auto *e = static_cast<FakeEvent *>(event);
        CHECK(e->refs > long(e->clientHolds));
        --e->refs;
        ++world.releases;
    }
    static void *alloc(size_t size)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ++ledger.allocations;
        return std::calloc(1, size);
    }
    static void release(void *pointer, size_t)
    {
        {
            std::lock_guard<std::mutex> hold(ledger.lock);
            ++ledger.frees;
        }
        std::free(pointer);
    }
    // As the kext: a copy of the reference, setAsyncReference64(copy, wakePort, callback, refcon) (XNU: word 0 = the
    // port with the reference's kIOUCAsync0Flags kept, word 1 = callback, word 2 = refcon), then sendAsyncResult64.
    static void sendAsync(const uint64_t *ref, uint64_t wakePort, uint64_t callback, uint64_t refcon, uint32_t result,
                          const uint64_t *args, uint32_t count)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        CHECK(count <= kMaxAsyncArgs);
        Ledger::Sent sent{result, std::vector<uint64_t>(args, args + count), {}};
        std::memcpy(sent.ref, ref, sizeof sent.ref);
        sent.ref[0] = wakePort | (ref[0] & 3);
        sent.ref[1] = callback;
        sent.ref[2] = refcon;
        CHECK((ref[0] & ~uint64_t{3}) == wakePort);
        ledger.sends[wakePort].push_back(sent);
        if (ledger.recordOrder) ledger.order.push_back("send");
    }
    static void releaseAsync(const uint64_t *ref)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ++ledger.kextReleases[ref[0] & ~uint64_t{3}];
        if (ledger.recordOrder) ledger.order.push_back("release");
    }
    static void armTimer(uint64_t deadlineUs)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ledger.armedUs = deadlineUs;
        ++ledger.arms;
    }
    static void releaseClient(void *)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ++ledger.clientReleases;
    }
    static void releaseCallerMap(void *)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ++ledger.callerMapReleases;
        if (ledger.recordOrder) ledger.order.push_back("callermap");
    }
    static void undoSurfaceLock(void *, uint32_t kind, uint32_t options)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ledger.undoneLocks.push_back({kind, options});
        if (ledger.recordOrder) ledger.order.push_back("unlock");
    }
    static void releaseSurfaceMap(void *)
    {
        std::lock_guard<std::mutex> hold(ledger.lock);
        ++ledger.surfaceMapReleases;
        if (ledger.recordOrder) ledger.order.push_back("surfacemap");
    }
};

using TestCore = Core<TestEnv>;

// The caller's memory as the kext would read it (address -> bytes).
struct CallerMemory {
    uint64_t base = 0;
    std::vector<uint8_t> bytes;
    bool read(uint64_t address, uint64_t length, uint8_t *out) const
    {
        if (address < base || length > bytes.size() || address - base > bytes.size() - length) return false;
        std::memcpy(out, bytes.data() + (address - base), length);
        return true;
    }
    bool write(uint64_t address, const uint8_t *in, uint64_t length)
    {
        if (address < base || length > bytes.size() || address - base > bytes.size() - length) return false;
        std::memcpy(bytes.data() + (address - base), in, length);
        return true;
    }
};

static void put64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = uint8_t(v >> (8 * i));
}
static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}

static uint64_t nextPort = 0x1000;
static int fakeClient;   // the "user client" the requests retain
static int otherClient;  // another client's task

// A shared-events list as the client builds it (kEventsBytes at +0xc30 of the request): counts, then up to 64 waits
// and 64 signals of (port, type, value). forgedWaits / forgedSignals replace the counts.
struct EventItem {
    uint32_t port;
    uint32_t type;
    uint64_t value;
};
static std::vector<uint8_t> eventList(const std::vector<EventItem> &waits, const std::vector<EventItem> &signals,
                                      int64_t forgedWaits = -1, int64_t forgedSignals = -1)
{
    std::vector<uint8_t> b(kEventsBytes, 0);
    CHECK(waits.size() <= kMaxEvents && signals.size() <= kMaxEvents);
    put32(b.data() + kEventsWaitCount, forgedWaits >= 0 ? uint32_t(forgedWaits) : uint32_t(waits.size()));
    put32(b.data() + kEventsSignalCount, forgedSignals >= 0 ? uint32_t(forgedSignals) : uint32_t(signals.size()));
    for (size_t i = 0; i < waits.size(); ++i) {
        uint8_t *e = b.data() + kEventsWaits + i * kEventStride;
        put32(e + kEventPort, waits[i].port);
        put32(e + kEventType, waits[i].type);
        put64(e + kEventValue, waits[i].value);
    }
    for (size_t i = 0; i < signals.size(); ++i) {
        uint8_t *e = b.data() + kEventsSignals + i * kEventStride;
        put32(e + kEventPort, signals[i].port);
        put32(e + kEventType, signals[i].type);
        put64(e + kEventValue, signals[i].value);
    }
    return b;
}

// Different tasks may use the very same virtual address and port names.
constexpr uint64_t kListAddress = 0x1234567000ull;
static uint32_t loadTestEvents(Request *r, void *task, const std::vector<uint8_t> &list)
{
    return TestCore::loadEvents(r, [&](void *owner, uint64_t address, uint64_t length, uint8_t *block) {
        CHECK(owner == task && address == kListAddress && length == kEventsBytes);
        if (list.size() < length) return kReturnNotFound;
        std::memcpy(block, list.data(), length);
        return kReturnSuccess;
    });
}

// A shared event of a task under a port name.
static FakeEvent *newEvent(uint32_t port, uint64_t value = 0, const void *task = &fakeClient)
{
    std::lock_guard<std::mutex> hold(world.lock);
    auto &slot = world.ports[{task, port}];
    CHECK(!slot);
    slot.reset(new FakeEvent());
    slot->value = value;
    return slot.get();
}

static std::vector<uint64_t> signalsOf(FakeEvent *e)
{
    std::lock_guard<std::mutex> hold(world.lock);
    return e->signals;
}

static uint64_t valueOf(FakeEvent *e)
{
    std::lock_guard<std::mutex> hold(world.lock);
    return e->value;
}

// The client signals its own event.
static void setValue(FakeEvent *e, uint64_t value)
{
    std::lock_guard<std::mutex> hold(world.lock);
    e->value = value;
}

// The client frees its own reference (it released the event, or its task died): IOSurface signals it to ~0.
static void dropClientRef(FakeEvent *e)
{
    std::lock_guard<std::mutex> hold(world.lock);
    CHECK(e->clientHolds);
    e->clientHolds = false;
    --e->refs;
    e->value = UINT64_MAX;
}

// Every retain of the kext released; only the client's own reference and the notifications still registered remain.
static void checkEventsBalanced()
{
    std::lock_guard<std::mutex> hold(world.lock);
    CHECK(world.resolves == world.releases);
    for (auto &[key, e] : world.ports) {
        (void)key;
        CHECK(e->refs == long(e->clientHolds) + long(e->listeners.size()));
    }
}

static void resetEvents()
{
    std::lock_guard<std::mutex> hold(world.lock);
    world.ports.clear();
    world.resolves = world.releases = world.registrations = 0;
    world.failRegistration = -1;
}

// IOSurfaceSharedEvent::notifyListener: the notification retains the event and fires later. It is added before the
// agent-mask step whose result is returned, so a failed registration stays registered and may still fire.
static uint32_t listen(uint64_t id, void *event, uint64_t value)
{
    std::lock_guard<std::mutex> hold(world.lock);
    auto *e = static_cast<FakeEvent *>(event);
    ++e->refs;
    e->listeners.push_back({id, value});
    return world.registrations++ == world.failRegistration ? kReturnNoMemory : kReturnSuccess;
}

// The notifications due now (their values reached; at most max), taken from the events: (request id, event, the value
// each was registered with, as IOSurface passes it).
static std::vector<std::tuple<uint64_t, FakeEvent *, uint64_t>> dueNotifications(size_t max = SIZE_MAX)
{
    std::vector<std::tuple<uint64_t, FakeEvent *, uint64_t>> due;
    std::lock_guard<std::mutex> hold(world.lock);
    for (auto &[key, e] : world.ports) {
        (void)key;
        auto &list = e->listeners;
        for (auto it = list.begin(); it != list.end();) {
            if (e->value < it->value || due.size() == max) {
                ++it;
                continue;
            }
            due.emplace_back(it->id, e.get(), it->value);
            --e->refs;
            it = list.erase(it);
        }
    }
    return due;
}

static std::vector<uint8_t> blob(size_t size, uint8_t fill = 0);

// A single-threaded harness: the lock is implicit, time is explicit.
struct Harness {
    std::unique_ptr<TestCore> core{new TestCore()};
    uint64_t now = 1000000;
    uint64_t generation = 0;
    CallerMemory memory;
    std::map<uint64_t, std::unique_ptr<ClientEvidence>> clients;

    ClientEvidence *evidence(uint64_t clientId)
    {
        auto &slot = clients[clientId];
        if (!slot) slot.reset(new ClientEvidence());
        return slot.get();
    }

    // The client's selector-0 call: its 0x88 input carries the completion callback at +0x08 and the refcon at +0x10
    // (mac-direct-path-trace3-1222.txt).
    void open(uint64_t clientId, uint64_t callback, uint64_t refcon)
    {
        uint8_t in[kClientOpenBytes] = {};
        put64(in + 8, callback);
        put64(in + 16, refcon);
        core->noteClientOpen(evidence(clientId), in);
    }

    struct Call {
        Request *request = nullptr;
        Outcome refusal{};
        bool queued = false;
        bool async = false;
        uint64_t port = 0;
        bool first = false;
        bool answered = false;   // the kext answered it (success, no outputs; the kext owns the reference)
        uint64_t id = 0;
    };

    void drain(Garbage &g)
    {
        TestCore::drain(g);
    }

    void attach()
    {
        generation = core->attachHelper(4242);
        CHECK(generation);
    }

    void detach()
    {
        Garbage g;
        core->detachHelper(generation, g);
        drain(g);
        CHECK(core->helperGone());
    }

    // The kext's forward(): with a shared-events list (events) the list is loaded and attached before submit (a
    // refusal returns its status, counted bad_events), and a request that registers its waits does so outside the
    // lock and settles (settle(); deferSettle leaves that to the test).
    Call call(Path path, uint32_t selector, std::vector<uint8_t> input, uint32_t structOut, uint32_t scalarOutMax,
              bool async, uint64_t clientId = 1, bool closed = false, const std::vector<uint8_t> *events = nullptr,
              uint64_t scalar = 7, bool deferSettle = false, void *task = &fakeClient)
    {
        Call c;
        c.async = async;
        uint64_t ref[8] = {};
        if (async) {
            c.port = (nextPort += 0x10);
            ref[0] = c.port | 1;   // kIOUCAsync64Flag, as is_io_connect_async_method sets it; refCnt 0 from the client
        }
        Submission s{};
        s.clientId = clientId;
        s.client = task;
        if (events) {
            CHECK(input.size() >= kRequestEvents + sizeof(uint64_t));
            put64(input.data() + kRequestEvents, kListAddress);
        }
        s.pid = 77;
        s.openType = path == Path::Direct ? 1 : 2;
        s.process = "unit-test-caller";
        s.path = path;
        s.selector = selector;
        s.async = async;
        s.scalarInCount = path == Path::Direct && selector == 2 ? 1 : 0;
        s.scalarIn = &scalar;
        s.structIn = input.data();
        s.structInSize = uint32_t(input.size());
        s.structOutSize = structOut;
        s.scalarOutMax = scalarOutMax;
        s.asyncRef = ref;
        s.asyncRefCount = 1;
        s.wakePort = c.port;
        s.clientEvidence = evidence(clientId);
        Request *r = TestCore::prepare(s);
        CHECK(r);
        if (events) {
            const uint32_t rc = loadTestEvents(r, task, *events);
            if (rc != kReturnSuccess) {
                TestCore::discard(r);
                core->countRefusal(kPianoAneReason_bad_events, selector, path);
                c.refusal = Outcome{rc, kPianoAneReason_bad_events, 0, 0, false};
                return c;
            }
        }
        Garbage g;
        c.queued = core->submit(r, now, closed, g, &c.refusal, &c.first);
        if (c.queued) c.request = r, c.id = r->id;
        drain(g);
        if (c.queued && core->registering(r) && !deferSettle) settle(c);
        return c;
    }

    // The registration (outside the lock) and settleEvents: an answered call returns success with no outputs now.
    void settle(Call &c)
    {
        const uint32_t status = TestCore::armWaits(c.request, listen);
        Garbage g;
        if (core->settleEvents(c.request, status, now, g)) {
            c.answered = true;
            c.request = nullptr;
        }
        drain(g);
    }

    // The IOSurface event work loop: every notification due fires once (eventReached under the lock, then drain).
    size_t fire(size_t max = SIZE_MAX)
    {
        const auto due = dueNotifications(max);
        for (auto &[id, event, value] : due) {
            Garbage g;
            core->eventReached(id, event, value, now, g);
            drain(g);
        }
        return due.size();
    }

    // An async direct selector-2 call (0xc50 in, 0x40 out) with a shared-events list; scalar 0 is the no-wait call.
    Call eventCall(const std::vector<uint8_t> &events, uint64_t scalar = 0, uint64_t clientId = 1, bool deferSettle = false,
                   void *task = &fakeClient)
    {
        return call(Path::Direct, 2, blob(0xc50), 0x40, 0, true, clientId, false, &events, scalar, deferSettle, task);
    }

    // The caller's side after a wake (or a timeout / abort): Done -> finish and return the outcome.
    bool callerDone(Call &c, bool interrupted = false)
    {
        Garbage g;
        const Step step = core->callerCheck(c.request, now, interrupted, g);
        drain(g);
        return step == Step::Done;
    }

    Outcome finish(Call &c, std::vector<uint8_t> *structOut = nullptr, uint64_t *scalar = nullptr,
                   uint32_t *scalarCount = nullptr)
    {
        Garbage g;
        std::vector<uint8_t> out(0x10000);
        uint32_t outSize = 0, count = 0;
        uint64_t scalarOut = 0;
        CHECK(!core->callerBusy(c.request));   // the kext's caller waits for running accesses first
        const Outcome o = core->callerFinish(c.request, now, out.data(), &outSize, &scalarOut, &count, g);
        drain(g);
        // IPC: an error return destroys the wake port's send right; a success leaves it to the kext.
        if (c.async && !(o.status == kReturnSuccess && o.asyncAdopted)) {
            std::lock_guard<std::mutex> hold(ledger.lock);
            ++ledger.ipcReleases[c.port];
        }
        if (o.status == kReturnSuccess && c.async) CHECK(o.asyncAdopted);
        if (structOut) structOut->assign(out.begin(), out.begin() + outSize);
        if (scalar) *scalar = scalarOut;
        if (scalarCount) *scalarCount = count;
        c.request = nullptr;
        return o;
    }

    // A refused submission (never queued): IPC destroys the port right.
    void refusedSubmission(const Call &c)
    {
        CHECK(!c.queued);
        if (c.async) {
            std::lock_guard<std::mutex> hold(ledger.lock);
            ++ledger.ipcReleases[c.port];
        }
    }

    bool takeNext(PianoAneRequestHeader &h, std::vector<uint8_t> *inlineBytes = nullptr)
    {
        Request *pinned = nullptr;
        const bool got = core->takeNext(generation, now, h, &pinned);
        if (pinned) {
            if (inlineBytes) inlineBytes->assign(pinned->inlineBytes(), pinned->inlineBytes() + h.inlineBytes);
            Garbage g;
            core->unpin(pinned, g);
            drain(g);
        }
        return got;
    }

    uint32_t complete(uint64_t id, uint32_t status, const std::vector<uint8_t> &out = {}, uint64_t scalars = 0,
                      uint64_t scalar0 = 0, uint64_t asyncMs = 0)
    {
        Garbage g;
        const uint32_t rc = core->complete(generation, id, status, scalars, scalar0, asyncMs, out.data(), out.size(), now, g);
        drain(g);
        return rc;
    }

    uint32_t copyIn(uint64_t id, uint64_t address, uint64_t length, std::vector<uint8_t> *out = nullptr)
    {
        Access a;
        uint32_t rc = core->beginAccess(generation, Op::CopyIn, id, address, length, a);
        if (rc) return rc;
        Blob *b = TestCore::newBlob(length);
        CHECK(b);
        const bool ok = memory.read(address, length, b->bytes());
        if (ok && out) out->assign(b->bytes(), b->bytes() + length);
        Garbage g;
        core->endCopyIn(a, b, ok, g);
        drain(g);
        return ok ? kReturnSuccess : kReturnNotPermitted;
    }

    uint32_t copyOut(uint64_t id, uint64_t address, const std::vector<uint8_t> &bytes)
    {
        Access a;
        uint32_t rc = core->beginAccess(generation, Op::CopyOut, id, address, bytes.size(), a);
        if (rc) return rc;
        const bool ok = memory.write(address, bytes.data(), bytes.size());
        Garbage g;
        core->endCopyOut(a, ok, g);
        drain(g);
        return ok ? kReturnSuccess : kReturnNotPermitted;
    }

    uint32_t mapCaller(uint64_t id, uint64_t address, uint64_t length, uint64_t *token, bool fail = false)
    {
        Access a;
        uint32_t rc = core->beginAccess(generation, Op::MapCaller, id, address, length, a);
        if (rc) return rc;
        CallerMap *m = TestCore::newCallerMap();
        CHECK(m);
        m->handle = fail ? nullptr : reinterpret_cast<void *>(0x5000);
        m->address = 0x7000;
        m->length = length;
        Garbage g;
        rc = core->endMapCaller(a, m, token, g);
        drain(g);
        return rc;
    }

    uint32_t mapSurface(uint64_t id, uint32_t surface, uint64_t *token, bool lookupFails = false)
    {
        Access a;
        uint32_t rc = core->beginAccess(generation, Op::MapSurface, id, surface, 0, a);
        if (rc) return rc;
        SurfaceMap *m = TestCore::newSurfaceMap();
        CHECK(m);
        m->handle = lookupFails ? nullptr : reinterpret_cast<void *>(0x6000);
        Garbage g;
        rc = core->endMapSurface(a, m, token, g);
        drain(g);
        return rc;
    }

    uint32_t surfaceLock(uint64_t token, uint32_t kind, uint32_t options, bool lock, bool ioOk = true)
    {
        LockAccess a;
        uint32_t rc = core->beginLock(generation, token, kind, options, lock, a);
        if (rc) return rc;
        Garbage g;
        core->endLock(a, ioOk, g);
        drain(g);
        return ioOk ? kReturnSuccess : kReturnNotPermitted;
    }

    uint32_t unmap(uint64_t token)
    {
        Garbage g;
        const uint32_t rc = core->unmap(generation, token, g);
        drain(g);
        return rc;
    }

    uint32_t notify(uint64_t id, uint32_t result, bool final, std::vector<uint64_t> args = {}, uint64_t callback = 0,
                    uint64_t refcon = 0)
    {
        Notify n;
        Garbage g;
        uint32_t rc = core->prepareNotify(generation, id, result, final, callback, refcon, args.data(), args.size(), n, g);
        drain(g);
        if (rc) return rc;
        TestCore::signalBeforeSend(n);
        TestEnv::sendAsync(n.ref, n.wakePort, n.callback, n.refcon, n.result, n.args, n.count);
        Garbage g2;
        core->finishNotify(n, g2);
        drain(g2);
        return kReturnSuccess;
    }

    void clientClosed(uint64_t clientId)
    {
        Garbage g;
        core->clientClosed(clientId, evidence(clientId), g);
        drain(g);
    }

    uint64_t expire()
    {
        Garbage g;
        const uint64_t next = core->expireAsync(now, g);
        drain(g);
        return next;
    }

    // The kext's settle() pass for the deadline timer: expire and arm in one locked step.
    uint64_t arm()
    {
        Garbage g;
        core->armDeadlines(now, g);
        drain(g);
        std::lock_guard<std::mutex> hold(ledger.lock);
        return ledger.armedUs;
    }

    uint64_t stat(unsigned index) const { return core->stat(index); }
};

static std::vector<uint8_t> blob(size_t size, uint8_t fill)
{
    return std::vector<uint8_t>(size, fill);
}

// An inline input of the create shape (0x20) that names one range (address, length) at offset 8.
static std::vector<uint8_t> directory(uint64_t address, uint64_t length, size_t size = 0x20, size_t offset = 8)
{
    auto b = blob(size, 0);
    put64(b.data() + offset, address);
    put64(b.data() + offset + 8, length);
    return b;
}

static void checkBalanced()
{
    std::lock_guard<std::mutex> hold(ledger.lock);
    CHECK(ledger.allocations == ledger.frees);
    // Every async reference released exactly once, by the kext (adopted) or by IPC (refused).
    std::set<uint64_t> ports;
    for (auto &[port, n] : ledger.kextReleases) ports.insert(port), (void)n;
    for (auto &[port, n] : ledger.ipcReleases) ports.insert(port), (void)n;
    for (uint64_t port : ports) {
        const int kext = ledger.kextReleases.count(port) ? ledger.kextReleases[port] : 0;
        const int ipc = ledger.ipcReleases.count(port) ? ledger.ipcReleases[port] : 0;
        if (kext + ipc != 1) std::fprintf(stderr, "port %#llx: kext %d ipc %d\n", (unsigned long long)port, kext, ipc);
        CHECK(kext + ipc == 1);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// State machine

static void testEnqueueDequeueComplete()
{
    Harness h;
    h.attach();
    auto c = h.call(Path::Regular, 4, blob(0x38, 0x11), 0x38, 0, false);
    CHECK(c.queued && c.first);
    CHECK(!h.callerDone(c));
    CHECK(h.stat(kPianoAneStat_in_flight) == 1);

    PianoAneRequestHeader hdr{};
    std::vector<uint8_t> in;
    CHECK(h.takeNext(hdr, &in));
    CHECK(hdr.size == sizeof(PianoAneRequestHeader) && hdr.kind == kPianoAneKindCall);
    CHECK(hdr.requestId == c.request->id && hdr.clientId == 1 && hdr.pid == 77);
    CHECK(std::string(hdr.process) == "unit-test-caller");
    CHECK(hdr.path == kPianoAnePathRegular && hdr.selector == 4 && hdr.structIn == 0x38 && hdr.structOut == 0x38);
    CHECK(hdr.inlineBytes == 0x38 && in == blob(0x38, 0x11));
    CHECK(hdr.remainingMs == kPianoAneDefaultDeadlineMs);
    CHECK(!h.takeNext(hdr));

    // Wrong struct size, too many scalars: refused, the caller gets bad_complete.
    auto out = blob(0x38, 0x22);
    auto c2 = h.call(Path::Regular, 4, blob(0x38), 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0, blob(0x37)) == kReturnBadArgument);
    CHECK(h.callerDone(c2));
    auto o2 = h.finish(c2);
    CHECK(o2.status == kReturnUnsupported && o2.reason == kPianoAneReason_bad_complete);
    auto c3 = h.call(Path::Regular, 4, blob(0x38), 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0, out, 1, 5) == kReturnBadArgument);   // scalarOutMax is 0
    CHECK(h.callerDone(c3));
    CHECK(h.finish(c3).reason == kPianoAneReason_bad_complete);

    // The first call completes: output, then double complete and unknown id refused.
    CHECK(h.complete(c.request->id, 0, out) == kReturnSuccess);
    const uint64_t id = c.request->id;
    CHECK(h.complete(id, 0, out) == kReturnNotFound);
    CHECK(h.complete(0xdeadbeef, 0, out) == kReturnNotFound);
    CHECK(h.callerDone(c));
    std::vector<uint8_t> got;
    const Outcome o = h.finish(c, &got);
    CHECK(o.status == kReturnSuccess && o.reason == kPianoAneReason_none && o.requestId == id && got == out);
    CHECK(h.complete(id, 0, out) == kReturnNotFound);
    CHECK(h.stat(kPianoAneStat_calls_completed) == 1 && h.stat(kPianoAneStat_refused_bad_complete) == 2);
    CHECK(h.stat(kPianoAneStat_completes_refused) == 5);

    // Empty output with a helper error status: the status passes through, no output.
    auto c4 = h.call(Path::Regular, 4, blob(0x38), 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, kReturnUnsupported) == kReturnSuccess);
    CHECK(h.callerDone(c4));
    got.assign(3, 1);
    const Outcome o4 = h.finish(c4, &got);
    CHECK(o4.status == kReturnUnsupported && o4.reason == kPianoAneReason_none && got.empty());

    // Scalar output within the caller's capacity (direct MemoryMapRequest: maxScalarOut 1).
    auto c5 = h.call(Path::Direct, 5, blob(0xc28), 0xc28, 1, false);
    CHECK(h.takeNext(hdr) && hdr.scalarOutMax == 1);
    CHECK(h.complete(hdr.requestId, 0, blob(0xc28, 9), 1, 0xabc) == kReturnSuccess);
    CHECK(h.callerDone(c5));
    uint64_t scalar = 0;
    uint32_t scalars = 0;
    CHECK(h.finish(c5, &got, &scalar, &scalars).status == 0 && scalar == 0xabc && scalars == 1);
    CHECK(h.core->idle());
    h.detach();
    checkBalanced();
}

static void testDeadlines()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};

    // Before dequeue: the request leaves the queue, the helper never sees it.
    auto c = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    h.now += kDefaultDeadlineUs - 1;
    CHECK(!h.callerDone(c));
    h.now += 1;
    CHECK(h.callerDone(c));
    Outcome o = h.finish(c);
    CHECK(o.status == kReturnUnsupported && o.reason == kPianoAneReason_deadline);
    CHECK(!h.takeNext(hdr));

    // After dequeue: kind 3, then its Complete is accepted and ignored.
    auto c2 = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t id = hdr.requestId;
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(c2));
    CHECK(h.finish(c2).reason == kPianoAneReason_deadline);
    CHECK(h.copyIn(id, 0x1000, 4) == kReturnNotPermitted);     // CopyIn on a cancelled request refused
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled && hdr.requestId == id && hdr.clientId == 1);
    CHECK(!h.takeNext(hdr));
    CHECK(h.complete(id, 0) == kReturnSuccess);
    CHECK(h.stat(kPianoAneStat_completes_ignored) == 1);
    CHECK(h.complete(id, 0) == kReturnNotFound);

    // ExtendDeadline: adds time, capped at 600 s from enqueue.
    auto c3 = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.takeNext(hdr));
    uint64_t remaining = 0;
    Garbage g;
    CHECK(h.core->extendDeadline(h.generation, hdr.requestId, 5000, h.now, &remaining, g) == kReturnSuccess);
    CHECK(remaining == 15000);
    CHECK(h.core->extendDeadline(h.generation, hdr.requestId, UINT64_MAX, h.now, &remaining, g) == kReturnSuccess);
    CHECK(remaining == kPianoAneMaxDeadlineMs);
    CHECK(h.core->extendDeadline(h.generation, hdr.requestId, 1, h.now, &remaining, g) == kReturnSuccess);
    CHECK(remaining == kPianoAneMaxDeadlineMs);
    CHECK(h.core->extendDeadline(h.generation, 0x777, 1, h.now, &remaining, g) == kReturnNotFound);
    h.drain(g);
    h.now += kMaxDeadlineUs - 1;
    CHECK(!h.callerDone(c3));
    h.now += 1;
    CHECK(h.callerDone(c3));
    CHECK(h.finish(c3).reason == kPianoAneReason_deadline);
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled);
    CHECK(h.complete(hdr.requestId, 0) == kReturnSuccess);

    // Caller abort (killed caller), then the late Complete: aborted, ignored.
    auto c4 = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.takeNext(hdr));
    CHECK(h.callerDone(c4, true));
    o = h.finish(c4);
    CHECK(o.status == kReturnAborted && o.reason == kPianoAneReason_caller_abort);
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled);
    CHECK(h.complete(hdr.requestId, 0) == kReturnSuccess);
    // An abort while queued: never dequeued.
    auto c5 = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.callerDone(c5, true));
    CHECK(h.finish(c5).status == kReturnAborted);
    CHECK(!h.takeNext(hdr));
    CHECK(h.stat(kPianoAneStat_refused_deadline) == 3 && h.stat(kPianoAneStat_refused_caller_abort) == 2);
    CHECK(h.core->idle());
    h.detach();
    checkBalanced();
}

static void testQueueFullAndNoHelper()
{
    Harness h;
    // No helper: submission refused (the kext answers such calls by 2.1 before submit; this is the race guard).
    auto none = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(!none.queued && none.refusal.reason == kPianoAneReason_helper_died);
    h.attach();
    std::vector<Harness::Call> calls;
    for (unsigned i = 0; i < kMaxInFlight; ++i) {
        calls.push_back(h.call(Path::Regular, 6, blob(0x10), 0, 0, false));
        CHECK(calls.back().queued);
    }
    auto full = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(!full.queued && full.refusal.status == kReturnUnsupported && full.refusal.reason == kPianoAneReason_queue_full);
    h.refusedSubmission(full);
    CHECK(h.stat(kPianoAneStat_refused_queue_full) == 1 && h.stat(kPianoAneStat_in_flight) == kMaxInFlight);
    // A closed client's call is refused too.
    PianoAneRequestHeader hdr{};
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0) == kReturnSuccess);
    auto closed = h.call(Path::Regular, 6, blob(0x10), 0, 0, false, 9, true);
    CHECK(!closed.queued && closed.refusal.status == kReturnAborted);
    // The helper dies with 64 callers waiting (one completed): every one returns helper_died.
    h.detach();
    unsigned died = 0, completed = 0;
    for (auto &c : calls) {
        CHECK(h.callerDone(c));
        const Outcome o = h.finish(c);
        died += o.reason == kPianoAneReason_helper_died;
        completed += o.status == kReturnSuccess;
    }
    CHECK(died == kMaxInFlight - 1 && completed == 1);
    CHECK(h.core->idle());
    checkBalanced();
}

static void testHelperDeathSweep()
{
    Harness h;
    h.attach();
    CHECK(h.core->attachHelper(1) == 0);   // second helper refused
    PianoAneRequestHeader hdr{};
    h.memory.base = 0x10000;
    h.memory.bytes = blob(0x10000, 0x5a);

    // A waiting caller with a caller-range mapping, an async pending request, a cancelled one, surface maps + locks.
    auto in = directory(0x10000, 0x8000, 0xc50, 16);
    put32(in.data() + 0x100, 0x77);   // a surface id
    auto waiting = h.call(Path::Direct, 2, in, 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    const uint64_t waitingId = hdr.requestId;
    uint64_t token = 0, surface = 0;
    CHECK(h.mapCaller(waitingId, 0x10000, 0x8000, &token) == kReturnSuccess);
    CHECK(h.mapSurface(waitingId, 0x77, &surface) == kReturnSuccess);
    CHECK(h.surfaceLock(surface, kPianoAneLockSurface, 1, true) == kReturnSuccess);
    CHECK(h.surfaceLock(surface, kPianoAneDeviceLockSurface, 0, true) == kReturnSuccess);

    h.open(1, 0xfffffff012345678ull, 0x5ef0);
    auto pending = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    const uint64_t pendingId = hdr.requestId;
    CHECK(h.core->setAbortCompletion(h.generation, pendingId, 0xe0000001u, true, 0xfffffff012345678ull, 0x5ef0,
                                     std::array<uint64_t, 2>{3, 4}.data(), 2) == 0);
    CHECK(h.complete(pendingId, 0, blob(0x40, 1)) == kReturnSuccess);
    CHECK(h.callerDone(pending));
    CHECK(h.finish(pending).status == kReturnSuccess);

    auto cancelled = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.takeNext(hdr));
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(cancelled));
    h.finish(cancelled);
    h.now -= kDefaultDeadlineUs;

    CHECK(h.stat(kPianoAneStat_caller_maps_live) == 1 && h.stat(kPianoAneStat_surface_maps_live) == 1);
    CHECK(h.stat(kPianoAneStat_surface_locks_live) == 2 && h.stat(kPianoAneStat_async_pending) == 1);

    ledger.recordOrder = true;
    ledger.order.clear();
    Garbage g;
    h.core->detachHelper(h.generation, g);
    CHECK(g.wakeCallers && g.wakeHelper);
    CHECK(!h.core->ready());
    CHECK(h.core->attachHelper(1) == 0);   // not before the sweep is drained
    TestCore::drain(g);
    CHECK(h.core->helperGone());
    ledger.recordOrder = false;
    // The order the contract names: async abort completion and release, surface locks undone, mappings released. The
    // waiting caller's caller map is the exception: that caller releases it itself before it returns (review F1).
    const std::vector<std::string> expected = {"send", "release", "unlock", "unlock", "surfacemap"};
    CHECK(ledger.order == expected);
    CHECK(h.stat(kPianoAneStat_caller_maps_live) == 0);
    const long callerReleases = ledger.callerMapReleases;
    CHECK(ledger.sends[pending.port].size() == 1 && ledger.sends[pending.port][0].result == 0xe0000001u);
    CHECK((ledger.sends[pending.port][0].args == std::vector<uint64_t>{3, 4}));
    CHECK(ledger.sends[pending.port][0].ref[0] == (pending.port | 1));
    CHECK(ledger.sends[pending.port][0].ref[1] == 0xfffffff012345678ull && ledger.sends[pending.port][0].ref[2] == 0x5ef0);

    CHECK(h.callerDone(waiting));
    CHECK(ledger.callerMapReleases == callerReleases);
    const Outcome o = h.finish(waiting);
    CHECK(ledger.callerMapReleases == callerReleases + 1);   // by the caller, before it returned
    CHECK(o.status == kReturnUnsupported && o.reason == kPianoAneReason_helper_died);
    CHECK(h.core->idle());
    CHECK(h.stat(kPianoAneStat_async_aborted) == 1 && h.stat(kPianoAneStat_surface_locks_undone) == 2);
    // The next helper may attach; ids are never reused.
    h.attach();
    auto next = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(next.request->id > pendingId);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0) == 0);
    CHECK(h.callerDone(next));
    h.finish(next);
    h.detach();
    checkBalanced();
}

// Stricter-branch 8 relaxed: WaitRequest's buffer needs only to hold the next record (was kPianoAneWaitBytes for
// every record). A record that does not fit stays where it is, in order.
static void testWaitCapacity()
{
    Harness h;
    h.attach();
    constexpr uint64_t kHeader = sizeof(PianoAneRequestHeader);
    PianoAneRequestHeader hdr{};
    Request *pinned = nullptr;
    bool noSpace = false;
    auto big = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    h.clientClosed(9);                                   // a notice (another client) queued after the call
    // A header-sized buffer: the notice fits and comes first; the call then does not fit and stays queued.
    CHECK(h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader, &noSpace) && !noSpace && !pinned);
    CHECK(hdr.kind == kPianoAneKindClientClosed && hdr.clientId == 9);
    CHECK(!h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader + 0xc4f, &noSpace) && noSpace && !pinned);
    CHECK(h.stat(kPianoAneStat_in_flight) == 1);
    CHECK(!h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader - 1, &noSpace) && noSpace);
    // A small call fits a small buffer; the big one keeps its place (the oldest is taken first).
    auto small = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(!h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader + 0x10, &noSpace) && noSpace);
    CHECK(h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader + 0xc50, &noSpace) && !noSpace && pinned);
    CHECK(hdr.requestId == big.request->id && hdr.inlineBytes == 0xc50);
    Garbage g;
    h.core->unpin(pinned, g);
    h.drain(g);
    CHECK(h.core->takeNext(h.generation, h.now, hdr, &pinned, kHeader + 0x10, &noSpace) && pinned);
    CHECK(hdr.requestId == small.request->id && hdr.inlineBytes == 0x10);
    Garbage g2;
    h.core->unpin(pinned, g2);
    h.drain(g2);
    CHECK(h.complete(big.request->id, kReturnUnsupported) == 0 && h.complete(small.request->id, 0) == 0);
    CHECK(h.callerDone(big) && h.callerDone(small));
    h.finish(big);
    h.finish(small);
    h.detach();
    CHECK(h.core->idle());
    checkBalanced();
}

// F2: MapCallerRange's page layout. The helper may read every byte of the pages it is given, so a page from the
// caller must lie wholly inside the named range; a partly covered page is a private copy of only the range's bytes.
static void checkSplit(uint64_t address, uint64_t length, uint64_t page)
{
    MapSplit sp;
    CHECK(splitCallerMap(address, length, page, sp));
    const uint64_t first = address & ~(page - 1);
    CHECK(sp.headOffset == address - first);
    if (sp.direct) {
        CHECK(!sp.headOffset && !((address + length) % page) && sp.middleAddress == address && sp.middleBytes == length);
        CHECK(!sp.headBytes && !sp.tailBytes && sp.pages * page == length);
        return;
    }
    CHECK(sp.headBytes + sp.middleBytes + sp.tailBytes == length);
    // Pages from the caller: aligned and wholly inside the range.
    CHECK(sp.middleAddress % page == 0 && sp.middleBytes % page == 0);
    if (sp.middleBytes) CHECK(sp.middleAddress >= address && sp.middleAddress - address <= length - sp.middleBytes);
    // The head copy: the range's first bytes, inside the first page; the tail copy: its last bytes, from a page start.
    CHECK(sp.headOffset + sp.headBytes <= page);
    if (sp.headBytes && sp.middleBytes) CHECK(sp.middleAddress == address + sp.headBytes);
    if (sp.tailBytes) {
        CHECK(sp.tailAddress % page == 0 && sp.tailBytes < page && sp.tailAddress + sp.tailBytes == address + length);
        CHECK(sp.tailAddress == (sp.middleBytes ? sp.middleAddress + sp.middleBytes : address + sp.headBytes));
    }
    // The mapping's pages and the helper's view: [start + headOffset, + length) is the range, in order.
    const uint64_t pages = (sp.headBytes ? 1 : 0) + sp.middleBytes / page + (sp.tailBytes ? 1 : 0);
    CHECK(sp.pages == pages);
    if (!sp.middleBytes && !sp.tailBytes) CHECK(sp.headBytes == length && sp.pages == 1);
}

static void testCallerMapSplit()
{
    const uint64_t P = 0x4000;   // the 16 KiB page
    MapSplit sp;
    // The review's case: 16 named bytes 0x100 into a page: one private page, nothing of the caller mapped.
    CHECK(splitCallerMap(0x10100, 16, P, sp) && !sp.direct && sp.headOffset == 0x100 && sp.headBytes == 16);
    CHECK(!sp.middleBytes && !sp.tailBytes && sp.pages == 1);
    // Aligned: one direct mapping, as before.
    CHECK(splitCallerMap(0x10000, 0x8000, P, sp) && sp.direct && sp.middleAddress == 0x10000 && sp.pages == 2);
    CHECK(splitCallerMap(0x10000, P, P, sp) && sp.direct && sp.pages == 1);
    // Head, whole pages, tail.
    CHECK(splitCallerMap(0x10100, 0x8000, P, sp) && sp.headBytes == 0x3f00 && sp.middleAddress == 0x14000);
    CHECK(sp.middleBytes == 0x4000 && sp.tailAddress == 0x18000 && sp.tailBytes == 0x100 && sp.pages == 3);
    // Two partly covered pages, no whole one.
    CHECK(splitCallerMap(0x13f00, 0x200, P, sp) && sp.headBytes == 0x100 && !sp.middleBytes);
    CHECK(sp.tailAddress == 0x14000 && sp.tailBytes == 0x100 && sp.pages == 2);
    // Aligned start, partial end; partial start, aligned end.
    CHECK(splitCallerMap(0x10000, 0x4100, P, sp) && !sp.headBytes && sp.middleBytes == 0x4000 && sp.tailBytes == 0x100);
    CHECK(splitCallerMap(0x13f00, 0x4100, P, sp) && sp.headBytes == 0x100 && sp.middleBytes == 0x4000 && !sp.tailBytes);
    CHECK(splitCallerMap(0x10000, 0x10, P, sp) && !sp.direct && !sp.headOffset && sp.headBytes == 0x10 && sp.pages == 1);
    // The top of the address space, without overflow; what beginAccess refuses is refused here too.
    CHECK(splitCallerMap(UINT64_MAX - P, P, P, sp) && sp.headBytes == 1 && sp.tailBytes == P - 1 && sp.pages == 2);
    checkSplit(UINT64_MAX - P, P, P);
    checkSplit(UINT64_MAX - 2 * P + 1, 2 * P - 1, P);
    CHECK(!splitCallerMap(UINT64_MAX - 0xf, 0x20, P, sp) && !splitCallerMap(UINT64_MAX - P + 1, P, P, sp));
    CHECK(!splitCallerMap(0x10000, 0, P, sp) && !splitCallerMap(0x10000, 0x10, 0x3000, sp));
    CHECK(!splitCallerMap(0x10000, 0x10, 0, sp));
    checkSplit(0x10100, 1ull << 30, P);   // the 1 GiB limit
    // Every start and length on a small page: the invariants and the byte image the helper sees.
    for (uint64_t page : {uint64_t{16}}) {
        for (uint64_t address = 0; address < 4 * page; ++address) {
            for (uint64_t length = 1; length <= 4 * page; ++length) {
                checkSplit(address + 0x100000, length, page);
                // The image: head page, caller pages, tail page; each byte is the caller's byte at its position
                // when inside the range, else zero, and no caller page is mapped that holds a byte outside it.
                MapSplit s2;
                CHECK(splitCallerMap(address, length, page, s2));
                std::vector<int64_t> image;    // source address of each mapped byte, -1 = zero
                const uint64_t first = address & ~(page - 1);
                auto privatePage = [&](uint64_t pageStart, uint64_t from, uint64_t bytes) {
                    for (uint64_t i = 0; i < page; ++i) {
                        const uint64_t at = pageStart + i;
                        image.push_back(at >= from && at - from < bytes ? int64_t(at) : -1);
                    }
                };
                if (s2.headBytes) privatePage(first, address, s2.headBytes);   // else it starts with caller pages
                for (uint64_t i = 0; i < s2.middleBytes; ++i) image.push_back(int64_t(s2.middleAddress + i));
                if (s2.tailBytes) privatePage(s2.tailAddress, s2.tailAddress, s2.tailBytes);
                CHECK(image.size() == s2.pages * page);
                for (uint64_t i = 0; i < image.size(); ++i) {
                    const uint64_t at = first + i;   // the byte's place in the caller's address space
                    const bool named = at >= address && at - address < length;
                    CHECK(named ? image[i] == int64_t(at) : image[i] == -1);
                }
            }
        }
    }
}

// F1: an access to the caller's task admitted before its request ended (Complete, deadline, abort, client close,
// helper death) keeps the caller from returning until it ended, no new access is admitted once the request ended, and
// the caller maps a successful call ended are released by the caller before it returns (the helper cannot read the
// buffers after the caller reused them).
static void testAccessQuiescence()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    h.memory.base = 0x10000;
    h.memory.bytes = blob(0x10000, 0x5a);
    const auto in = directory(0x10000, 0x8000, 0x38);

    // 1. CopyOut authorized, paused before it writes; the helper completes the request meanwhile.
    auto a = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idA = hdr.requestId;
    Access out;
    CHECK(h.core->beginAccess(h.generation, Op::CopyOut, idA, 0x10000, 0x100, out) == 0);
    CHECK(h.complete(idA, 0, blob(0x38, 7)) == 0);
    CHECK(h.callerDone(a) && h.core->callerBusy(a.request));   // the caller has its reply but must not return yet
    Access again;
    CHECK(h.core->beginAccess(h.generation, Op::CopyOut, idA, 0x10000, 0x100, again) == kReturnNotPermitted);
    CHECK(h.memory.write(out.address, blob(0x100, 0xee).data(), 0x100));   // the paused write lands now
    Garbage g;
    h.core->endCopyOut(out, true, g);
    CHECK(g.wakeCallers && !h.core->callerBusy(a.request));
    h.drain(g);
    CHECK(h.finish(a).status == 0);
    // Only now does the caller reuse its buffer: the helper's write cannot reach the reused memory.
    CHECK(h.memory.write(0x10000, blob(0x100, 0x11).data(), 0x100));

    // 2. CopyIn authorized, the caller's deadline passes and it aborts the request meanwhile.
    auto b = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idB = hdr.requestId;
    Access copy;
    CHECK(h.core->beginAccess(h.generation, Op::CopyIn, idB, 0x10000, 0x40, copy) == 0);
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(b) && h.core->callerBusy(b.request));
    Blob *bytes = TestCore::newBlob(0x40);
    CHECK(bytes && h.memory.read(copy.address, 0x40, bytes->bytes()));
    Garbage g2;
    h.core->endCopyIn(copy, bytes, true, g2);   // cancelled meanwhile: not kept as evidence
    CHECK(!h.core->callerBusy(b.request) && g2.wakeCallers);
    h.drain(g2);
    CHECK(h.finish(b).reason == kPianoAneReason_deadline);
    CHECK(h.complete(idB, 0) == 0 && h.stat(kPianoAneStat_completes_ignored) == 1);   // the late Complete
    h.now -= kDefaultDeadlineUs;

    // 3. A successful call's caller map: released by the caller, before it returns, not by the helper's Complete.
    auto c = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idC = hdr.requestId;
    uint64_t token = 0;
    CHECK(h.mapCaller(idC, 0x10000, 0x8000, &token) == 0);
    long releases = ledger.callerMapReleases;
    CHECK(h.complete(idC, 0, blob(0x38)) == 0);
    CHECK(ledger.callerMapReleases == releases && h.stat(kPianoAneStat_caller_maps_live) == 0);
    CHECK(h.unmap(token) == kReturnNotPermitted);              // the helper's token died with Complete
    CHECK(h.callerDone(c) && h.finish(c).status == 0);
    CHECK(ledger.callerMapReleases == releases + 1);

    // 4. A caller map in progress when the client closes: not installed, released by the waiting caller.
    auto d = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idD = hdr.requestId;
    Access map;
    CHECK(h.core->beginAccess(h.generation, Op::MapCaller, idD, 0x10000, 0x8000, map) == 0);
    h.clientClosed(1);
    CHECK(h.callerDone(d) && h.core->callerBusy(d.request));
    CallerMap *m = TestCore::newCallerMap();
    CHECK(m);
    m->handle = reinterpret_cast<void *>(0x5000);
    releases = ledger.callerMapReleases;
    Garbage g3;
    token = 0;
    CHECK(h.core->endMapCaller(map, m, &token, g3) == kReturnNotFound && token == 0);
    h.drain(g3);
    CHECK(!h.core->callerBusy(d.request) && ledger.callerMapReleases == releases);
    CHECK(h.finish(d).reason == kPianoAneReason_caller_abort);
    CHECK(ledger.callerMapReleases == releases + 1);
    CHECK(h.complete(idD, 0) == 0);                            // the late Complete of the cancelled request

    // 5. A caller map established before the caller's deadline stays until the late Complete (as specified), and
    //    the late Complete releases it (no caller waits any more).
    auto e = h.call(Path::Regular, 4, in, 0x38, 0, false, 2);
    unsigned notices = 0;
    while (h.takeNext(hdr) && hdr.kind != kPianoAneKindCall) ++notices;   // client 1 closed
    CHECK(notices == 1 && hdr.kind == kPianoAneKindCall);
    const uint64_t idE = hdr.requestId;
    CHECK(h.mapCaller(idE, 0x10000, 0x8000, &token) == 0);
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(e) && h.finish(e).reason == kPianoAneReason_deadline);
    h.now -= kDefaultDeadlineUs;
    CHECK(h.stat(kPianoAneStat_caller_maps_live) == 1);
    releases = ledger.callerMapReleases;
    CHECK(h.complete(idE, 0) == 0 && ledger.callerMapReleases == releases + 1);
    h.detach();
    CHECK(h.core->idle());
    checkBalanced();
}

// F3: an operation of the old connection, admitted before its helper's exit began, cannot install a mapping after the
// sweep, cannot change anything once the detach began, and keeps the next helper out until it ended; after the
// replacement every old-generation call is refused, whatever id or token it names.
static void testHelperReplacement()
{
    Harness h;
    h.attach();
    const uint64_t gen1 = h.generation;
    PianoAneRequestHeader hdr{};
    h.memory.base = 0x10000;
    h.memory.bytes = blob(0x10000, 0x5a);
    auto in = directory(0x10000, 0x8000, 0x38);
    put32(in.data() + 0x20, 0x77);   // a surface id
    auto a = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idA = hdr.requestId;
    uint64_t surface = 0;
    CHECK(h.mapSurface(idA, 0x77, &surface) == 0);

    // The old connection's operation is admitted and has begun a surface map and a caller map (outside the lock).
    CHECK(h.core->beginHelperOp(gen1) && h.core->helperOps() == 1);
    Access ms, mc;
    CHECK(h.core->beginAccess(gen1, Op::MapSurface, idA, 0x77, 0, ms) == 0);
    CHECK(h.core->beginAccess(gen1, Op::MapCaller, idA, 0x10000, 0x8000, mc) == 0);
    // The helper exits meanwhile: the sweep runs, but the next helper stays out while the operation runs.
    Garbage g;
    CHECK(h.core->beginDetach(gen1));
    h.core->sweepDetached(g);
    h.drain(g);
    CHECK(!h.core->helperGone() && h.core->attachHelper(5) == 0);
    // The caller has its refusal but waits for the two accesses to its task (review F1).
    CHECK(h.callerDone(a) && h.core->callerBusy(a.request));
    // While detaching, the admitted operation changes nothing.
    CHECK(h.complete(idA, 0, blob(0x38)) == kReturnNotAttached);
    CHECK(h.unmap(surface) == kReturnNotAttached);
    // Its mappings finish after the sweep: released, never installed.
    const long surfaceReleases = ledger.surfaceMapReleases, callerReleases = ledger.callerMapReleases;
    SurfaceMap *sm = TestCore::newSurfaceMap();
    CallerMap *cm = TestCore::newCallerMap();
    CHECK(sm && cm);
    sm->handle = reinterpret_cast<void *>(0x6000);
    cm->handle = reinterpret_cast<void *>(0x5000);
    uint64_t token = 0;
    Garbage g2;
    CHECK(h.core->endMapSurface(ms, sm, &token, g2) == kReturnNotFound && token == 0);
    CHECK(h.core->callerBusy(a.request) && !g2.wakeCallers);
    CHECK(h.core->endMapCaller(mc, cm, &token, g2) == kReturnNotFound && token == 0);
    CHECK(!h.core->callerBusy(a.request) && g2.wakeCallers);
    h.drain(g2);
    // The late caller map goes to the waiting caller, which releases it before it returns.
    CHECK(ledger.surfaceMapReleases == surfaceReleases + 1 && ledger.callerMapReleases == callerReleases);
    CHECK(h.finish(a).reason == kPianoAneReason_helper_died);
    CHECK(ledger.callerMapReleases == callerReleases + 1);
    CHECK(h.stat(kPianoAneStat_surface_maps_live) == 0 && h.stat(kPianoAneStat_caller_maps_live) == 0);
    // The operation ends: the exit completes and the next helper attaches.
    CHECK(h.core->endHelperOp());
    CHECK(h.core->helperGone());
    h.attach();
    const uint64_t gen2 = h.generation;
    CHECK(gen2 == gen1 + 1);

    // The new helper's request and surface; the old generation names them (predictable ids and tokens): refused.
    auto b = h.call(Path::Regular, 4, in, 0x38, 0, false);
    CHECK(h.takeNext(hdr));
    const uint64_t idB = hdr.requestId;
    uint64_t surfaceB = 0;
    CHECK(h.mapSurface(idB, 0x77, &surfaceB) == 0);
    CHECK(!h.core->beginHelperOp(gen1));
    uint64_t remaining = 0;
    Access x;
    LockAccess la;
    Notify n;
    Request *pinned = nullptr;
    PianoAneRequestHeader none{};
    Garbage g3;
    CHECK(h.core->complete(gen1, idB, 0, 0, 0, 0, nullptr, 0, h.now, g3) == kReturnNotAttached);
    CHECK(h.core->beginAccess(gen1, Op::CopyIn, idB, 0x10000, 16, x) == kReturnNotAttached);
    CHECK(h.core->beginAccess(gen1, Op::MapSurface, idB, 0x77, 0, x) == kReturnNotAttached);
    CHECK(h.core->unmap(gen1, surfaceB, g3) == kReturnNotAttached);
    CHECK(h.core->beginLock(gen1, surfaceB, 0, 0, true, la) == kReturnNotAttached);
    CHECK(h.core->extendDeadline(gen1, idB, 1000, h.now, &remaining, g3) == kReturnNotAttached);
    CHECK(h.core->setAbortCompletion(gen1, idB, 0, false, 0, 0, nullptr, 0) == kReturnNotAttached);
    CHECK(h.core->prepareNotify(gen1, idB, 0, true, 0, 0, nullptr, 0, n, g3) == kReturnNotAttached);
    CHECK(!h.core->takeNext(gen1, h.now, none, &pinned) && !pinned);
    h.drain(g3);
    CHECK(h.stat(kPianoAneStat_surface_maps_live) == 1 && h.stat(kPianoAneStat_in_flight) == 1);
    // The current helper's own calls work.
    CHECK(h.unmap(surfaceB) == 0);
    CHECK(h.complete(idB, 0, blob(0x38)) == 0);
    CHECK(h.callerDone(b) && h.finish(b).status == 0);
    h.detach();
    CHECK(h.core->idle());
    checkBalanced();
}

static void testClientClose()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    auto in = blob(0xc50);
    put32(in.data() + 0x40, 0x99);
    // Client 5: one queued, one dequeued, one async pending, one surface mapping. Client 6: one queued (untouched).
    auto queued = h.call(Path::Regular, 6, blob(0x10), 0, 0, false, 5);
    CHECK(h.takeNext(hdr));
    auto dequeued = h.call(Path::Direct, 2, in, 0x40, 0, true, 5);
    auto pending = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true, 5);
    CHECK(h.takeNext(hdr) && hdr.requestId == dequeued.request->id);
    uint64_t surface = 0;
    CHECK(h.mapSurface(hdr.requestId, 0x99, &surface) == 0);
    CHECK(h.takeNext(hdr) && hdr.requestId == pending.request->id);
    CHECK(h.complete(hdr.requestId, 0, blob(0x40)) == 0);
    const uint64_t pendingId = hdr.requestId;
    CHECK(h.callerDone(pending));
    CHECK(h.finish(pending).status == 0);
    auto other = h.call(Path::Regular, 6, blob(0x10), 0, 0, false, 6);
    // queued's request id was dequeued first: complete it later as cancelled.
    const uint64_t queuedId = queued.request->id, dequeuedId = dequeued.request->id;

    h.clientClosed(5);
    CHECK(h.stat(kPianoAneStat_surface_maps_orphaned) == 1 && h.stat(kPianoAneStat_surface_maps_live) == 1);
    CHECK(h.callerDone(queued) && h.callerDone(dequeued));
    CHECK(h.finish(queued).status == kReturnAborted);
    CHECK(h.finish(dequeued).status == kReturnAborted);
    CHECK(!h.callerDone(other));
    // Notices: kind 2 first, then kind 3 for both dequeued ones, then the other client's call.
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindClientClosed && hdr.clientId == 5 && hdr.requestId == 0);
    std::set<uint64_t> cancelledIds;
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled);
    cancelledIds.insert(hdr.requestId);
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled);
    cancelledIds.insert(hdr.requestId);
    CHECK((cancelledIds == std::set<uint64_t>{queuedId, dequeuedId}));
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCall && hdr.clientId == 6);
    CHECK(h.complete(queuedId, 0) == 0 && h.complete(dequeuedId, 0) == 0);
    // The async pending request ended without a completion; its reference was released by the kext.
    CHECK(ledger.sends[pending.port].empty() && ledger.kextReleases[pending.port] == 1);
    CHECK(h.notify(pendingId, 0, true) == kReturnNotFound);
    // The orphaned surface mapping stays valid until Unmap.
    CHECK(h.surfaceLock(surface, 0, 0, true) == 0);
    CHECK(h.unmap(surface) == 0);
    CHECK(h.unmap(surface) == kReturnNotPermitted);
    CHECK(h.complete(hdr.requestId, 0) == 0);
    CHECK(h.callerDone(other));
    h.finish(other);
    CHECK(h.core->idle());
    h.detach();
    checkBalanced();
}

constexpr uint64_t kCallback = 0x00000001a2b3c4d0ull;   // a client's completion function (raw pointer)
constexpr uint64_t kRefcon = 0x0000600001234560ull;

static void testAsync()
{
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    // Notify non-final, then final; notify after final refused.
    auto c = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr) && (hdr.flags & kPianoAneRequestAsync) && hdr.scalarInCount == 1 && hdr.scalarIn[0] == 7);
    CHECK(h.complete(hdr.requestId, 0, blob(0x40, 3), 0, 0, 1000) == 0);
    const uint64_t id = hdr.requestId;
    // The helper may notify before the caller thread ran: the reference is the kext's from Complete on.
    CHECK(h.notify(id, 0, false, {1, 2, 3}, kCallback, kRefcon) == 0);
    CHECK(h.callerDone(c));
    CHECK(h.finish(c).status == 0);
    CHECK(h.notify(id, 0, false, std::vector<uint64_t>(17, 0), kCallback, kRefcon) == kReturnBadArgument);
    CHECK(h.notify(id, 5, true, {9}, kCallback, kRefcon) == 0);
    CHECK(h.notify(id, 5, true, {9}, kCallback, kRefcon) == kReturnNotFound);
    CHECK(ledger.sends[c.port].size() == 2 && ledger.sends[c.port][1].result == 5);
    CHECK((ledger.sends[c.port][0].args == std::vector<uint64_t>{1, 2, 3}));
    CHECK(ledger.sends[c.port][1].ref[1] == kCallback && ledger.sends[c.port][1].ref[2] == kRefcon);
    CHECK(ledger.kextReleases[c.port] == 1);

    // Async deadline without an abort target: the reference is released, no message (async_aborted_silent).
    auto d = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0, blob(0x40), 0, 0, 0) == 0);
    CHECK(h.callerDone(d) && h.finish(d).status == 0);
    CHECK(h.expire() == h.now + kDefaultAsyncUs);
    h.now += kDefaultAsyncUs;
    CHECK(h.expire() == 0);
    CHECK(ledger.sends[d.port].empty() && ledger.kextReleases[d.port] == 1);
    CHECK(h.stat(kPianoAneStat_async_aborted_silent) == 1 && h.stat(kPianoAneStat_async_aborted) == 0);
    CHECK(h.expire() == 0 && ledger.sends[d.port].empty());

    // Custom abort completion, async deadline capped at 600 s, ExtendDeadline on async pending.
    auto e = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    const uint64_t eid = hdr.requestId;
    CHECK(h.core->setAbortCompletion(h.generation, eid, 0x42, true, kCallback, kRefcon, std::vector<uint64_t>(16, 8).data(), 16) == 0);
    CHECK(h.core->setAbortCompletion(h.generation, eid, 0x42, true, kCallback, kRefcon, nullptr, 17) == kReturnBadArgument);
    CHECK(h.complete(eid, 0, blob(0x40), 0, 0, 10000000) == 0);
    CHECK(h.callerDone(e) && h.finish(e).status == 0);
    CHECK(h.expire() == h.now + kMaxDeadlineUs);
    uint64_t remaining = 0;
    Garbage g;
    CHECK(h.core->extendDeadline(h.generation, eid, 1000, h.now, &remaining, g) == 0 && remaining == kPianoAneMaxDeadlineMs);
    h.drain(g);
    h.now += kMaxDeadlineUs;
    h.expire();
    CHECK(ledger.sends[e.port].size() == 1 && ledger.sends[e.port][0].result == 0x42);
    CHECK(ledger.sends[e.port][0].args == std::vector<uint64_t>(16, 8));
    CHECK(ledger.sends[e.port][0].ref[1] == kCallback && ledger.sends[e.port][0].ref[2] == kRefcon);
    CHECK(h.stat(kPianoAneStat_async_aborted) == 1);

    // A non-successful Complete of an async call: the reference goes back with the error (IPC releases it).
    auto f = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, kReturnUnsupported) == 0);
    CHECK(h.callerDone(f));
    const Outcome of = h.finish(f);
    CHECK(of.status == kReturnUnsupported && !of.asyncAdopted && ledger.kextReleases.count(f.port) == 0);
    CHECK(h.notify(hdr.requestId, 0, true, {}, kCallback, kRefcon) == kReturnNotFound);
    CHECK(h.stat(kPianoAneStat_async_dropped) == 1);

    // A final reply (Addendum 3): the request ends at Complete, its slot is free at once, the reference is released
    // exactly once with no message, nothing is async pending, and a later AsyncNotify is refused.
    {
        const uint64_t pendingTotal = h.stat(kPianoAneStat_async_pending_total);
        const uint64_t pendingNow = h.stat(kPianoAneStat_async_pending);
        auto fin = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
        CHECK(h.takeNext(hdr));
        const uint64_t fid = hdr.requestId;
        CHECK(h.complete(fid, 0, blob(0x40, 5), 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.stat(kPianoAneStat_in_flight) == 0);
        CHECK(h.callerDone(fin));
        const Outcome o = h.finish(fin);
        CHECK(o.status == 0 && o.asyncAdopted && o.reason == kPianoAneReason_none);
        CHECK(ledger.kextReleases[fin.port] == 1 && ledger.sends[fin.port].empty());
        CHECK(h.stat(kPianoAneStat_async_final) == 1);
        CHECK(h.stat(kPianoAneStat_async_pending_total) == pendingTotal);
        CHECK(h.stat(kPianoAneStat_async_pending) == pendingNow);
        CHECK(h.notify(fid, 0, true, {}, kCallback, kRefcon) == kReturnNotFound);
        CHECK(h.core->setAbortCompletion(h.generation, fid, 0, false, 0, 0, nullptr, 0) == kReturnNotFound);
        CHECK(h.expire() == 0 && ledger.kextReleases[fin.port] == 1);
        // 64 final replies in a row never fill the table.
        for (int i = 0; i < 2 * int(kPianoAneMaxInFlight); ++i) {
            auto q = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
            CHECK(h.takeNext(hdr));
            CHECK(h.complete(hdr.requestId, 0, blob(0x40), 0, 0, kPianoAneAsyncFinal) == 0);
            CHECK(h.callerDone(q) && h.finish(q).status == 0 && ledger.kextReleases[q.port] == 1);
        }
        CHECK(h.stat(kPianoAneStat_async_final) == 1 + 2 * kPianoAneMaxInFlight && h.stat(kPianoAneStat_in_flight) == 0);
        // The value means nothing to a synchronous call, and a failed async Complete still returns the error.
        auto sync = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
        CHECK(h.takeNext(hdr));
        CHECK(h.complete(hdr.requestId, 0, {}, 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.callerDone(sync) && h.finish(sync).status == 0);
        auto bad = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
        CHECK(h.takeNext(hdr));
        CHECK(h.complete(hdr.requestId, kReturnUnsupported, {}, 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.callerDone(bad));
        const Outcome ob = h.finish(bad);
        CHECK(ob.status == kReturnUnsupported && !ob.asyncAdopted && ledger.kextReleases.count(bad.port) == 0);
        CHECK(h.stat(kPianoAneStat_async_final) == 1 + 2 * kPianoAneMaxInFlight);
    }

    // Abort completion on a non-async request refused.
    auto s = h.call(Path::Regular, 6, blob(0x10), 0, 0, false);
    CHECK(h.takeNext(hdr));
    CHECK(h.core->setAbortCompletion(h.generation, hdr.requestId, 0, false, 0, 0, nullptr, 0) == kReturnNotFound);
    CHECK(h.complete(hdr.requestId, 0) == 0);
    CHECK(h.callerDone(s));
    h.finish(s);

    // A deadline on an async call before Complete: the error return lets IPC release it; the late Complete is ignored.
    auto t = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(t));
    CHECK(h.finish(t).reason == kPianoAneReason_deadline);
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled);
    CHECK(h.complete(hdr.requestId, 0, blob(0x40)) == 0);
    CHECK(h.core->idle());
    h.detach();
    checkBalanced();
}

// The async target rule (Addendum 2): the callback and refcon must each be named by the same client's selector-0
// inputs, the request's own evidence or its own async reference words.
// F4: the deadline timer is armed in the same locked step that computed the deadline. The race it closes: pass 1 computes
// a 600 s deadline and is preempted before arming; pass 2 arms a 1 s deadline; pass 1 resumes and arms its stale 600 s
// value. With armDeadlines() a pass cannot resume with a value computed before pass 2: every arm reflects the table
// at that moment, so the late pass re-arms the 1 s deadline.
static void testTimerArm()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    const long arms = ledger.arms;
    auto lng = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0, blob(0x40), 0, 0, kPianoAneMaxDeadlineMs) == 0);
    CHECK(h.callerDone(lng) && h.finish(lng).status == 0);
    const uint64_t longDeadline = h.now + kMaxDeadlineUs;
    CHECK(h.arm() == longDeadline);                    // pass 1 (in the old code: computed, then preempted)
    auto shrt = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true);
    CHECK(h.takeNext(hdr));
    const uint64_t shortId = hdr.requestId;
    CHECK(h.complete(shortId, 0, blob(0x40), 0, 0, 1000) == 0);
    CHECK(h.callerDone(shrt) && h.finish(shrt).status == 0);
    CHECK(h.arm() == h.now + 1000000);                 // pass 2: the short deadline
    CHECK(h.arm() == h.now + 1000000);                 // pass 1 resumes: it recomputes, the short deadline stays armed
    CHECK(ledger.arms == arms + 3);
    // ExtendDeadline (the short one, by 0 ms) asks for a re-arm; the earliest deadline is still the short one.
    uint64_t remaining = 0;
    Garbage g;
    CHECK(h.core->extendDeadline(h.generation, shortId, 0, h.now, &remaining, g) == 0 && g.rearmTimer);
    h.drain(g);
    CHECK(h.arm() == h.now + 1000000);
    // The short deadline passes: it expires on that arm, and the timer moves to the long one.
    h.now += 1000000;
    CHECK(h.arm() == longDeadline);
    CHECK(ledger.sends[shrt.port].empty() && ledger.kextReleases[shrt.port] == 1);
    CHECK(h.stat(kPianoAneStat_async_pending) == 1);
    // Nothing pending: no arm (a stale timer firing finds nothing due).
    h.now = longDeadline;
    const long before = ledger.arms;
    h.arm();
    CHECK(ledger.arms == before && h.stat(kPianoAneStat_async_pending) == 0);
    CHECK(h.core->idle());
}

static void testAsyncTargets()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    constexpr uint64_t cb1 = 0x1000a0000, rc1 = 0x60000a000, cb2 = 0x1000b0000, rc2 = 0x60000b000;
    h.open(1, cb1, rc1);
    h.open(2, cb2, rc2);
    CHECK(h.stat(kPianoAneStat_client_opens_kept) == 2);

    auto pendingOf = [&h, &hdr](uint64_t clientId, std::vector<uint8_t> in) {
        auto c = h.call(Path::Direct, 2, in, 0x40, 0, true, clientId);
        CHECK(h.takeNext(hdr) && hdr.requestId == c.request->id);
        CHECK(h.complete(hdr.requestId, 0, blob(0x40)) == 0);
        CHECK(h.callerDone(c) && h.finish(c).status == 0);
        return std::make_pair(c, hdr.requestId);
    };
    // A request whose own inline bytes name 0x7000 (at offset 0x24, a multiple of 4).
    auto own = blob(0xc50);
    put64(own.data() + 0x24, 0x7000);
    auto [a, idA] = pendingOf(1, own);
    // Another request of the same client still dequeued, and a completed one, both naming other values.
    auto foreignIn = blob(0xc50);
    put64(foreignIn.data() + 0x40, 0x7777000);
    auto foreign = h.call(Path::Direct, 2, foreignIn, 0x40, 0, true, 1);
    CHECK(h.takeNext(hdr));
    const uint64_t foreignId = hdr.requestId;
    auto doneIn = blob(0x38);
    put64(doneIn.data() + 8, 0x8888000);
    auto done = h.call(Path::Regular, 4, doneIn, 0x38, 0, false, 1);
    CHECK(h.takeNext(hdr));
    CHECK(h.complete(hdr.requestId, 0, blob(0x38)) == 0);
    CHECK(h.callerDone(done));
    h.finish(done);
    // Another client's request whose bytes name a value.
    auto otherIn = blob(0xc50);
    put64(otherIn.data() + 0x80, 0x9999000);
    auto [o, idO] = pendingOf(2, otherIn);

    const uint64_t refusedBefore = h.stat(kPianoAneStat_refused_async_target);
    CHECK(h.notify(idA, 0, false, {}, cb1, rc1) == 0);                          // the client's own open bytes
    CHECK(h.notify(idA, 0, false, {}, 0x7000, rc1) == 0);                       // the request's own evidence
    CHECK(h.notify(idA, 0, false, {}, cb2, rc1) == kReturnNotPermitted);        // callback from another client's open
    CHECK(h.notify(idA, 0, false, {}, cb1, rc2) == kReturnNotPermitted);        // refcon from another client's open
    CHECK(h.notify(idA, 0, false, {}, cb1, 0x123450) == kReturnNotPermitted);   // refcon absent
    CHECK(h.notify(idA, 0, false, {}, 0x1000c0000, rc1) == kReturnNotPermitted); // refcon present, callback not
    CHECK(h.notify(idA, 0, false, {}, 0x7777000, rc1) == kReturnNotPermitted);  // a foreign request's bytes
    CHECK(h.notify(idA, 0, false, {}, 0x8888000, rc1) == kReturnNotPermitted);  // a completed request's bytes
    CHECK(h.notify(idA, 0, false, {}, 0x9999000, rc1) == kReturnNotPermitted);  // another client's request
    CHECK(h.notify(idA, 0, false, {}, cb1 + 4, rc1) == kReturnNotPermitted);    // near is not equal
    CHECK(h.notify(idO, 0, false, {}, cb2, rc2) == 0);
    CHECK(h.notify(idO, 0, false, {}, cb1, rc1) == kReturnNotPermitted);
    CHECK(h.stat(kPianoAneStat_refused_async_target) == refusedBefore + 9);
    CHECK(ledger.sends[a.port].size() == 2 && ledger.sends[o.port].size() == 1);
    CHECK(ledger.sends[a.port][1].ref[1] == 0x7000 && ledger.sends[a.port][1].ref[2] == rc1);
    // The same rule for SetAbortCompletion (while dequeued: the CopyIn evidence counts too).
    CHECK(h.core->setAbortCompletion(h.generation, foreignId, 1, true, cb2, rc1, nullptr, 0) == kReturnNotPermitted);
    CHECK(h.core->setAbortCompletion(h.generation, foreignId, 1, true, 0x7777000, rc1, nullptr, 0) == 0);
    CHECK(h.core->setAbortCompletion(h.generation, idA, 1, true, 0x7777000, rc1, nullptr, 0) == kReturnNotPermitted);
    CHECK(h.core->setAbortCompletion(h.generation, idA, 1, false, 0, 0, nullptr, 0) == 0);
    // A target named only by the request's CopyIn evidence: accepted for the abort completion while dequeued, and
    // (stricter-branch 4 relaxed) still for AsyncNotify after Complete: the evidence stays while async pending.
    {
        h.memory.base = 0x20000;
        h.memory.bytes = blob(0x1000);
        put64(h.memory.bytes.data(), 0x5550000);
        put64(h.memory.bytes.data() + 8, 0x6660000);
        auto c = h.call(Path::Direct, 2, directory(0x20000, 0x100, 0xc50, 0x10), 0x40, 0, true, 1);
        CHECK(h.takeNext(hdr));
        const uint64_t id = hdr.requestId;
        CHECK(h.notify(id, 0, false, {}, 0x5550000, 0x6660000) == kReturnNotFound);   // not async pending yet
        CHECK(h.core->setAbortCompletion(h.generation, id, 1, true, 0x5550000, 0x6660000, nullptr, 0) ==
              kReturnNotPermitted);
        CHECK(h.copyIn(id, 0x20000, 0x10) == 0);
        CHECK(h.core->setAbortCompletion(h.generation, id, 1, true, 0x5550000, 0x6660000, nullptr, 0) == 0);
        CHECK(h.complete(id, 0, blob(0x40)) == 0);
        CHECK(h.callerDone(c) && h.finish(c).status == 0);
        CHECK(h.copyIn(id, 0x20000, 0x10) == kReturnNotPermitted);                 // no access after Complete
        CHECK(h.notify(id, 0, false, {}, 0x5550000, 0x6660000) == 0);
        CHECK(h.notify(id, 0, true, {}, 0x6660000, 0x5550000) == 0);
        CHECK(ledger.sends[c.port].size() == 2 && ledger.sends[c.port][0].ref[1] == 0x5550000);
    }
    // The caller's own async reference words (a client that passed its callback the standard way).
    {
        uint64_t ref[8] = {0x4440 | 1, 0xabc000, 0xdef000};
        const uint64_t scalar = 1;
        auto in = blob(0xc50);
        Submission sub{};
        sub.clientId = 3;
        sub.client = &fakeClient;
        sub.process = "refs";
        sub.path = Path::Direct;
        sub.selector = 2;
        sub.async = true;
        sub.scalarInCount = 1;
        sub.scalarIn = &scalar;
        sub.structIn = in.data();
        sub.structInSize = uint32_t(in.size());
        sub.structOutSize = 0x40;
        sub.asyncRef = ref;
        sub.asyncRefCount = 3;
        sub.wakePort = 0x4440;
        sub.clientEvidence = h.evidence(3);
        Request *r = TestCore::prepare(sub);
        Garbage g;
        Outcome refusal{};
        bool first = false;
        CHECK(h.core->submit(r, h.now, false, g, &refusal, &first));
        CHECK(h.takeNext(hdr) && hdr.requestId == r->id);
        CHECK(h.complete(hdr.requestId, 0, blob(0x40)) == 0);
        Harness::Call c;
        c.request = r;
        c.async = true;
        c.port = 0x4440;
        CHECK(h.callerDone(c) && h.finish(c).status == 0);
        CHECK(h.notify(hdr.requestId, 0, false, {}, 0xabc000, 0xdef000) == 0);
        CHECK(h.notify(hdr.requestId, 0, false, {}, 0x4440 | 1, 0xdef000) == kReturnNotPermitted);  // not word 0
        CHECK(h.notify(hdr.requestId, 0, true, {}, 0xdef000, 0xabc000) == 0);
    }
    // Repeated identical opens never evict (stricter-branch 2 relaxed: was the 4 most recent opens of any kind).
    h.open(4, 0x0f0000, 0x10);
    const uint64_t keptBefore = h.stat(kPianoAneStat_client_opens_kept);
    for (unsigned i = 0; i < 1000; ++i) h.open(4, 0x0e0000, 0x10);
    CHECK(h.stat(kPianoAneStat_client_opens_kept) == keptBefore + 1 && h.evidence(4)->count == 2);
    {
        auto [g0, idG] = pendingOf(4, blob(0xc50));
        CHECK(h.notify(idG, 0, false, {}, 0x0f0000, 0x10) == 0);
        CHECK(h.notify(idG, 0, true, {}, 0x0e0000, 0x10) == 0);
    }
    // Past kClientOpenSnapshots distinct inputs the oldest goes.
    for (uint64_t i = 1; i <= kClientOpenSnapshots + 1; ++i) h.open(4, 0x100000 * i, 0x10);
    auto [f, idF] = pendingOf(4, blob(0xc50));
    CHECK(h.notify(idF, 0, false, {}, 0x100000, 0x10) == kReturnNotPermitted);
    CHECK(h.notify(idF, 0, false, {}, 0x0f0000, 0x10) == kReturnNotPermitted);
    for (uint64_t i = 2; i <= kClientOpenSnapshots + 1; ++i) CHECK(h.notify(idF, 0, false, {}, 0x100000 * i, 0x10) == 0);
    // Client close drops the client evidence; a later open of the closed client is not kept.
    const uint64_t kept = h.stat(kPianoAneStat_client_opens_kept);
    h.clientClosed(4);
    ClientEvidence *ce = h.evidence(4);
    CHECK(ce->dropped && ce->count == 0);
    for (auto &row : ce->open) for (uint8_t byte : row) CHECK(byte == 0);
    h.open(4, 0x100000, 0x10);
    CHECK(ce->count == 0 && h.stat(kPianoAneStat_client_opens_kept) == kept);
    CHECK(h.notify(idF, 0, false, {}, 0x200000, 0x10) == kReturnNotFound);     // ended with its client
    // Clean up: the rest end.
    CHECK(h.notify(idA, 0, true, {}, cb1, rc1) == 0);
    CHECK(h.notify(idO, 0, true, {}, cb2, rc2) == 0);
    CHECK(h.complete(foreignId, 0, blob(0x40)) == 0);
    CHECK(h.callerDone(foreign) && h.finish(foreign).status == 0);
    h.detach();
    // The foreign request's abort target was accepted: helper death sends it.
    CHECK(ledger.sends[foreign.port].size() == 1 && ledger.sends[foreign.port][0].ref[1] == 0x7777000);
    CHECK(h.core->idle());
    checkBalanced();
}

// ---------------------------------------------------------------------------------------------------------------
// Evidence rules

static void testEvidence()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    h.memory.base = 0x100000;
    h.memory.bytes = blob(0x400000, 0xee);   // u64 0xeeee...: every pair of it overflows, it names nothing

    // The directory names [0x100000, +0x1000) at offset 4 and one address at offset 28 (multiples of 4, not of 8).
    // The 0xff filler makes every other pair overflow, so these are the only ranges below 2^44.
    std::vector<uint8_t> in = blob(0x30, 0xff);
    put64(in.data() + 4, 0x100000);
    put64(in.data() + 12, 0x1000);
    put64(in.data() + 28, 0x180000);
    auto c = h.call(Path::Regular, 2, in, 0, 0, false);
    // TOCTOU: the caller rewrites its input after submission; the kext's snapshot still decides.
    std::fill(in.begin(), in.end(), 0xff);
    CHECK(h.takeNext(hdr));
    const uint64_t id = hdr.requestId;
    std::vector<uint8_t> got;
    CHECK(h.copyIn(id, 0x100000, 0x1000, &got) == 0 && got.size() == 0x1000);
    CHECK(h.copyIn(id, 0x100fff, 1) == 0);
    CHECK(h.copyIn(id, 0x100fff, 2) == kReturnNotPermitted);          // one byte past
    CHECK(h.copyIn(id, 0x0fffff, 2) == kReturnNotPermitted);          // one byte before
    CHECK(h.copyIn(id, 0x100000, 0) == kReturnNotPermitted);          // zero length
    CHECK(h.copyIn(id, UINT64_MAX - 1, 4) == kReturnNotPermitted);    // a + n overflows
    CHECK(h.copyIn(id, 0x100000, kMaxCopy + 1) == kReturnNotPermitted);
    // Named address: up to 64 KiB.
    CHECK(h.copyIn(id, 0x180000, kMaxAddressCopy) == 0);
    CHECK(h.copyIn(id, 0x180000, kMaxAddressCopy + 1) == kReturnNotPermitted);
    CHECK(h.copyIn(id, 0x180008, 8) == kReturnNotPermitted);          // not the named address
    // CopyOut: a named range only, never a named address alone.
    CHECK(h.copyOut(id, 0x100800, blob(0x800, 1)) == 0);
    CHECK(h.copyOut(id, 0x100800, blob(0x801, 1)) == kReturnNotPermitted);
    CHECK(h.copyOut(id, 0x180000, blob(8, 1)) == kReturnNotPermitted);
    CHECK(h.copyOut(id, 0x100000, {}) == kReturnNotPermitted);
    // The helper's CopyOut bytes are not evidence: they name a range nobody else named.
    std::vector<uint8_t> forged = blob(16);
    put64(forged.data(), 0x200000);
    put64(forged.data() + 8, 0x100);
    CHECK(h.copyOut(id, 0x100000, forged) == 0);
    CHECK(h.copyIn(id, 0x200000, 0x10) == kReturnNotPermitted);
    // ...but a CopyIn that reads them back makes them evidence (the kext's own copy of caller memory): nested evidence.
    CHECK(h.copyIn(id, 0x100000, 16) == 0);
    CHECK(h.copyIn(id, 0x200000, 0x100) == 0);
    CHECK(h.copyOut(id, 0x200000, blob(0x100, 2)) == 0);                 // the range, by CopyOut
    CHECK(h.copyOut(id, 0x200000, blob(0x101, 2)) == kReturnNotPermitted);
    CHECK(h.copyIn(id, 0x200000, 0x101) == 0);                           // the named address (<= 64 KiB)
    CHECK(h.copyIn(id, 0x2000f8, 0x10) == kReturnNotPermitted);         // straddles the range end
    // TOCTOU on CopyIn evidence: the caller's memory changes after the CopyIn; the kept copy still decides.
    std::vector<uint8_t> moved = blob(16);
    put64(moved.data(), 0x300000);
    put64(moved.data() + 8, 0x100);
    CHECK(h.memory.write(0x100000, moved.data(), 16));
    CHECK(h.copyIn(id, 0x300000, 0x10) == kReturnNotPermitted);
    CHECK(h.copyIn(id, 0x200000, 0x10) == 0);
    // MapCallerRange: named range, <= 1 GiB, not evidence.
    uint64_t token = 0;
    CHECK(h.mapCaller(id, 0x100000, 0x1000, &token) == 0 && (token & kCallerMapTokenBit));
    CHECK(h.mapCaller(id, 0x100000, 0x1001, &token) == kReturnNotPermitted);
    CHECK(h.mapCaller(id, 0x180000, 8, &token) == kReturnNotPermitted);   // a named address does not map
    CHECK(h.mapCaller(id, 0x100000, 0, &token) == kReturnNotPermitted);
    CHECK(h.mapCaller(id, 0x100000, 0x1000, &token, true) == kReturnNoMemory);
    // Surfaces: the id must be in the evidence at a multiple of 4; zero never.
    uint64_t surface = 0;
    CHECK(h.mapSurface(id, 0, &surface) == kReturnNotPermitted);
    CHECK(h.mapSurface(id, 0x00180000, &surface) == 0);     // the u32 at offset 28 (low half of the address)
    CHECK(h.mapSurface(id, 0x12345678, &surface) == kReturnNotPermitted);
    uint64_t failed = 0;
    CHECK(h.mapSurface(id, 0x00180000, &failed, true) == kReturnNotFound);   // lookup failure
    CHECK(h.stat(kPianoAneStat_rule_lookup_failed) == 1);
    CHECK(h.complete(id, 0) == 0);
    // After Complete: no access, caller-range mappings released, the surface mapping stays.
    CHECK(h.copyIn(id, 0x100000, 4) == kReturnNotPermitted);
    CHECK(h.unmap(token) == kReturnNotPermitted);
    CHECK(h.stat(kPianoAneStat_caller_maps_live) == 0 && h.stat(kPianoAneStat_surface_maps_live) == 1);
    CHECK(h.callerDone(c));
    h.finish(c);
    CHECK(h.unmap(surface) == 0);
    CHECK(h.stat(kPianoAneStat_rule_not_named) > 0 && h.stat(kPianoAneStat_rule_overflow) == 1);
    CHECK(h.stat(kPianoAneStat_rule_zero_length) == 3 && h.stat(kPianoAneStat_rule_surface_zero) == 1);
    h.detach();
    checkBalanced();
}

static void testEvidenceShapes()
{
    // Pure scanner rules.
    uint8_t b[32] = {};
    put64(b + 8, 0x1000);
    put64(b + 16, 0x10);
    CHECK(blobNamesRange(b, sizeof b, 0x1000, 0x10));
    CHECK(!blobNamesRange(b, sizeof b, 0x1000, 0x11));
    CHECK(!blobNamesRange(b, 23, 0x1000, 1));                 // the pair straddles the blob end
    CHECK(blobNamesRange(b, 24, 0x1000, 1));
    uint8_t odd[32] = {};
    put64(odd + 6, 0x1000);                                  // offset 6: not a multiple of 4
    put64(odd + 14, 0x10);
    CHECK(!blobNamesRange(odd, sizeof odd, 0x1000, 1));
    CHECK(!blobNamesAddress(odd, sizeof odd, 0x1000));
    uint8_t zero[16] = {};
    put64(zero, 0x1000);                                     // L = 0
    CHECK(!blobNamesRange(zero, sizeof zero, 0x1000, 1));
    uint8_t wrap[16];
    put64(wrap, UINT64_MAX - 15);
    put64(wrap + 8, 32);                                     // A + L overflows: not a range
    CHECK(!blobNamesRange(wrap, sizeof wrap, UINT64_MAX - 15, 1));
    put64(wrap + 8, 16);                                     // A + L == 2^64: overflows as well
    CHECK(!blobNamesRange(wrap, sizeof wrap, UINT64_MAX - 15, 1));
    put64(wrap + 8, 15);
    CHECK(blobNamesRange(wrap, sizeof wrap, UINT64_MAX - 15, 15));
    CHECK(!blobNamesRange(wrap, sizeof wrap, UINT64_MAX - 15, 16));
    CHECK(!blobNamesAddress(b, 7, 0));
    CHECK(blobNamesSurface(b, 12, 0x1000) && !blobNamesSurface(b, 11, 0x1000));
    // Every 4-aligned offset of a random blob (cross-check with a slow reference).
    std::mt19937_64 random(7);
    for (int round = 0; round < 200; ++round) {
        std::vector<uint8_t> v(1 + random() % 96);
        for (auto &x : v) x = uint8_t(random() % 4);
        const uint64_t a = random() % 0x400, n = 1 + random() % 0x40;
        bool expect = false;
        for (size_t o = 0; o + 16 <= v.size(); o += 4) {
            uint64_t A = load64(v.data() + o), L = load64(v.data() + o + 8);
            unsigned __int128 end = (unsigned __int128)A + L;
            if (L >= 1 && end <= UINT64_MAX && a >= A && (unsigned __int128)a + n <= end) expect = true;
        }
        CHECK(blobNamesRange(v.data(), v.size(), a, n) == expect);
    }
}

static void testEvidenceBudget()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    h.memory.base = 0x40000000;
    h.memory.bytes = blob(6u << 20, 0);
    auto c = h.call(Path::Regular, 2, directory(0x40000000, 6u << 20), 0, 0, false);
    CHECK(h.takeNext(hdr));
    // Four 1 MiB CopyIns are kept (4 MiB budget); the fifth is returned but not kept.
    for (int i = 0; i < 5; ++i) CHECK(h.copyIn(hdr.requestId, 0x40000000 + (uint64_t(i) << 20), 1u << 20) == 0);
    CHECK(h.stat(kPianoAneStat_evidence_not_kept) == 1);
    // A range named only in the fifth blob is therefore not evidence.
    std::vector<uint8_t> pair = blob(16);
    put64(pair.data(), 0x50000000);
    put64(pair.data() + 8, 4);
    CHECK(h.memory.write(0x40000000 + (5u << 20) - 16, pair.data(), 16));
    CHECK(h.copyIn(hdr.requestId, 0x40000000 + (5u << 20) - 16, 16) == 0);   // not kept either: budget
    CHECK(h.copyIn(hdr.requestId, 0x50000000, 4) == kReturnNotPermitted);
    CHECK(h.complete(hdr.requestId, 0) == 0);
    CHECK(h.callerDone(c));
    h.finish(c);
    // No blob count bound (stricter-branch 3 relaxed: was 255 kept CopyIns): 300 small CopyIns are all kept, and a
    // range named only in the 300th is evidence. Small ones are charged kEvidenceMinCharge each, so the budget alone
    // bounds their number.
    auto d = h.call(Path::Regular, 2, directory(0x40000000, 0x1000), 0, 0, false);
    CHECK(h.takeNext(hdr));
    for (unsigned i = 0; i < 299; ++i) CHECK(h.copyIn(hdr.requestId, 0x40000000, 4) == 0);
    put64(pair.data(), 0x40002000);   // outside the inline input's range
    put64(pair.data() + 8, 8);
    CHECK(h.memory.write(0x40000100, pair.data(), 16));
    CHECK(h.copyIn(hdr.requestId, 0x40002000, 8) == kReturnNotPermitted);
    CHECK(h.copyIn(hdr.requestId, 0x40000100, 16) == 0);
    CHECK(h.stat(kPianoAneStat_evidence_not_kept) == 2);
    CHECK(h.copyIn(hdr.requestId, 0x40002000, 8) == 0);   // named only by the 300th blob
    // The charge: (budget / kEvidenceMinCharge) tiny blobs fill it; the next is returned but not kept.
    const uint64_t room = kEvidenceBudget / kEvidenceMinCharge - 301;
    for (uint64_t i = 0; i < room; ++i) CHECK(h.copyIn(hdr.requestId, 0x40000000, 4) == 0);
    CHECK(h.stat(kPianoAneStat_evidence_not_kept) == 2);
    CHECK(h.copyIn(hdr.requestId, 0x40000000, 4) == 0);
    CHECK(h.stat(kPianoAneStat_evidence_not_kept) == 3);
    CHECK(h.complete(hdr.requestId, 0) == 0);
    CHECK(h.callerDone(d));
    h.finish(d);
    h.detach();
    checkBalanced();
}

static void testSurfaces()
{
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    std::vector<uint8_t> in = blob(0xc28);
    for (uint32_t i = 0; i < 0xc28 / 4; ++i) put32(in.data() + 4 * i, 0x1000 + i);
    auto c = h.call(Path::Direct, 5, in, 0xc28, 1, false);
    CHECK(h.takeNext(hdr));
    // Limit: 1024 live surface mappings.
    std::vector<uint64_t> tokens;
    for (unsigned i = 0; i < kMaxSurfaceMaps; ++i) {
        uint64_t t = 0;
        CHECK(h.mapSurface(hdr.requestId, 0x1000 + (i % (0xc28 / 4)), &t) == 0);
        tokens.push_back(t);
    }
    uint64_t t = 0;
    CHECK(h.mapSurface(hdr.requestId, 0x1000, &t) == kReturnNotPermitted);
    CHECK(h.stat(kPianoAneStat_rule_surface_limit) == 1);
    CHECK(h.unmap(tokens.back()) == 0);
    tokens.pop_back();
    CHECK(h.mapSurface(hdr.requestId, 0x1000, &t) == 0);
    tokens.push_back(t);
    // Locks: balanced, counted, undone on Unmap; unbalanced unlock and bad kinds refused; 64 distinct (kind,
    // options) records per mapping, any number of locks each.
    const uint64_t s = tokens.front();
    CHECK(h.surfaceLock(s, 2, 0, true) == kReturnNotPermitted);
    CHECK(h.surfaceLock(s, 0, 1, false) == kReturnNotPermitted);
    CHECK(h.surfaceLock(s | kCallerMapTokenBit, 0, 1, true) == kReturnNotPermitted);
    CHECK(h.surfaceLock(s, 0, 1, true) == 0);
    CHECK(h.surfaceLock(s, 1, 1, false) == kReturnNotPermitted);    // another kind: not this lock
    // Stricter-branch 6 relaxed: an unlock of the same kind with other options goes to IOSurface, which validates
    // them (before: refused unless the options matched).
    CHECK(h.surfaceLock(s, 0, 2, false) == 0);
    CHECK(h.surfaceLock(s, 0, 1, false) == kReturnNotPermitted);   // balanced: nothing left to unlock
    CHECK(h.surfaceLock(s, 0, 1, true) == 0 && h.surfaceLock(s, 0, 3, true) == 0);
    CHECK(h.surfaceLock(s, 0, 3, false) == 0 && h.surfaceLock(s, 0, 1, false) == 0);   // same options first
    CHECK(h.surfaceLock(s, 0, 1, false) == kReturnNotPermitted);
    CHECK(h.surfaceLock(s, 1, 0, true, false) == kReturnNotPermitted);   // IOSurface refused: not recorded
    CHECK(h.stat(kPianoAneStat_surface_locks_live) == 0);
    CHECK(h.surfaceLock(s, 1, 0, false) == kReturnNotPermitted);
    // An unlock IOSurface refused keeps the record (it is still undone later).
    CHECK(h.surfaceLock(s, 0, 7, true) == 0);
    CHECK(h.surfaceLock(s, 0, 7, false, false) == kReturnNotPermitted);
    CHECK(h.stat(kPianoAneStat_surface_locks_live) == 1);
    // Two unlocks of one lock run at once: the second finds no free record.
    LockAccess first;
    CHECK(h.core->beginLock(h.generation, s, 0, 7, false, first) == 0);
    CHECK(h.surfaceLock(s, 0, 7, false) == kReturnNotPermitted);
    {
        Garbage g0;
        h.core->endLock(first, true, g0);
        TestCore::drain(g0);
    }
    CHECK(h.stat(kPianoAneStat_surface_locks_live) == 0);
    for (unsigned i = 0; i < kMaxSurfaceLocks; ++i) CHECK(h.surfaceLock(s, 1, i, true) == 0);
    CHECK(h.surfaceLock(s, 1, 99, true) == kReturnNotPermitted);   // a 65th distinct (kind, options)
    CHECK(h.stat(kPianoAneStat_rule_lock_limit) == 1);
    // Stricter-branch 5 relaxed: repeated locks of one (kind, options) are counted, not limited to 64 per mapping.
    for (unsigned i = 0; i < 136; ++i) CHECK(h.surfaceLock(s, 1, 5, true) == 0);
    CHECK(h.stat(kPianoAneStat_surface_locks_live) == kMaxSurfaceLocks + 136);
    CHECK(h.surfaceLock(s, 1, 5, false) == 0 && h.stat(kPianoAneStat_surface_locks_live) == kMaxSurfaceLocks + 135);
    const size_t undone = ledger.undoneLocks.size();
    CHECK(h.unmap(s) == 0);
    CHECK(ledger.undoneLocks.size() == undone + kMaxSurfaceLocks + 135);
    CHECK(std::count(ledger.undoneLocks.begin() + long(undone), ledger.undoneLocks.end(),
                     std::make_pair(1u, 5u)) == 136);
    tokens.erase(tokens.begin());
    // A pinned mapping (a lock in progress) outlives Unmap; its lock is undone at the last reference.
    LockAccess la;
    CHECK(h.core->beginLock(h.generation, tokens.front(), 0, 3, true, la) == 0);
    CHECK(h.unmap(tokens.front()) == 0);
    Garbage g;
    h.core->endLock(la, true, g);
    TestCore::drain(g);
    CHECK(ledger.undoneLocks.size() == undone + kMaxSurfaceLocks + 136);
    tokens.erase(tokens.begin());
    CHECK(h.complete(hdr.requestId, 0, blob(0xc28), 1, 0) == 0);
    CHECK(h.callerDone(c));
    h.finish(c);
    // Helper death releases the rest.
    const long before = ledger.surfaceMapReleases;
    h.detach();
    CHECK(ledger.surfaceMapReleases == before + long(tokens.size()));
    CHECK(h.core->idle());
    checkBalanced();
}

// ---------------------------------------------------------------------------------------------------------------
// Threads: callers, helper threads, deaths and aborts under TSan, on a clock 1000 times faster than real time.

struct Threaded {
    std::mutex lock;
    std::condition_variable callers;
    std::condition_variable helpers;
    std::condition_variable ops;          // a detaching helper's last operation ended
    std::set<uint64_t> returnedIds;       // requests whose caller returned (under lock)
    std::unique_ptr<TestCore> core{new TestCore()};
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    uint64_t generation = 0;

    uint64_t now() const
    {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start)
                            .count()) * 1000 + 1;
    }
    std::chrono::steady_clock::time_point at(uint64_t us) const
    {
        return start + std::chrono::microseconds(us / 1000 + 1);
    }
    void wake(Garbage &g)
    {
        if (g.wakeCallers) callers.notify_all();
        if (g.wakeHelper) helpers.notify_all();
    }
};

static void testThreads()
{
    Threaded t;
    {
        std::lock_guard<std::mutex> hold(t.lock);
        t.generation = t.core->attachHelper(1);
    }
    std::atomic<bool> stop{false};
    std::atomic<unsigned> returned{0}, adopted{0};
    std::atomic<uint64_t> port{0x100000};
    constexpr unsigned kCallers = 6, kCallsEach = 300;
    std::vector<std::unique_ptr<ClientEvidence>> evidence;
    for (unsigned i = 0; i < kCallers; ++i) {
        evidence.emplace_back(new ClientEvidence());
        uint8_t open[kClientOpenBytes] = {};
        put64(open + 8, 0xcb000000u | (i + 1));
        put64(open + 16, 0x5ef00000u | (i + 1));
        std::lock_guard<std::mutex> hold(t.lock);
        t.core->noteClientOpen(evidence.back().get(), open);
    }

    auto caller = [&](unsigned index) {
        for (unsigned i = 0; i < kCallsEach; ++i) {
            const bool async = (i + index) % 3 == 0;
            const uint64_t wakePort = port.fetch_add(0x10);
            uint64_t ref[8] = {wakePort | 1};
            const uint64_t scalar = 1;
            std::vector<uint8_t> in = directory(0x1000, 0x100, async ? 0xc50 : 0x38);
            Submission s{};
            s.clientId = index + 1;
            s.client = &fakeClient;
            s.process = "thread";
            s.path = async ? Path::Direct : Path::Regular;
            s.selector = async ? 2 : 4;
            s.async = async;
            s.scalarInCount = async ? 1 : 0;
            s.scalarIn = &scalar;
            s.structIn = in.data();
            s.structInSize = uint32_t(in.size());
            s.structOutSize = async ? 0x40 : 0x38;
            s.asyncRef = ref;
            s.asyncRefCount = 1;
            s.wakePort = wakePort;
            s.clientEvidence = evidence[index].get();
            Request *r = TestCore::prepare(s);
            CHECK(r);
            Garbage g;
            Outcome out{};
            std::unique_lock<std::mutex> hold(t.lock);
            bool first = false;
            if (!t.core->submit(r, t.now(), false, g, &out, &first)) {
                t.wake(g);
                hold.unlock();
                TestCore::drain(g);
                if (async) {
                    std::lock_guard<std::mutex> l(ledger.lock);
                    ++ledger.ipcReleases[wakePort];
                }
                ++returned;
                // A refused caller does not spin on the lock (the helper's exit now waits for its operations, and a
                // spinning caller would starve it and refuse its remaining calls in a burst).
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            t.wake(g);
            const bool abort = (i * 7 + index) % 23 == 0;
            while (t.core->callerCheck(r, t.now(), abort, g) == Step::Wait) {
                t.callers.wait_until(hold, t.at(t.core->deadlineUs(r)));
            }
            while (t.core->callerBusy(r)) t.callers.wait(hold);   // as the kext's forward() (review F1)
            uint8_t reply[0x40];
            uint32_t size = 0, count = 0;
            uint64_t sc = 0;
            out = t.core->callerFinish(r, t.now(), reply, &size, &sc, &count, g);
            t.returnedIds.insert(out.requestId);
            t.wake(g);
            hold.unlock();
            TestCore::drain(g);
            if (async && !(out.status == 0 && out.asyncAdopted)) {
                std::lock_guard<std::mutex> l(ledger.lock);
                ++ledger.ipcReleases[wakePort];
            }
            if (out.asyncAdopted) ++adopted;
            ++returned;
        }
    };

    auto helper = [&](unsigned seed) {
        std::mt19937 random(seed);
        while (!stop.load()) {
            std::unique_lock<std::mutex> hold(t.lock);
            const uint64_t generation = t.generation;
            // One admitted operation per iteration, as the kext's control externalMethod (review F3).
            if (!t.core->beginHelperOp(generation)) {
                t.helpers.wait_for(hold, std::chrono::milliseconds(1));
                continue;
            }
            auto endOp = [&] {
                if (t.core->endHelperOp()) t.ops.notify_all();
            };
            PianoAneRequestHeader h{};
            Request *pinned = nullptr;
            if (!t.core->takeNext(generation, t.now(), h, &pinned)) {
                endOp();
                t.helpers.wait_for(hold, std::chrono::milliseconds(1));
                continue;
            }
            Garbage g;
            if (pinned) t.core->unpin(pinned, g);
            if (h.kind == kPianoAneKindClientClosed) {
                endOp();
                continue;
            }
            const unsigned action = random() % 10;
            if (h.kind == kPianoAneKindCall && action < 3) {
                // Access the caller outside the lock (pinned), as the kext does.
                Access a;
                const Op op = action == 2 ? Op::CopyOut : Op::CopyIn;
                if (t.core->beginAccess(generation, op, h.requestId, 0x1000, 0x10, a) == 0) {
                    hold.unlock();
                    Blob *b = op == Op::CopyIn ? TestCore::newBlob(0x10) : nullptr;
                    // A long access now and then, so the caller's deadline, abort and the helper's death race it.
                    if (action == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
                    else std::this_thread::yield();
                    hold.lock();
                    // No new helper attached while this operation ran, and the caller has not returned (F1, F3).
                    CHECK(t.core->generation() == generation);
                    CHECK(!t.returnedIds.count(h.requestId));
                    if (op == Op::CopyIn) t.core->endCopyIn(a, b, true, g);
                    else t.core->endCopyOut(a, true, g);
                }
            }
            if (action == 9) {
                // Leave it to the deadline.
            } else {
                std::vector<uint8_t> out(h.structOut, 0x5c);
                t.core->complete(generation, h.requestId, 0, 0, 0, 5, out.data(), out.size(), t.now(), g);
                if (h.flags & kPianoAneRequestAsync && action < 6) {
                    Notify n;
                    const uint64_t callback = 0xcb000000u | h.clientId, refcon = 0x5ef00000u | h.clientId;
                    if (t.core->prepareNotify(generation, h.requestId, 0, action < 4, callback, refcon, nullptr, 0, n, g) == 0) {
                        hold.unlock();
                        TestEnv::sendAsync(n.ref, n.wakePort, n.callback, n.refcon, n.result, n.args, n.count);
                        hold.lock();
                        t.core->finishNotify(n, g);
                    }
                }
            }
            t.core->expireAsync(t.now(), g);
            t.wake(g);
            hold.unlock();
            TestCore::drain(g);
            hold.lock();
            endOp();
        }
    };

    auto reaper = [&] {
        // The helper dies and comes back while calls run.
        for (int round = 0; round < 20 && !stop.load(); ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
            Garbage g;
            {
                std::lock_guard<std::mutex> hold(t.lock);
                t.core->detachHelper(t.generation, g);
                t.wake(g);
            }
            TestCore::drain(g);
            std::unique_lock<std::mutex> hold(t.lock);
            while (!t.core->helperGone()) t.ops.wait(hold);
            t.generation = t.core->attachHelper(1);
            CHECK(t.generation);
            for (uint64_t c = 1; c <= kCallers; c += 5) {
                Garbage g2;
                t.core->clientClosed(c + 100, nullptr, g2);   // other clients closing: notices only
                t.wake(g2);
            }
        }
    };

    std::vector<std::thread> threads;
    for (unsigned i = 0; i < kCallers; ++i) threads.emplace_back(caller, i);
    std::thread h1(helper, 1), h2(helper, 2), reap(reaper);
    for (auto &th : threads) th.join();
    stop.store(true);
    h1.join();
    h2.join();
    reap.join();
    Garbage g;
    {
        std::lock_guard<std::mutex> hold(t.lock);
        t.core->detachHelper(t.generation, g);
    }
    TestCore::drain(g);
    {
        std::lock_guard<std::mutex> hold(t.lock);
        CHECK(t.core->helperGone());
        CHECK(t.core->idle());
    }
    CHECK(returned.load() == kCallers * kCallsEach);
    {
        std::lock_guard<std::mutex> hold(t.lock);
        CHECK(t.core->stat(kPianoAneStat_calls_completed) > 0 && t.core->stat(kPianoAneStat_async_sent) > 0);
        CHECK(t.core->stat(kPianoAneStat_refused_async_target) == 0);
        std::printf("threads: %u calls returned, %u async adopted, %llu completions sent, %llu deadlines, %llu deaths\n",
                    returned.load(), adopted.load(), (unsigned long long)t.core->stat(kPianoAneStat_async_sent),
                    (unsigned long long)t.core->stat(kPianoAneStat_refused_deadline),
                    (unsigned long long)t.core->stat(kPianoAneStat_refused_helper_died));
    }
    checkBalanced();
}

// ---------------------------------------------------------------------------------------------------------------
// No-helper replies: byte-identical to the proof kext's recordAndReply (312c7a50f, kept verbatim below).

namespace proof {
using pianoane::Call;
using pianoane::Method;
using pianoane::Path;
using pianoane::Reply;
constexpr uint16_t kOpenBytes = 0x88;
constexpr uint16_t kStatusBytes = 0x80;
constexpr size_t kInputPrefix = 256;
constexpr uint32_t kUnsupported = 0xe00002c7u;
constexpr uint32_t kSuccess = 0;
constexpr uint32_t kAsync = 1u << 0, kInputDescriptor = 1u << 1, kOutputDescriptor = 1u << 2;
constexpr Method kRegularMethods[] = {
    {kOpenBytes, kOpenBytes, 0, 0, Reply::Open}, {0, 0, 0, 0, Reply::Close}, {0x20, 0, 0, 0, Reply::Refuse},
    {0x20, 0, 0, 0, Reply::Refuse}, {0x38, 0x38, 0, 0, Reply::Refuse}, {0x38, 0, 0, 0, Reply::Refuse},
    {0x10, 0, 0, 0, Reply::Refuse}, {0, kStatusBytes, 0, 0, Reply::Status}, {0x20, 0, 0, 0, Reply::Refuse},
    {0x20, 0, 0, 0, Reply::Refuse}, {0x10, 0x18, 0, 0, Reply::Refuse},
};
constexpr Method kDirectMethods[] = {
    {kOpenBytes, kOpenBytes, 0, 0, Reply::Open}, {0, 0, 0, 0, Reply::Close}, {0xc50, 0x40, 1, 0, Reply::Refuse},
    {0x28, 0, 0, 0, Reply::Refuse}, {0xc20, 0, 0, 0, Reply::Refuse}, {0xc28, 0xc28, 1, 1, Reply::Refuse},
    {0xc28, 0, 0, 0, Reply::Refuse}, {0x38, 0x18, 0, 0, Reply::Refuse}, {0x20, 0, 0, 0, Reply::Refuse},
    {0x208, 0, 0, 1, Reply::Refuse}, {0, 0, 1, 0, Reply::Refuse},
};
inline const Method *matchMethod(Path path, uint32_t selector, const Call &call)
{
    const auto &methods = path == Path::Direct ? kDirectMethods : kRegularMethods;
    if (selector >= sizeof(methods) / sizeof(methods[0])) return nullptr;
    if ((call.flags & kAsync) && (path != Path::Direct || selector != 2)) return nullptr;
    const Method &method = methods[selector];
    return call.structureIn == method.structureIn && call.structureOut == method.structureOut &&
           call.scalarIn == method.scalarIn && call.scalarOut <= method.maxScalarOut ? &method : nullptr;
}
struct CallResult {
    uint32_t status;
    uint32_t captured;
    bool matched;
};
inline CallResult recordAndReply(Path path, uint32_t selector, const Call &call, uint8_t (&prefix)[kInputPrefix])
{
    const Method *method = proof::matchMethod(path, selector, call);
    if (!method) return {kUnsupported, 0, false};
    const uint32_t capture = method->structureIn < kInputPrefix ? method->structureIn : kInputPrefix;
    const uint32_t copied = call.input && !(call.flags & kInputDescriptor) ? capture : 0;
    if (copied) memcpy(prefix, call.input, copied);
    uint32_t status = kUnsupported;
    switch (method->reply) {
        case Reply::Open:
            if (copied == kOpenBytes && call.output && !(call.flags & kOutputDescriptor)) {
                memset(call.output, 0, kOpenBytes);
                static_cast<uint8_t *>(call.output)[0x1c] = path == Path::Regular;
                status = kSuccess;
            }
            break;
        case Reply::Close:
            status = kSuccess;
            break;
        case Reply::Status:
            if (call.output && !(call.flags & kOutputDescriptor)) {
                memset(call.output, 0, kStatusBytes);
                status = kSuccess;
            }
            break;
        case Reply::Refuse:
            break;
    }
    return {status, copied, true};
}
} // namespace proof

static void testNoHelperIdentity()
{
    std::mt19937_64 random(1222);
    std::vector<uint8_t> templateIn(0xc50 + 64), templateOut(0xc50 + 64), input(0xc50), output(0xc50), outputProof(0xc50);
    for (auto &b : templateIn) b = uint8_t(random());
    for (auto &b : templateOut) b = uint8_t(random());
    unsigned rows = 0, variants = 0;
    for (const Path path : {Path::Regular, Path::Direct}) {
        const auto &table = path == Path::Direct ? proof::kDirectMethods : proof::kRegularMethods;
        for (uint32_t selector = 0; selector < 16; ++selector) {
            const bool known = selector < 11;
            rows += known;
            const Method base = known ? table[selector] : Method{0x20, 0, 0, 0, Reply::Refuse};
            std::vector<uint64_t> ins = {base.structureIn, base.structureIn + 1u, base.structureIn ? base.structureIn - 1u : 0u,
                                         0, 0xc50, UINT64_MAX};
            std::vector<uint64_t> outs = {base.structureOut, base.structureOut + 1u, 0, 0x80, 0x88, UINT64_MAX};
            for (uint64_t in : ins) for (uint64_t out : outs) for (uint32_t sin = 0; sin < 3; ++sin)
            for (uint32_t sout = 0; sout < 3; ++sout) for (uint32_t flags = 0; flags < 8; ++flags)
            for (int pointers = 0; pointers < 4; ++pointers) {
                // Fresh random contents per variant would cost more than the replies; a rotating template does.
                const size_t shift = variants % 61;
                std::copy(templateIn.begin() + shift, templateIn.begin() + shift + 0xc50, input.begin());
                std::copy(templateOut.begin() + shift, templateOut.begin() + shift + 0xc50, output.begin());
                outputProof = output;
                Call call{in, out, sin, sout, flags, (pointers & 1) ? input.data() : nullptr,
                          (pointers & 2) ? output.data() : nullptr};
                Call callProof = call;
                callProof.output = (pointers & 2) ? outputProof.data() : nullptr;
                uint8_t prefix[kInputPrefix] = {}, prefixProof[kInputPrefix] = {};
                const CallResult a = recordAndReply(path, selector, call, prefix);
                const proof::CallResult b = proof::recordAndReply(path, selector, callProof, prefixProof);
                CHECK(a.status == b.status && a.captured == b.captured && a.matched == b.matched);
                CHECK(std::memcmp(prefix, prefixProof, sizeof prefix) == 0);
                CHECK(output == outputProof);
                ++variants;
            }
        }
    }
    // The null-prefix path on every matched row, from the same pre-state.
    for (const Path path : {Path::Regular, Path::Direct}) {
        const auto &table = path == Path::Direct ? proof::kDirectMethods : proof::kRegularMethods;
        for (uint32_t selector = 0; selector < 11; ++selector) {
            const Method &m = table[selector];
            std::vector<uint8_t> input(0xc50, 0x3c), a(0xc50, 0xee), b(0xc50, 0xee);
            const uint32_t flags = path == Path::Direct && selector == 2 ? proof::kAsync : 0;
            Call call{m.structureIn, m.structureOut, m.scalarIn, m.maxScalarOut, flags, input.data(), a.data()};
            Call callProof = call;
            callProof.output = b.data();
            uint8_t prefixProof[kInputPrefix] = {};
            const CallResult x = recordAndReply(path, selector, call, nullptr);
            const proof::CallResult y = proof::recordAndReply(path, selector, callProof, prefixProof);
            CHECK(x.status == y.status && x.matched == y.matched && x.captured == 0 && a == b);
        }
    }
    CHECK(rows == 22);
    std::printf("no-helper identity: 22 rows, %u variants\n", variants);
}

// What a client of the kext gets (H11ANEInUserClient::externalMethod's branch): the recorded reply while the core does
// not forward, else the helper's. In the call the helper does what `serve` says.
struct ClientReply {
    bool forwarded;
    uint32_t status;
    std::vector<uint8_t> out;
    uint64_t waitedUs;
    bool operator==(const ClientReply &o) const { return status == o.status && out == o.out && waitedUs == o.waitedUs; }
};
enum class Serve { Reply, Silent, Dies };
constexpr uint32_t kServed = 0xe00002bcu;   // the helper's own status: no reply of the kext

static ClientReply clientCall(Harness &h, uint32_t selector, bool async, Serve serve = Serve::Reply,
                              const std::vector<uint8_t> *events = nullptr)
{
    const Method &m = kDirectMethods[selector];
    std::vector<uint8_t> in(m.structureIn, 0);
    const uint64_t forwarded = h.stat(kPianoAneStat_calls_forwarded);
    if (!h.core->forwarding()) {
        ClientReply r{false, 0, std::vector<uint8_t>(m.structureOut, 0xee), 0};
        const Call call{m.structureIn, m.structureOut, m.scalarIn, 0, async ? uint32_t(kAsync) : 0u, in.data(), r.out.data()};
        const CallResult result = recordAndReply(Path::Direct, selector, call, nullptr);
        h.core->countDirectReply(!h.core->forwarding(), result.matched, result.status, selector, Path::Direct);
        r.status = result.status;
        if (r.status) r.out.clear();   // IPC returns no output with an error
        CHECK(h.stat(kPianoAneStat_calls_forwarded) == forwarded);
        return r;
    }
    auto c = h.call(Path::Direct, selector, in, m.structureOut, 0, async, 1, false, events, events ? 0 : 1);
    if (!c.queued) {
        h.refusedSubmission(c);
        return {false, c.refusal.status, {}, 0};
    }
    CHECK(h.stat(kPianoAneStat_calls_forwarded) == forwarded + 1);
    if (c.answered) return {true, kReturnSuccess, {}, 0};
    PianoAneRequestHeader hdr{};
    const uint64_t start = h.now;
    CHECK(h.takeNext(hdr) && hdr.requestId == c.id);
    if (serve == Serve::Reply) CHECK(h.complete(hdr.requestId, kServed) == kReturnSuccess);
    else if (serve == Serve::Dies) h.detach();
    else h.now += kDefaultDeadlineUs + 1;
    CHECK(h.callerDone(c));
    ClientReply r{true, 0, {}, h.now - start};
    r.status = h.finish(c, &r.out).status;
    if (r.status) r.out.clear();
    return r;
}

// Client calls go to a helper only while it is ready. The six cases in which an attached helper that is not ready used
// to change a client's answer (DESIGN-helper-installed-job-1225): three requests with shared events, which the kext
// serves before the helper sees them, and an open while the helper is silent, dies, or its table is full.
static void testForwardOnlyWhenReady()
{
    resetEvents();
    newEvent(0x901);
    const auto good = eventList({}, {{0x901, kSignalAtEnd, 1}}), noPort = eventList({}, {{0x9ff, kSignalAtEnd, 1}}),
               tooMany = eventList({}, {}, kMaxEvents + 1, 0);
    struct Case {
        uint32_t selector;
        bool async;
        Serve serve;
        const std::vector<uint8_t> *events;
        bool full;
    };
    const Case cases[] = {{2, true, Serve::Reply, &good, false},   {2, true, Serve::Reply, &noPort, false},
                          {2, true, Serve::Reply, &tooMany, false}, {0, false, Serve::Silent, nullptr, false},
                          {0, false, Serve::Dies, nullptr, false},  {0, false, Serve::Reply, nullptr, true}};
    for (const Case &k : cases) {
        Harness none, h;
        const ClientReply today = clientCall(none, k.selector, k.async, k.serve, k.events);
        CHECK(!today.forwarded && today.status == (k.selector ? kReturnUnsupported : kReturnSuccess));
        CHECK(today.out.size() == (k.selector ? 0u : kOpenBytes));
        h.attach();
        h.open(1, 0x1000, 0x2000);
        const auto fill = [&] {
            std::vector<Harness::Call> held;
            for (unsigned i = 0; i < kMaxInFlight; ++i) held.push_back(h.call(Path::Regular, 6, blob(0x10), 0, 0, false));
            return held;
        };
        const auto empty = [&](std::vector<Harness::Call> &held) {
            for (auto &c : held) CHECK(h.callerDone(c, true) && h.finish(c).status == kReturnAborted);
        };
        // Attached, not ready: today's answer at once, nothing forwarded, no event touched, counted as without a helper.
        CHECK(!h.core->forwarding());
        std::vector<Harness::Call> held;
        if (k.full) held = fill();
        const uint64_t forwarded = h.stat(kPianoAneStat_calls_forwarded), noHelper = h.stat(kPianoAneStat_calls_no_helper);
        CHECK(clientCall(h, k.selector, k.async, k.serve, k.events) == today);
        CHECK(h.stat(kPianoAneStat_calls_forwarded) == forwarded && h.stat(kPianoAneStat_events_requests) == 0);
        CHECK(h.stat(kPianoAneStat_calls_no_helper) == noHelper + 1 && h.stat(kPianoAneStat_refused_bad_events) == 0);
        // The known positive: ready, the same call reaches the transport and its answer is another one.
        h.core->setReady(true, 0xd0);
        CHECK(h.core->forwarding());
        CHECK(!(clientCall(h, k.selector, k.async, k.serve, k.events) == today));
        if (k.full) empty(held);
        if (h.core->helperAttached()) h.detach();
        CHECK(!h.core->forwarding());
        CHECK(clientCall(h, k.selector, k.async, k.serve, k.events) == today);
    }

    // Ready, not ready, ready; a call in flight when the helper says "not ready" still ends with the helper's answer.
    Harness h;
    h.attach();
    const ClientReply today = clientCall(h, 0, false);
    CHECK(!today.forwarded);
    h.core->setReady(true, 0xd0);
    const ClientReply served = clientCall(h, 0, false);
    CHECK(served.forwarded && served.status == kServed);
    auto taken = h.call(Path::Direct, 0, blob(kOpenBytes), kOpenBytes, 0, false);
    auto queued = h.call(Path::Direct, 0, blob(kOpenBytes), kOpenBytes, 0, false);
    PianoAneRequestHeader hdr{};
    CHECK(h.takeNext(hdr) && hdr.requestId == taken.id);
    h.core->setReady(false, 0);
    const ClientReply after = clientCall(h, 0, false);
    CHECK(!after.forwarded && after == today);
    std::vector<uint8_t> out;
    CHECK(h.complete(taken.id, 0, blob(kOpenBytes, 0x5a)) == kReturnSuccess && h.callerDone(taken));
    CHECK(h.finish(taken, &out).status == kReturnSuccess && out == blob(kOpenBytes, 0x5a));
    CHECK(h.takeNext(hdr) && hdr.requestId == queued.id && h.complete(queued.id, kServed) == kReturnSuccess);
    CHECK(h.callerDone(queued) && h.finish(queued).status == kServed);
    h.core->setReady(true, 0xd0);
    CHECK(clientCall(h, 0, false).forwarded);
    h.detach();
    CHECK(clientCall(h, 0, false) == today);
    CHECK(h.core->idle());
    checkEventsBalanced();
    checkBalanced();
}

static void testMethodsShapes()
{
    CHECK(pathForUsage(0) == Path::Regular);
    CHECK(pathForUsage(1) == Path::Direct);
    CHECK(pathForUsage(4) == Path::Direct);
    CHECK(pathForUsage(UINT32_MAX) == Path::Regular);
    // In-place open: the prefix is captured before the reply overwrites the buffer.
    uint8_t inPlace[kOpenBytes];
    uint8_t prefix[kInputPrefix]{};
    std::memset(inPlace, 0xf5, sizeof(inPlace));
    const Call open{kOpenBytes, kOpenBytes, 0, 0, 0, inPlace, inPlace};
    CHECK(recordAndReply(Path::Regular, 0, open, prefix).status == kSuccess);
    CHECK(prefix[0x1c] == 0xf5 && inPlace[0x1c] == 1);
}

// ---------------------------------------------------------------------------------------------------------------
// Open rules (mac-open-types-1222.txt; sandbox class names)

static void testOpenRules()
{
    // The measured unentitled row of each service.
    const uint32_t driver[7] = {kUnsupported, kSuccess, kUnsupported, kUnsupported, kSuccess, kUnsupported, kUnsupported};
    for (uint32_t type = 0; type < 7; ++type) {
        const OpenDecision d = openDecision(Service::Driver, type, false);
        CHECK(d.status == driver[type]);
        if (d.status == kSuccess) CHECK(d.clientClass == ClientClass::LoadBalancerDirect);
        CHECK(openDecision(Service::In, type, false).status == kUnsupported);
    }
    // Entitled: the proof kext's mapping; ANEDriver declines 6 (reference switch).
    for (uint32_t type = 0; type < 8; ++type) {
        const OpenDecision d = openDecision(Service::Driver, type, true);
        const OpenDecision e = openDecision(Service::In, type, true);
        const bool direct = type == 1 || type == 4;
        CHECK(d.status == (type == 6 ? kInternalError : kSuccess));
        CHECK(e.status == kSuccess);
        if (type != 6) CHECK(d.clientClass == (direct ? ClientClass::LoadBalancerDirect : ClientClass::Regular));
        CHECK(e.clientClass == (direct ? ClientClass::Direct : ClientClass::Regular));
    }
    CHECK(openDecision(Service::Driver, UINT32_MAX, false).status == kUnsupported);
}

// ---------------------------------------------------------------------------------------------------------------
// Property tables

static void testProperties()
{
    using V = std::variant<uint64_t, std::string, bool>;
    // The lane owner's values (ADDENDUM-ane-transport-publish-1222.md): 16 cores, bonded mode the number 0.
    const std::map<std::string, V> expected = {
        {"NumANEs", uint64_t{1}}, {"NumANECores", uint64_t{16}},
        {"ANEHWBoardType", uint64_t{0xd0}}, {"ANEHWBoardSubType", uint64_t{0}},
        {"ANECPUSubType", uint64_t{0}}, {"TypeANEArchitectureTypeStr", std::string("h16")},
        {"IsInternalBuild", false}, {"BondedModeSupported", uint64_t{0}},
        {"ANEVersion", uint64_t{16}}, {"ANEMinorVersion", uint64_t{0}},
    };
    for (const bool ready : {false, true}) {
        std::map<std::string, V> actual;
        const auto put = [&actual](PropertyKeys keys, V value) {
            CHECK(actual.emplace(keys.full, value).second);
            CHECK(actual.emplace(keys.alias, value).second);
            return true;
        };
        CHECK(populateDeviceProperties(
            [&put](PropertyKeys keys, auto value) {
                static_assert(std::is_same_v<decltype(value), uint64_t>);
                return put(keys, value);
            },
            [&put](PropertyKeys keys, auto value) {
                static_assert(std::is_same_v<decltype(value), const char *>);
                return put(keys, std::string(value));
            },
            [&put](PropertyKeys keys, auto value) {
                static_assert(std::is_same_v<decltype(value), bool>);
                return put(keys, value);
            },
            ready, 0x1234, "h99"));
        CHECK(actual.size() == kPropertyCount);
        for (const auto &[key, value] : expected) {
            V expect = value;
            if (ready && key == "ANEHWBoardType") expect = uint64_t{0x1234};
            if (ready && key == "TypeANEArchitectureTypeStr") expect = std::string("h99");
            CHECK(actual.at(key) == expect);
            CHECK(actual.at("ANEDeviceProperty" + key) == expect);
        }
    }
    // Rows: platform-name first, on the root, "t6050" + 27 NUL; then the engine entry; ane-type as given.
    CHECK(kPublishRowCount == 4);
    CHECK(kPublishRows[0].node == Node::Root && std::string(kPublishRows[0].key) == "platform-name");
    CHECK(std::string(kPublishRows[3].key) == "ane-type" && kPublishRows[3].node == Node::AneEntry);
    uint8_t bytes[kPublishMaxBytes];
    rowBytes(kPublishRows[0], 0, bytes);
    uint8_t t6050[32] = {'t', '6', '0', '5', '0'};
    CHECK(kPublishRows[0].size == 32 && std::memcmp(bytes, t6050, 32) == 0);
    for (const uint32_t type : {0xd0u, 0x220u, 0u, 0xffffffffu}) {
        rowBytes(kPublishRows[3], type, bytes);
        CHECK(load32(bytes) == type);     // any value, as given
    }
    rowBytes(kPublishRows[1], 0, bytes);
    CHECK(std::memcmp(bytes, "ane0", 5) == 0 && kPublishRows[1].size == 5);
    rowBytes(kPublishRows[2], 0, bytes);
    CHECK(std::memcmp(bytes, "ane", 4) == 0 && kPublishRows[2].size == 4);
    for (const PublishRow &row : kPublishRows) CHECK(row.policy == Policy::WithHelper && row.type == PropType::Data);
    CHECK(rowWanted(Policy::Always, false) && !rowWanted(Policy::Never, true) && rowWanted(Policy::WithHelper, true));
    CHECK(!rowWanted(Policy::WithHelper, false));
}

// A fake IODeviceTree: the root's and /arm-io/ane0's properties, and the order of every visible change.
struct FakeRegistry {
    std::map<std::string, std::vector<uint8_t>> root;
    std::map<std::string, std::vector<uint8_t>> entry;   // /arm-io/ane0 (ours or the device tree's)
    bool dtEntry = false;          // the device tree has /arm-io/ane0
    bool ours = false;             // created by the kext
    bool attached = false;
    std::vector<std::string> visible;   // what a client could observe, in order
    std::vector<std::string> events;
    int failSetAt = -1;            // fail the n-th set
    int sets = 0;
    bool failCreate = false;

    std::map<std::string, std::vector<uint8_t>> &props(Node node) { return node == Node::Root ? root : entry; }
    bool entryVisible() const { return dtEntry || attached; }
    bool present(Node node, const char *key) { return props(node).count(key) != 0; }
    bool hasEntry() const { return dtEntry; }
    bool createEntry()
    {
        if (failCreate) return false;
        CHECK(!ours && !dtEntry);
        ours = true;
        entry.clear();
        return true;
    }
    bool attachEntry()
    {
        CHECK(ours && !attached);
        attached = true;
        for (const PublishRow &row : kPublishRows) {
            if (row.node == Node::AneEntry && entry.count(row.key)) visible.push_back(std::string("+") + row.key);
        }
        return true;
    }
    void detachEntry()
    {
        CHECK(ours);
        if (attached) {
            for (unsigned i = kPublishRowCount; i-- > 0;) {
                if (kPublishRows[i].node == Node::AneEntry && entry.count(kPublishRows[i].key)) {
                    visible.push_back(std::string("-") + kPublishRows[i].key);
                }
            }
        }
        attached = ours = false;
        entry.clear();
    }
    bool set(Node node, const char *key, const uint8_t *bytes, uint32_t size)
    {
        if (sets++ == failSetAt) return false;
        CHECK(!props(node).count(key));    // never overwrite
        props(node)[key] = std::vector<uint8_t>(bytes, bytes + size);
        if (node == Node::Root || entryVisible()) visible.push_back(std::string("+") + key);
        return true;
    }
    void remove(Node node, const char *key)
    {
        CHECK(props(node).count(key));
        props(node).erase(key);
        if (node == Node::Root || entryVisible()) visible.push_back(std::string("-") + key);
    }
    void event(unsigned row, RowEvent e)
    {
        static const char *names[] = {"published", "kept", "removed", "failed"};
        events.push_back(std::string(kPublishRows[row].key) + " " + names[unsigned(e)]);
    }
    // The invariant: whenever ane-type is visible, platform-name is (or was there before the kext).
    bool engineWithoutPlatform() const { return entryVisible() && entry.count("ane-type") && !root.count("platform-name"); }
};

static void testPublishOrder()
{
    // Fresh tree: publish order platform-name, then the entry's rows together; removal in reverse.
    FakeRegistry reg;
    PublishState st{};
    CHECK(applyPublish(st, true, 0xd0, reg));
    CHECK((reg.visible == std::vector<std::string>{"+platform-name", "+name", "+device_type", "+ane-type"}));
    CHECK(st.published == 0xf && st.preexisting == 0 && st.entryOwned && st.entryAttached);
    CHECK(reg.root.at("platform-name").size() == 32 && reg.entry.at("ane-type") == (std::vector<uint8_t>{0xd0, 0, 0, 0}));
    CHECK(reg.events.front() == "platform-name published");
    // Double ready: nothing changes.
    reg.visible.clear();
    reg.events.clear();
    CHECK(applyPublish(st, true, 0xd0, reg));
    CHECK(reg.visible.empty() && reg.events.empty());
    // Unready: the entry first (its rows vanish together, ane-type first), then platform-name.
    CHECK(applyPublish(st, false, 0, reg));
    CHECK((reg.visible == std::vector<std::string>{"-ane-type", "-device_type", "-name", "-platform-name"}));
    CHECK((reg.events == std::vector<std::string>{"ane-type removed", "device_type removed", "name removed",
                                                  "platform-name removed"}));
    CHECK(st.published == 0 && !st.entryOwned && !st.entryAttached && reg.root.empty() && !reg.ours);
    // Double unready: nothing.
    reg.visible.clear();
    CHECK(applyPublish(st, false, 0, reg));
    CHECK(reg.visible.empty());
    // Ready again: a new entry, the helper's new value as given.
    CHECK(applyPublish(st, true, 0x220, reg));
    CHECK(reg.entry.at("ane-type") == (std::vector<uint8_t>{0x20, 0x02, 0, 0}) && reg.visible.size() == 4);
    // Helper death = unready: rows 2 (the entry) then 1.
    reg.visible.clear();
    CHECK(applyPublish(st, false, 0, reg));
    CHECK(reg.visible.front() == "-ane-type" && reg.visible.back() == "-platform-name");

    // platform-name present before the kext: never overwritten, never removed.
    FakeRegistry pre;
    pre.root["platform-name"] = {'x', 'y'};
    PublishState ps{};
    CHECK(applyPublish(ps, true, 0xd0, pre));
    CHECK(pre.root.at("platform-name") == (std::vector<uint8_t>{'x', 'y'}));
    CHECK(ps.preexisting == 1 && ps.published == 0xe);
    CHECK(pre.events.front() == "platform-name kept");
    CHECK((pre.visible == std::vector<std::string>{"+name", "+device_type", "+ane-type"}));
    CHECK(applyPublish(ps, true, 0xd0, pre));   // kept is reported once
    CHECK(std::count(pre.events.begin(), pre.events.end(), "platform-name kept") == 1);
    CHECK(applyPublish(ps, false, 0, pre));
    CHECK(pre.root.at("platform-name") == (std::vector<uint8_t>{'x', 'y'}));
    CHECK((pre.visible == std::vector<std::string>{"+name", "+device_type", "+ane-type", "-ane-type", "-device_type", "-name"}));

    // /arm-io/ane0 from the device tree (not ours): its present keys kept, ane-type set after platform-name and
    // removed before it; the node itself stays.
    FakeRegistry dt;
    dt.dtEntry = true;
    dt.entry["name"] = {'a', 'n', 'e', '0', 0};
    dt.entry["device_type"] = {'a', 'n', 'e', 0};
    PublishState ds{};
    CHECK(applyPublish(ds, true, 0xd0, dt));
    CHECK(!ds.entryOwned && ds.preexisting == 0x6 && ds.published == 0x9);
    CHECK((dt.visible == std::vector<std::string>{"+platform-name", "+ane-type"}));
    CHECK(applyPublish(ds, false, 0, dt));
    CHECK((dt.visible == std::vector<std::string>{"+platform-name", "+ane-type", "-ane-type", "-platform-name"}));
    CHECK(dt.entry.count("name") && dt.entry.count("device_type") && dt.dtEntry);

    // A failure stops the pass: no later row appears without the earlier ones; unready cleans up what was done.
    for (int failAt = 0; failAt < 4; ++failAt) {
        FakeRegistry f;
        f.failSetAt = failAt;
        PublishState fs{};
        CHECK(!applyPublish(fs, true, 0xd0, f));
        CHECK(!f.engineWithoutPlatform());
        CHECK(f.visible.size() == (failAt == 0 ? 0u : 1u));   // only platform-name, or nothing
        CHECK(applyPublish(fs, false, 0, f));
        CHECK(f.root.empty() && !f.ours && fs.published == 0);
    }
    FakeRegistry fc;
    fc.failCreate = true;
    PublishState fcs{};
    CHECK(!applyPublish(fcs, true, 0xd0, fc));
    CHECK((fc.visible == std::vector<std::string>{"+platform-name"}) && !fc.engineWithoutPlatform());
    CHECK(applyPublish(fcs, false, 0, fc) && fc.root.empty());

    // The invariant over random ready / unready sequences with pre-existing platform-name and device-tree entries.
    std::mt19937 random(6050);
    for (int round = 0; round < 200; ++round) {
        FakeRegistry r;
        if (random() % 3 == 0) r.root["platform-name"] = {'z'};
        if (random() % 3 == 0) {
            r.dtEntry = true;
            if (random() % 2) r.entry["ane-type"] = {1, 0, 0, 0};
        }
        const bool platformBefore = r.root.count("platform-name") != 0;
        PublishState rs{};
        for (int step = 0; step < 8; ++step) {
            const bool ready = random() % 2;
            CHECK(applyPublish(rs, ready, uint32_t(random()), r));
            CHECK(!r.engineWithoutPlatform() || (r.dtEntry && !ready));
            if (ready) CHECK(r.root.count("platform-name"));
        }
        CHECK(applyPublish(rs, false, 0, r));
        CHECK(r.root.count("platform-name") == (platformBefore ? 1u : 0u) && !r.ours && rs.published == 0);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Trace ring (version 2)

static void testWrap()
{
    TraceRing ring;
    auto snapshot = std::make_unique<TraceSnapshot>();
    CHECK(ring.snapshot(*snapshot));
    CHECK(snapshot->version == 2 && snapshot->recordSize == 376 && snapshot->capacity == kTraceCapacity);
    CHECK(snapshot->count == 0 && snapshot->dropped == 0);
    for (unsigned i = 0; i < kTraceCapacity * 3 + 7; ++i) {
        TraceRecord record{};
        record.selector = i;
        record.requestId = i + 1000;
        ring.record(record);
    }
    CHECK(ring.snapshot(*snapshot));
    CHECK(snapshot->count == kTraceCapacity);
    CHECK(snapshot->published == kTraceCapacity * 3 + 7);
    CHECK(snapshot->dropped == kTraceCapacity * 2 + 7 && snapshot->busyDrops == 0);
    for (unsigned i = 0; i < snapshot->count; ++i) {
        CHECK(snapshot->records[i].sequence == snapshot->dropped + i + 1);
        CHECK(snapshot->records[i].selector == snapshot->dropped + i);
        CHECK(snapshot->records[i].requestId == snapshot->dropped + i + 1000);
    }
}

static bool coherent(const TraceSnapshot &snapshot)
{
    if (snapshot.count > kTraceCapacity || snapshot.count > snapshot.published) return false;
    if (snapshot.dropped != snapshot.published - snapshot.count + snapshot.busyDrops) return false;
    for (unsigned i = 0; i < snapshot.count; ++i) {
        const TraceRecord &row = snapshot.records[i];
        if (row.sequence != snapshot.published - snapshot.count + i + 1) return false;
        if (row.pid != -int32_t(row.selector) || row.structureIn != row.selector * 3u) return false;
        if (row.clientId != row.selector + 5u) return false;
        for (uint8_t byte : row.prefix) {
            if (byte != uint8_t(row.selector)) return false;
        }
    }
    return true;
}

static void testConcurrentTrace()
{
    constexpr unsigned workers = 8;
    constexpr unsigned iterations = 8000;
    auto ring = std::make_unique<TraceRing>();
    std::atomic<unsigned> ready{0};
    std::atomic<bool> start{false};
    std::vector<std::thread> threads;
    for (unsigned id = 0; id < workers; ++id) {
        threads.emplace_back([&, id] {
            ++ready;
            while (!start.load()) std::this_thread::yield();
            for (unsigned i = 0; i < iterations; ++i) {
                TraceRecord row{};
                row.selector = id * iterations + i;
                row.pid = -int32_t(row.selector);
                row.structureIn = row.selector * 3u;
                row.clientId = row.selector + 5u;
                std::memset(row.prefix, uint8_t(row.selector), sizeof(row.prefix));
                ring->record(row);
            }
        });
    }
    auto snapshot = std::make_unique<TraceSnapshot>();
    while (ready.load() != workers) std::this_thread::yield();
    start.store(true);
    bool validSnapshots = true;
    for (unsigned i = 0; i < 1024; ++i) {
        if (ring->snapshot(*snapshot)) validSnapshots &= coherent(*snapshot);
        std::this_thread::yield();
    }
    for (auto &thread : threads) thread.join();
    CHECK(validSnapshots);
    CHECK(ring->snapshot(*snapshot));
    CHECK(coherent(*snapshot));
    CHECK(snapshot->published + snapshot->busyDrops == workers * iterations);
    CHECK(snapshot->count + snapshot->dropped == workers * iterations);
}

// ---------------------------------------------------------------------------------------------------------------
// Shared events (the request's list at +0xc30): the kext loads it in the call, holds the request until its waits are
// reached (no time bound), answers a no-wait call at once and announces it to the helper, signals types 2 and 3 when
// the helper takes the request and type 0 once, right before the outcome reaches the client. An answered call ends
// with exactly one message: the helper's, or the failure message the helper set at the announcement.

constexpr uint32_t kFailure = 0xe00002c9u;   // the helper's failure message's result (kIOReturnInternalError)

static void startOrder()
{
    std::lock_guard<std::mutex> hold(ledger.lock);
    ledger.order.clear();
    ledger.recordOrder = true;
}

static std::vector<std::string> stopOrder()
{
    std::lock_guard<std::mutex> hold(ledger.lock);
    ledger.recordOrder = false;
    return ledger.order;
}

// The helper's answer to an announcement: the failure message (its words: the event word 0, the request, state 0) as
// the call's abort completion, to the target the client's open named.
static uint32_t setFailure(Harness &h, uint64_t id)
{
    const uint64_t words[3] = {0, id, 0};
    return h.core->setAbortCompletion(h.generation, id, kFailure, true, kCallback, kRefcon, words, 3);
}

// The next client call for the helper: notices skipped; an answered call's announcement answered as the helper does
// (setFailure), or left (setAbort false: the helper died before it could).
static bool takeCall(Harness &h, PianoAneRequestHeader &hdr, bool setAbort = true)
{
    while (h.takeNext(hdr)) {
        if (hdr.kind != kPianoAneKindCall) continue;
        if (!(hdr.flags & kPianoAneRequestAnnounce)) return true;
        CHECK(hdr.flags & kPianoAneRequestAnswered);
        if (setAbort) CHECK(setFailure(h, hdr.requestId) == 0);
    }
    return false;
}

// The next n client records are announcements (none of them a call; notices skipped); each answered as the helper
// does.
static void takeAnnouncements(Harness &h, unsigned n, bool setAbort = true)
{
    PianoAneRequestHeader hdr{};
    for (unsigned i = 0; i < n; ++i) {
        do CHECK(h.takeNext(hdr));
        while (hdr.kind != kPianoAneKindCall);
        CHECK(hdr.flags & kPianoAneRequestAnnounce);
        if (setAbort) CHECK(setFailure(h, hdr.requestId) == 0);
    }
}

// The helper's reply to an answered call: Complete with no outputs, then the final message.
static void answer(Harness &h, uint64_t id, uint32_t result = 0)
{
    CHECK(h.complete(id, 0) == 0);
    CHECK(h.notify(id, result, true, {}, kCallback, kRefcon) == 0);
}

// The one message an answered call's client got, with this result; its reference released once.
static bool oneMessage(uint64_t port, uint32_t result)
{
    return ledger.sends[port].size() == 1 && ledger.sends[port][0].result == result && ledger.kextReleases[port] == 1;
}

// No message, the reference released once (a closed client's call, or a lost one).
static bool noMessage(uint64_t port)
{
    return ledger.sends[port].empty() && ledger.kextReleases[port] == 1;
}

static std::vector<uint64_t> sorted(std::vector<uint64_t> v)
{
    std::sort(v.begin(), v.end());
    return v;
}

// The list's bounds: 64 of each load; 65 or a forged count is refused before any port is resolved; a port that does
// not name an event of the client's own task (forged entries, another task's name) refuses the call with every
// retain released; two empty lists are no list.
static void testEventsLoad()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    FakeEvent *a = newEvent(0x101), *b = newEvent(0x102);
    newEvent(0x201, 0, &otherClient);
    const std::vector<EventItem> waits(kMaxEvents, EventItem{0x101, 0, 0});
    const std::vector<EventItem> signals(kMaxEvents, EventItem{0x102, kSignalAtEnd, 1});
    auto c = h.eventCall(eventList(waits, signals));
    CHECK(c.queued && c.answered && !c.request);
    CHECK(world.resolves == 2 * long(kMaxEvents) && world.registrations == 0);   // every wait reached already
    PianoAneRequestHeader hdr{};
    CHECK(takeCall(h, hdr) && hdr.requestId == c.id && (hdr.flags & kPianoAneRequestAnswered));
    answer(h, c.id);
    CHECK(signalsOf(b) == std::vector<uint64_t>(kMaxEvents, 1) && signalsOf(a).empty());
    CHECK(h.stat(kPianoAneStat_events_signalled) == kMaxEvents && h.stat(kPianoAneStat_events_waits) == kMaxEvents);

    const long resolves = world.resolves;
    const std::vector<std::vector<uint8_t>> bounds = {
        eventList({}, {}, kMaxEvents + 1), eventList({}, {}, 0, kMaxEvents + 1),
        eventList({}, {}, 0xffffffffu), eventList({}, {}, 0, 0x80000000u),
    };
    for (const auto &list : bounds) {
        auto r = h.eventCall(list);
        CHECK(!r.queued && r.refusal.status == kReturnBadArgument && r.refusal.reason == kPianoAneReason_bad_events);
        h.refusedSubmission(r);
    }
    CHECK(world.resolves == resolves && h.stat(kPianoAneStat_refused_bad_events) == bounds.size());

    // A count larger than the entries written (the next one names port 0), another task's port name, an unknown
    // signal port: kReturnNotFound, and what was resolved is released.
    const std::vector<std::vector<uint8_t>> ports = {
        eventList({{0x101, 0, 0}, {0x101, 0, 0}}, {{0x102, kSignalAtEnd, 1}}, 3),
        eventList({{0x101, 0, 0}, {0x201, 0, 0}}, {}),
        eventList({{0x101, 0, 0}}, {{0x102, kSignalAtEnd, 1}, {0x999, kSignalAtEnd, 1}}),
    };
    for (const auto &list : ports) {
        auto r = h.eventCall(list);
        CHECK(!r.queued && r.refusal.status == kReturnNotFound && r.refusal.reason == kPianoAneReason_bad_events);
        h.refusedSubmission(r);
    }
    CHECK(world.resolves > resolves && world.resolves == world.releases);
    CHECK(h.stat(kPianoAneStat_refused_bad_events) == bounds.size() + ports.size());
    // The same port name in the other task resolves there only.
    {
        auto r = h.eventCall(eventList({{0x201, 0, 0}}, {}), 0, 1, false, &otherClient);
        CHECK(r.queued && r.answered && takeCall(h, hdr) && hdr.requestId == r.id);
        answer(h, r.id);
    }

    // Two empty lists: a plain call (not held, not answered; the helper's reply goes to the caller).
    auto none = h.eventCall(eventList({}, {}));
    CHECK(none.queued && !none.answered && none.request);
    CHECK(takeCall(h, hdr) && !(hdr.flags & kPianoAneRequestAnswered));
    CHECK(h.complete(hdr.requestId, 0, blob(0x40), 0, 0, kPianoAneAsyncFinal) == 0);
    CHECK(h.callerDone(none) && h.finish(none).status == 0);
    CHECK(h.stat(kPianoAneStat_events_requests) == 2 && h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// Exercise the production pointer lookup separately from IOKit shape matching. An unrelated method,
// absent field or null pointer causes no read. A copy error never attempts port resolution.
static void testEventPointer()
{
    resetEvents();
    auto in = blob(0xc50);
    auto check = [&](Path path, uint32_t selector, uint32_t size, uint64_t address, bool copied) {
        put64(in.data() + kRequestEvents, address);
        Submission s{};
        s.path = path;
        s.selector = selector;
        s.structIn = in.data();
        s.structInSize = size;
        s.client = &otherClient;
        Request *r = TestCore::prepare(s);
        CHECK(r);
        put64(in.data() + kRequestEvents, 0);    // use the snapshot even if the original changes
        unsigned reads = 0;
        const uint32_t rc = TestCore::loadEvents(r, [&](void *task, uint64_t at, uint64_t bytes, uint8_t *) {
            ++reads;
            CHECK(task == &otherClient && at == kListAddress && bytes == 0x1808);
            return kReturnNotFound;
        });
        CHECK(reads == unsigned(copied) && rc == (copied ? kReturnNotFound : kReturnSuccess));
        CHECK(!r->events && !r->answer && world.resolves == 0);
        TestCore::discard(r);
    };
    check(Path::Regular, 2, 0xc50, kListAddress, false);
    check(Path::Direct, 4, 0xc50, kListAddress, false);
    check(Path::Direct, 2, 0xc37, kListAddress, false);
    check(Path::Direct, 2, 0xc50, 0, false);
    check(Path::Direct, 2, 0xc50, kListAddress, true);
    checkBalanced();
}

// Same virtual address and same port names in two tasks. Each call snapshots its own list, resolves only
// in its opener, and can only complete to that client's target. A stale notification from the first task
// must not release the second task even when it reports a higher value.
static void testEventOwners()
{
    resetEvents();
    Harness h;
    h.attach();
    h.core->setReady(true, 0xd0);
    h.open(1, kCallback, kRefcon);
    h.open(2, kCallback + 8, kRefcon + 8);
    FakeEvent *a = newEvent(0x211), *aDone = newEvent(0x212);
    FakeEvent *b = newEvent(0x211, 0, &otherClient), *bDone = newEvent(0x212, 0, &otherClient);
    newEvent(0x213, 12, &otherClient);    // already above its requested value
    auto first = h.eventCall(eventList({{0x211, 0, 10}}, {{0x212, kSignalAtEnd, 11}}));
    auto list = eventList({{0x211, 0, 3}, {0x213, 0, 9}}, {{0x212, kSignalAtEnd, 7}});
    put64(list.data() + kEventsSignals + 0x20, UINT64_MAX);  // optional signal metadata
    auto second = h.eventCall(list, 0, 2, false, &otherClient);
    std::fill(list.begin(), list.end(), 0);   // the caller may reuse the list immediately
    CHECK(first.answered && second.answered && world.registrations == 2);
    PianoAneRequestHeader hdr{};
    takeAnnouncements(h, 1);
    CHECK(h.takeNext(hdr) && hdr.requestId == second.id && (hdr.flags & kPianoAneRequestAnnounce));
    CHECK(setFailure(h, second.id) == kReturnNotPermitted);
    CHECK(h.core->setAbortCompletion(h.generation, second.id, kFailure, true, kCallback + 8, kRefcon + 8,
                                     nullptr, 0) == 0);
    CHECK(!h.takeNext(hdr));
    h.clientClosed(1);
    CHECK(noMessage(first.port));
    setValue(a, 10);
    CHECK(h.fire() == 1 && h.stat(kPianoAneStat_events_callbacks_stale) == 1);
    Garbage g;
    h.core->eventReached(second.id, a, 10, h.now, g);  // right id, wrong object
    h.drain(g);
    CHECK(!takeCall(h, hdr) && h.stat(kPianoAneStat_events_waiting) == 1);
    setValue(b, 3);
    CHECK(h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == second.id && hdr.clientId == 2);
    uint64_t token = 0;
    CHECK(h.mapSurface(second.id, 0x212, &token) == kReturnNotPermitted); // list entries grant no access
    CHECK(h.complete(second.id, 0) == 0);
    CHECK(h.notify(second.id, 0, true, {}, kCallback, kRefcon) == kReturnNotPermitted);
    CHECK(signalsOf(bDone).empty() && ledger.sends[second.port].empty());
    CHECK(h.notify(second.id, 0, true, {}, kCallback + 8, kRefcon + 8) == 0);
    CHECK(signalsOf(aDone).empty() && signalsOf(bDone) == std::vector<uint64_t>{7});
    CHECK(oneMessage(second.port, 0) && ledger.sends[second.port][0].ref[1] == kCallback + 8);
    CHECK(h.core->idle() && h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// Signals only: the no-wait call is answered at once; types 2 and 3 go when the helper takes it, type 0 once before
// the final message (after progress messages), types 1, 4, 5 and others never. After the answer every outcome goes
// by one message: an error Complete ends it with the failure message (the last one the helper set), outputs or a
// final reply are refused and end it the same way; type 0 goes right before. With no failure message set, an error
// ends it with nothing at all (no message, no type 0; events_lost). A wait-mode or synchronous call with events is
// served for its caller.
static void testEventsSignals()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    FakeEvent *end = newEvent(0x301), *never = newEvent(0x302), *send = newEvent(0x303), *start = newEvent(0x304);
    auto list = eventList({}, {{0x301, kSignalAtEnd, 5}, {0x302, 1, 6}, {0x303, kSignalAtSend, 7},
                               {0x304, kSignalAtStart, 8}, {0x302, 4, 9}, {0x302, 5, 10}, {0x302, 9, 11}});
    startOrder();
    auto c = h.eventCall(list);
    CHECK(c.queued && c.answered && ledger.sends[c.port].empty() && signalsOf(send).empty());
    CHECK(h.stat(kPianoAneStat_events_answered) == 1 && h.stat(kPianoAneStat_events_requests) == 1);
    PianoAneRequestHeader hdr{};
    CHECK(takeCall(h, hdr) && (hdr.flags & kPianoAneRequestAsync) && (hdr.flags & kPianoAneRequestAnswered));
    CHECK(!(hdr.flags & kPianoAneRequestAnnounce) && h.stat(kPianoAneStat_events_announced) == 1);
    CHECK(signalsOf(send) == std::vector<uint64_t>{7} && signalsOf(start) == std::vector<uint64_t>{8});
    CHECK(signalsOf(end).empty());
    CHECK(h.complete(hdr.requestId, 0) == 0 && signalsOf(end).empty());
    CHECK(h.notify(hdr.requestId, 0, false, {1}, kCallback, kRefcon) == 0 && signalsOf(end).empty());
    CHECK(h.notify(hdr.requestId, 0, true, {2}, kCallback, kRefcon) == 0);
    CHECK(signalsOf(end) == std::vector<uint64_t>{5} && signalsOf(never).empty());
    CHECK((stopOrder() == std::vector<std::string>{"signal", "signal", "send", "signal", "send", "release"}));
    CHECK(ledger.sends[c.port].size() == 2 && ledger.kextReleases[c.port] == 1);
    CHECK(h.stat(kPianoAneStat_events_signalled) == 3);

    // An error after the answer; the helper set the failure message again while dequeued (the last one counts): type
    // 0, then that message.
    auto e = h.eventCall(eventList({}, {{0x301, kSignalAtEnd, 6}}));
    CHECK(e.answered && takeCall(h, hdr) && (hdr.flags & kPianoAneRequestAnswered));
    CHECK(h.core->setAbortCompletion(h.generation, hdr.requestId, 0x77, true, kCallback, kRefcon, nullptr, 0) == 0);
    startOrder();
    CHECK(h.complete(hdr.requestId, kReturnUnsupported) == 0);
    CHECK((stopOrder() == std::vector<std::string>{"signal", "send", "release"}));
    CHECK(signalsOf(end).back() == 6 && oneMessage(e.port, 0x77));
    CHECK(h.stat(kPianoAneStat_async_dropped) == 1);
    // No failure message set (its announcement went unanswered): nothing reaches the client, so nothing is
    // signalled either; the reference is released and the loss counted.
    auto f = h.eventCall(eventList({}, {{0x301, kSignalAtEnd, 7}}));
    CHECK(f.answered && takeCall(h, hdr, false));
    CHECK(h.complete(hdr.requestId, kReturnUnsupported) == 0);
    CHECK(signalsOf(end).back() == 6 && noMessage(f.port) && h.stat(kPianoAneStat_events_lost) == 1);
    // Outputs, or a final reply (no message would ever come): refused, and it ends with the failure message.
    for (const bool final : {false, true}) {
        const uint64_t mark = final ? 9 : 8;
        auto o = h.eventCall(eventList({}, {{0x301, kSignalAtEnd, mark}}));
        CHECK(o.answered && takeCall(h, hdr));
        startOrder();
        CHECK(h.complete(hdr.requestId, 0, final ? std::vector<uint8_t>{} : blob(0x40), 0, 0,
                         final ? kPianoAneAsyncFinal : 0) == kReturnBadArgument);
        CHECK((stopOrder() == std::vector<std::string>{"signal", "send", "release"}));
        CHECK(signalsOf(end).back() == mark && oneMessage(o.port, kFailure));
        CHECK(h.complete(hdr.requestId, 0) == kReturnNotFound);
    }
    CHECK(h.stat(kPianoAneStat_async_dropped) == 2 && h.stat(kPianoAneStat_events_lost) == 1);

    // A wait-mode call (scalar 0 not 0) with events: not answered, not announced; its caller gets the helper's
    // outputs; type 0 goes before the final message.
    auto w = h.eventCall(eventList({}, {{0x301, kSignalAtEnd, 10}, {0x303, kSignalAtSend, 11}}), 7);
    CHECK(w.queued && !w.answered && w.request && !h.callerDone(w));
    CHECK(h.takeNext(hdr) && hdr.requestId == w.id && !(hdr.flags & (kPianoAneRequestAnswered | kPianoAneRequestAnnounce)));
    CHECK(signalsOf(send).back() == 11);
    CHECK(h.complete(hdr.requestId, 0, blob(0x40, 3)) == 0 && h.callerDone(w));
    std::vector<uint8_t> out;
    Outcome o = h.finish(w, &out);
    CHECK(o.status == 0 && o.asyncAdopted && out == blob(0x40, 3) && signalsOf(end).back() == 9);
    CHECK(h.notify(hdr.requestId, 0, true, {}, kCallback, kRefcon) == 0 && signalsOf(end).back() == 10);
    // A synchronous selector 2 with events: type 0 goes before the call returns, not before the caller has the result.
    auto syncList = eventList({}, {{0x301, kSignalAtEnd, 12}});
    auto sync = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, false, 1, false, &syncList, 0);
    CHECK(sync.queued && !sync.answered && takeCall(h, hdr) && !(hdr.flags & kPianoAneRequestAsync));
    CHECK(h.complete(hdr.requestId, 0, blob(0x40)) == 0 && signalsOf(end).back() == 10);
    CHECK(h.callerDone(sync) && h.finish(sync).status == 0 && signalsOf(end).back() == 12);
    CHECK(signalsOf(never).empty());
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// The announcement: an answered call is shown to the helper once, header and inline bytes with Announce, before any
// queued call (an older plain one too) and before the call itself; its state does not change. The failure message is
// accepted from then on in every live state of an answered call (held, queued, dequeued, async pending) under the
// target rule, and only for answered calls while held or queued. Exactly one message: the helper's success, the
// helper's refusal after the take (its own message), an error Complete (the failure message); never a second one.
static void testEventsAnnounce()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    FakeEvent *w = newEvent(0x501), *s = newEvent(0x502);
    PianoAneRequestHeader hdr{};
    std::vector<uint8_t> in;
    auto plain = h.call(Path::Direct, 2, blob(0xc50, 0x33), 0x40, 0, true, 1, false, nullptr, 0);
    auto input = blob(0xc50, 0x44);
    put64(input.data() + kRequestEvents, kListAddress);
    auto list = eventList({}, {{0x502, kSignalAtEnd, 1}, {0x502, kSignalAtSend, 101}});
    auto a = h.call(Path::Direct, 2, input, 0x40, 0, true, 1, false, &list, 0);
    CHECK(plain.queued && a.answered && a.id > plain.id);
    CHECK(h.takeNext(hdr, &in) && hdr.requestId == a.id && in == input && hdr.inlineBytes == 0xc50);
    CHECK(hdr.flags == (kPianoAneRequestAsync | kPianoAneRequestAnswered | kPianoAneRequestAnnounce));
    CHECK(hdr.remainingMs == 0 && signalsOf(s).empty() && h.stat(kPianoAneStat_events_announced) == 1);
    CHECK(h.stat(kPianoAneStat_in_flight) == 2);   // still queued: the announcement changed nothing
    // Too small a buffer: it waits, in order.
    {
        auto c2 = h.eventCall(eventList({}, {}), 0);   // no list: a plain call
        bool noSpace = false;
        Request *pinned = nullptr;
        auto d = h.eventCall(eventList({}, {{0x502, kSignalAtEnd, 2}}));
        CHECK(!h.core->takeNext(h.generation, h.now, hdr, &pinned, sizeof hdr + 0x10, &noSpace) && noSpace && !pinned);
        CHECK(h.takeNext(hdr) && hdr.requestId == d.id && (hdr.flags & kPianoAneRequestAnnounce));
        CHECK(setFailure(h, d.id) == 0);
        CHECK(h.takeNext(hdr) && hdr.requestId == plain.id && !(hdr.flags & kPianoAneRequestAnswered));
        CHECK(h.complete(plain.id, 0, blob(0x40), 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.callerDone(plain) && h.finish(plain).status == 0);
        CHECK(h.takeNext(hdr) && hdr.requestId == a.id && !(hdr.flags & kPianoAneRequestAnnounce));
        CHECK(signalsOf(s) == std::vector<uint64_t>{101});
        // (b) the helper's success: exactly one message, the failure message never.
        CHECK(setFailure(h, a.id) == 0);   // dequeued: accepted (unused)
        answer(h, a.id);
        CHECK(oneMessage(a.port, 0) && signalsOf(s).back() == 1);
        CHECK(h.takeNext(hdr) && hdr.requestId == c2.id);
        CHECK(h.complete(c2.id, 0, blob(0x40), 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.callerDone(c2) && h.finish(c2).status == 0);
        // (b) a refusal after the take (the helper's own message with its error): exactly one.
        CHECK(h.takeNext(hdr) && hdr.requestId == d.id && !(hdr.flags & kPianoAneRequestAnnounce));
        answer(h, d.id, kReturnBadArgument);
        CHECK(oneMessage(d.port, kReturnBadArgument) && signalsOf(s).back() == 2);
    }
    // (b) an error Complete: exactly one, the failure message, after type 0.
    auto e = h.eventCall(eventList({}, {{0x502, kSignalAtEnd, 3}}));
    CHECK(takeCall(h, hdr) && hdr.requestId == e.id);
    startOrder();
    CHECK(h.complete(e.id, kFailure) == 0);
    CHECK((stopOrder() == std::vector<std::string>{"signal", "send", "release"}) && oneMessage(e.port, kFailure));
    CHECK(ledger.sends[e.port][0].args == (std::vector<uint64_t>{0, e.id, 0}) && signalsOf(s).back() == 3);
    CHECK(ledger.sends[e.port][0].ref[1] == kCallback && ledger.sends[e.port][0].ref[2] == kRefcon);

    // The failure message in each state of an answered call; refused for a waiting caller's held or queued request
    // (its caller hears in the call), and the target rule applies.
    auto held = h.eventCall(eventList({{0x501, 0, 1}}, {{0x502, kSignalAtEnd, 4}}));
    auto waiting = h.eventCall(eventList({{0x501, 0, 1}}, {}), 7);
    auto waitingQueued = h.eventCall(eventList({}, {}), 7);
    CHECK(held.answered && !waiting.answered && waitingQueued.request);
    CHECK(h.core->setAbortCompletion(h.generation, held.id, kFailure, true, kCallback + 8, kRefcon, nullptr, 0) ==
          kReturnNotPermitted);
    CHECK(setFailure(h, held.id) == 0);   // before its announcement was taken: accepted all the same
    CHECK(setFailure(h, waiting.id) == kReturnNotFound && setFailure(h, waitingQueued.id) == kReturnNotFound);
    CHECK(h.takeNext(hdr) && hdr.requestId == held.id && (hdr.flags & kPianoAneRequestAnnounce));
    setValue(w, 1);
    CHECK(h.fire() == 2);   // held and waiting are queued
    CHECK(h.callerDone(waiting) == false);
    CHECK(setFailure(h, held.id) == 0);   // queued
    CHECK(h.takeNext(hdr) && hdr.requestId == held.id && setFailure(h, held.id) == 0);   // dequeued
    CHECK(h.complete(held.id, 0) == 0 && setFailure(h, held.id) == 0);                    // async pending
    for (auto *call : {&waiting, &waitingQueued}) {
        CHECK(h.takeNext(hdr) && hdr.requestId == call->id);
        CHECK(h.complete(hdr.requestId, 0, blob(0x40), 0, 0, kPianoAneAsyncFinal) == 0);
        CHECK(h.callerDone(*call) && h.finish(*call).status == 0);
    }
    // Async pending past its bound: the failure message, after type 0; exactly one.
    h.now += kDefaultAsyncUs;
    h.expire();
    CHECK(oneMessage(held.port, kFailure) && signalsOf(s).back() == 4);
    h.detach();
    CHECK(oneMessage(held.port, kFailure) && oneMessage(e.port, kFailure) && oneMessage(a.port, 0));
    CHECK(h.stat(kPianoAneStat_events_lost) == 0);
    checkBalanced();
    checkEventsBalanced();
}

// Waits: a call is held (the helper sees only its announcement) until every wait reached its value; the answer does
// not wait. A value below the wait's changes nothing; a wait reached already needs no notification; a notification
// during the registration holds the request until settleEvents; two waits on one event, two requests on one event, a
// pipeline whose consumer is submitted first.
static void testEventsWaits()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *w = newEvent(0x401), *s = newEvent(0x402);
    auto c = h.eventCall(eventList({{0x401, 0, 5}}, {{0x402, kSignalAtEnd, 1}}));
    CHECK(c.queued && c.answered && world.registrations == 1);
    CHECK(!takeCall(h, hdr) && h.stat(kPianoAneStat_events_waiting) == 1);
    setValue(w, 4);
    CHECK(h.fire() == 0 && !takeCall(h, hdr));
    {
        Garbage g;
        h.core->eventReached(c.id, w, 4, h.now, g);   // a callback below the value
        h.drain(g);
    }
    CHECK(!takeCall(h, hdr) && h.stat(kPianoAneStat_events_callbacks_stale) == 1);
    setValue(w, 5);
    CHECK(h.fire() == 1 && h.stat(kPianoAneStat_events_waiting) == 0 && h.stat(kPianoAneStat_events_waits_reached) == 1);
    CHECK(takeCall(h, hdr) && hdr.requestId == c.id && (hdr.flags & kPianoAneRequestAnswered) && signalsOf(s).empty());
    answer(h, c.id);
    CHECK(signalsOf(s) == std::vector<uint64_t>{1} && oneMessage(c.port, 0));
    CHECK(h.fire() == 0);

    // Reached already: no notification, queued at once.
    auto r = h.eventCall(eventList({{0x401, 0, 3}}, {}));
    CHECK(r.answered && world.registrations == 1 && takeCall(h, hdr) && hdr.requestId == r.id);
    answer(h, r.id);

    // The work loop runs while the caller still registers: reached, but held until settleEvents.
    FakeEvent *early = newEvent(0x403);
    auto d = h.eventCall(eventList({{0x403, 0, 1}}, {}), 0, 1, true);
    CHECK(d.queued && d.request && h.core->registering(d.request));
    CHECK(TestCore::armWaits(d.request, listen) == 0);
    setValue(early, 1);
    CHECK(h.fire() == 1 && !takeCall(h, hdr));
    {
        Garbage g;
        CHECK(h.core->settleEvents(d.request, 0, h.now, g));
        h.drain(g);
    }
    CHECK(takeCall(h, hdr) && hdr.requestId == d.id);
    answer(h, d.id);

    // Two waits of one request on one event, and another request on the same event.
    FakeEvent *m = newEvent(0x404);
    const long before = world.registrations;
    auto x = h.eventCall(eventList({{0x404, 0, 2}, {0x404, 0, 4}}, {}));
    auto y = h.eventCall(eventList({{0x404, 0, 4}}, {}));
    CHECK(x.answered && y.answered && world.registrations == before + 3);
    setValue(m, 2);
    CHECK(h.fire() == 1 && !takeCall(h, hdr));
    setValue(m, 4);
    CHECK(h.fire() == 2);
    CHECK(takeCall(h, hdr) && hdr.requestId == x.id && takeCall(h, hdr) && hdr.requestId == y.id);
    answer(h, x.id);
    answer(h, y.id);
    // Two notifications for one request delivered at once: the first reaches both waits, the second changes nothing.
    const uint64_t stale = h.stat(kPianoAneStat_events_callbacks_stale);
    auto z = h.eventCall(eventList({{0x404, 0, 6}, {0x404, 0, 6}}, {}));
    setValue(m, 6);
    CHECK(h.fire() == 2 && h.stat(kPianoAneStat_events_callbacks_stale) == stale + 1);
    CHECK(takeCall(h, hdr) && hdr.requestId == z.id);
    answer(h, z.id);
    // The second one after the helper took the request: it is not queued again.
    auto v = h.eventCall(eventList({{0x404, 0, 8}, {0x404, 0, 8}}, {}));
    setValue(m, 8);
    CHECK(h.fire(1) == 1 && takeCall(h, hdr) && hdr.requestId == v.id);
    CHECK(h.fire() == 1 && !takeCall(h, hdr) && h.stat(kPianoAneStat_events_callbacks_stale) == stale + 2);
    answer(h, v.id);

    // The pipeline the client builds (B waits for A's signal, B first): A runs, its type 0 releases B.
    FakeEvent *mid = newEvent(0x405), *done = newEvent(0x406);
    auto pb = h.eventCall(eventList({{0x405, 0, 1}}, {{0x406, kSignalAtEnd, 1}}));
    auto pa = h.eventCall(eventList({}, {{0x405, kSignalAtEnd, 1}}));
    CHECK(pa.answered && pb.answered && takeCall(h, hdr) && hdr.requestId == pa.id && !takeCall(h, hdr));
    answer(h, pa.id);
    CHECK(valueOf(mid) == 1 && h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == pb.id);
    answer(h, pb.id);
    CHECK(valueOf(done) == 1 && oneMessage(pa.port, 0) && oneMessage(pb.port, 0));
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// The client closes in each state: registering, held (answered and with a waiting caller), queued, dequeued, async
// pending, and cancelled past its deadline with its failure message due at the helper's Complete. Nobody hears any more: nothing is sent, nothing is signalled (not type 0 either, even for a request the
// helper took or whose failure message was set), each only releases; a waiting caller gets caller_abort; the
// notifications left behind find nothing; nothing is counted lost.
static void testEventsClientClose()
{
    resetEvents();
    Harness h;
    h.attach();
    PianoAneRequestHeader hdr{};
    FakeEvent *w = newEvent(0x601), *s = newEvent(0x602);
    for (uint64_t client = 2; client <= 8; ++client) h.open(client, kCallback, kRefcon);
    auto list = [](uint64_t wait, uint64_t mark) {
        return eventList(wait ? std::vector<EventItem>{{0x601, 0, wait}} : std::vector<EventItem>{},
                         {{0x602, kSignalAtEnd, mark}, {0x602, kSignalAtSend, 100 + mark}});
    };

    auto a = h.eventCall(list(1, 1), 0, 2, true);           // registering
    h.clientClosed(2);
    h.settle(a);
    CHECK(!a.answered && h.callerDone(a));
    Outcome o = h.finish(a);
    CHECK(o.status == kReturnAborted && o.reason == kPianoAneReason_caller_abort && ledger.ipcReleases[a.port] == 1);

    auto b = h.eventCall(list(1, 2), 0, 3);                 // held, answered, its failure message set
    CHECK(b.answered && !takeCall(h, hdr));
    h.clientClosed(3);
    CHECK(noMessage(b.port));

    auto c = h.eventCall(list(1, 3), 7, 4);                 // held, its caller waits
    CHECK(!c.answered && !h.callerDone(c));
    h.clientClosed(4);
    CHECK(h.callerDone(c));
    o = h.finish(c);
    CHECK(o.status == kReturnAborted && o.reason == kPianoAneReason_caller_abort);

    auto d = h.eventCall(list(0, 4), 0, 5);                 // queued, its failure message set
    CHECK(d.answered);
    takeAnnouncements(h, 1);
    h.clientClosed(5);
    CHECK(noMessage(d.port) && signalsOf(s).empty());

    auto e = h.eventCall(list(0, 5), 0, 6);                 // dequeued
    CHECK(takeCall(h, hdr) && hdr.requestId == e.id && signalsOf(s) == std::vector<uint64_t>{105});
    h.clientClosed(6);
    bool cancelled = false;
    while (h.takeNext(hdr)) cancelled |= hdr.kind == kPianoAneKindCallCancelled && hdr.requestId == e.id;
    CHECK(cancelled && h.complete(e.id, 0) == 0);           // accepted and ignored
    CHECK(signalsOf(s) == std::vector<uint64_t>{105} && noMessage(e.port));

    auto f = h.eventCall(list(0, 6), 0, 7);                 // async pending
    CHECK(takeCall(h, hdr) && hdr.requestId == f.id && h.complete(f.id, 0) == 0);
    h.clientClosed(7);
    CHECK((signalsOf(s) == std::vector<uint64_t>{105, 106}) && noMessage(f.port) && h.core->idle());

    auto g = h.eventCall(list(0, 7), 0, 8);                 // dequeued, past its deadline: cancelled, failure message due
    CHECK(takeCall(h, hdr) && hdr.requestId == g.id);
    h.now += kDefaultAsyncUs + 1;
    h.expire();
    h.clientClosed(8);
    cancelled = false;
    while (h.takeNext(hdr)) cancelled |= hdr.kind == kPianoAneKindCallCancelled && hdr.requestId == g.id;
    CHECK(cancelled && h.complete(g.id, 0) == 0);
    CHECK((signalsOf(s) == std::vector<uint64_t>{105, 106, 107}) && noMessage(g.port) && h.core->idle());

    const uint64_t stale = h.stat(kPianoAneStat_events_callbacks_stale);
    setValue(w, 1);
    CHECK(h.fire() == 3 && h.stat(kPianoAneStat_events_callbacks_stale) == stale + 3 && !takeCall(h, hdr));
    CHECK(signalsOf(s).size() == 3 && h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// (a) The helper dies (or exits) with answered calls held, queued and dequeued, each with its failure message set:
// each gets type 0 once, then exactly one failure message, all signals before any send. An answered call whose
// announcement the helper never answered (it died in between: the window) ends with nothing and is counted lost. A
// waiting caller gets helper_died. Later notifications find nothing; the next helper serves new calls.
static void testEventsHelperDeath()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *w = newEvent(0x701), *s = newEvent(0x702);
    auto dq = h.eventCall(eventList({}, {{0x702, kSignalAtEnd, 4}, {0x702, kSignalAtSend, 104}}));
    CHECK(takeCall(h, hdr) && hdr.requestId == dq.id);
    auto held = h.eventCall(eventList({{0x701, 0, 1}}, {{0x702, kSignalAtEnd, 1}}));
    auto waiting = h.eventCall(eventList({{0x701, 0, 1}}, {{0x702, kSignalAtEnd, 2}}), 7);
    auto queued = h.eventCall(eventList({}, {{0x702, kSignalAtEnd, 3}}));
    takeAnnouncements(h, 2);                                 // held's and queued's (not queued's call)
    auto lost = h.eventCall(eventList({{0x701, 0, 1}}, {{0x702, kSignalAtEnd, 5}}));
    CHECK(held.answered && !waiting.answered && queued.answered && lost.answered);
    CHECK(h.stat(kPianoAneStat_events_waiting) == 3);
    startOrder();
    h.detach();
    const auto order = stopOrder();
    CHECK(order.size() == 3 + 3 * 2 + 1);
    CHECK((std::vector<std::string>(order.begin(), order.begin() + 3) == std::vector<std::string>(3, "signal")));
    CHECK(std::count(order.begin(), order.end(), "send") == 3 && std::count(order.begin(), order.end(), "release") == 4);
    CHECK((sorted(signalsOf(s)) == std::vector<uint64_t>{1, 3, 4, 104}));
    for (const auto *call : {&dq, &held, &queued}) {
        CHECK(oneMessage(call->port, kFailure));
        CHECK(ledger.sends[call->port][0].args == (std::vector<uint64_t>{0, call->id, 0}));
    }
    CHECK(noMessage(lost.port) && h.stat(kPianoAneStat_events_lost) == 1);
    CHECK(h.callerDone(waiting));
    const Outcome o = h.finish(waiting);
    CHECK(o.status == kReturnUnsupported && o.reason == kPianoAneReason_helper_died);
    setValue(w, 1);
    CHECK(h.fire() == 3 && signalsOf(s).size() == 4);
    h.attach();
    auto next = h.eventCall(eventList({{0x701, 0, 1}}, {{0x702, kSignalAtEnd, 6}}));
    CHECK(next.answered && takeCall(h, hdr) && hdr.requestId == next.id);
    answer(h, next.id);
    CHECK(signalsOf(s).back() == 6 && oneMessage(next.port, 0));
    // The same in async pending (the helper's Complete came, its message not): type 0, then the failure message.
    auto pending = h.eventCall(eventList({}, {{0x702, kSignalAtEnd, 7}}));
    CHECK(takeCall(h, hdr) && h.complete(pending.id, 0) == 0);
    h.detach();
    CHECK(signalsOf(s).back() == 7 && oneMessage(pending.port, kFailure) && h.stat(kPianoAneStat_events_lost) == 1);
    checkBalanced();
    checkEventsBalanced();
}

// The real detach drops the lock between clearing ready and sweeping the table. Registration can
// finish in that gap. The old helper can no longer receive an announcement or set a failure target.
static void testEventsDetachDuringRegistration()
{
    resetEvents();
    Harness h;
    h.attach();
    h.core->setReady(true, 0xd0);
    h.open(1, kCallback, kRefcon);
    FakeEvent *gate = newEvent(0x711), *done = newEvent(0x712);
    const auto list = eventList({{0x711, 0, 1}}, {{0x712, kSignalAtEnd, 1}});
    auto c = h.eventCall(list, 0, 1, true);
    CHECK(c.queued && h.core->beginDetach(h.generation));
    h.settle(c);
    CHECK(!c.answered && !h.core->forwarding());
    Garbage g;
    h.core->sweepDetached(g);
    h.drain(g);
    CHECK(h.core->helperGone() && h.callerDone(c));
    const Outcome o = h.finish(c);
    CHECK(o.reason == kPianoAneReason_helper_died && !o.asyncAdopted && ledger.ipcReleases[c.port] == 1);
    CHECK(ledger.sends[c.port].empty() && signalsOf(done).empty() && !h.stat(kPianoAneStat_events_lost));

    // A new generation waits on the same event. Deliver the old notification first.
    h.attach();
    h.core->setReady(true, 0xd0);
    auto next = h.eventCall(list);
    PianoAneRequestHeader hdr{};
    CHECK(next.answered && next.id != c.id && !takeCall(h, hdr));
    setValue(gate, 1);
    CHECK(h.fire(1) == 1 && !takeCall(h, hdr) && h.stat(kPianoAneStat_events_callbacks_stale) == 1);
    CHECK(h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == next.id);
    answer(h, next.id);
    CHECK(oneMessage(next.port, 0) && signalsOf(done) == std::vector<uint64_t>{1});
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// The kext stops with waits registered: every held request ends (an answered one with its failure message after its
// type 0; a waiting caller and one still registering with kReturnNotAttached). No forwarding after terminal stop.
static void testEventsStop()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *w = newEvent(0x801), *s = newEvent(0x802);
    auto held = h.eventCall(eventList({{0x801, 0, 1}}, {{0x802, kSignalAtEnd, 1}}));
    auto waiting = h.eventCall(eventList({{0x801, 0, 1}}, {}), 7);
    auto registering = h.eventCall(eventList({{0x801, 0, 1}}, {}), 0, 1, true);
    CHECK(!takeCall(h, hdr));   // held's announcement: its failure message set
    startOrder();
    {
        Garbage g;
        CHECK(h.core->beginStop(g));
        h.core->sweepDetached(g);
        CHECK(h.core->helperGone());
        h.drain(g);
    }
    CHECK((stopOrder() == std::vector<std::string>{"signal", "send", "release"}));
    CHECK(h.core->eventsStopped() && oneMessage(held.port, kFailure) && signalsOf(s) == std::vector<uint64_t>{1});
    CHECK(h.callerDone(waiting) && h.finish(waiting).status == kReturnNotAttached);
    h.settle(registering);
    CHECK(!registering.answered && h.callerDone(registering));
    const Outcome o = h.finish(registering);
    CHECK(o.status == kReturnNotAttached && o.reason == kPianoAneReason_no_helper);
    auto late = h.eventCall(eventList({}, {{0x802, kSignalAtEnd, 2}}));
    CHECK(!late.queued && late.refusal.reason == kPianoAneReason_no_helper);
    h.refusedSubmission(late);
    CHECK(!h.core->forwarding() && !h.core->attachHelper(4243));
    CHECK(!clientCall(h, 2, true).forwarded);
    setValue(w, 1);
    CHECK(h.fire() == 3 && signalsOf(s).size() == 1 && !takeCall(h, hdr));   // the registering caller's too
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// The last IOSurface callback queues a request and drops the lock. Stop wins before settle() can arm
// the deadline. A second request has already had Complete, but no final notification. Neither can rely
// on a future timer tick. Only the helper's registered failure targets may receive an abort.
static void testEventsStopRace()
{
    resetEvents();
    Harness h;
    h.attach();
    h.core->setReady(true, 0xd0);
    h.open(1, kCallback, kRefcon);
    FakeEvent *wait = newEvent(0x811), *done = newEvent(0x812);
    PianoAneRequestHeader hdr{};
    auto pending = h.eventCall(eventList({}, {{0x812, kSignalAtEnd, 1}}));
    CHECK(takeCall(h, hdr) && hdr.requestId == pending.id && h.complete(pending.id, 0) == 0);
    auto queued = h.eventCall(eventList({{0x811, 0, 4}}, {{0x812, kSignalAtEnd, 2}}));
    takeAnnouncements(h, 1);
    auto silent = h.eventCall(eventList({}, {{0x812, kSignalAtEnd, 3}})); // before SetAbortCompletion
    setValue(wait, 4);
    const auto due = dueNotifications();
    CHECK(due.size() == 1);
    const auto [id, event, value] = due.front();
    Garbage callback;
    h.core->eventReached(id, event, value, h.now, callback);
    CHECK(callback.rearmTimer && h.stat(kPianoAneStat_events_waiting) == 0);
    const long arms = ledger.arms;
    Garbage stop;
    CHECK(h.core->beginStop(stop));
    h.core->armDeadlines(h.now, callback);
    h.drain(callback);
    CHECK(ledger.arms == arms);
    h.core->sweepDetached(stop);
    h.drain(stop);
    CHECK(h.core->helperGone());
    CHECK(!h.core->forwarding() && !takeCall(h, hdr));
    CHECK(oneMessage(pending.port, kFailure) && oneMessage(queued.port, kFailure));
    CHECK(noMessage(silent.port) && h.stat(kPianoAneStat_events_lost) == 1);
    CHECK((sorted(signalsOf(done)) == std::vector<uint64_t>{1, 2}));
    CHECK(h.core->idle());
    checkBalanced();
    checkEventsBalanced();
}

// (d) No time bound while held (as on the hardware): an answered call held ten times the old 60 s is still held, the
// timer is never armed for it, and it runs when its event is signalled; its 60 s bound starts there. A waiting caller
// held an hour still waits (no deadline; queue() wakes it to take up its 10 s); a signal to its thread ends it. Past
// its bound a queued answered call ends with its failure message after type 0, a dequeued one when the helper
// completes the kind-3 notice. ExtendDeadline: nothing to extend while held; capped at 600 s from the queueing.
static void testEventsExpiry()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *w = newEvent(0x901), *s = newEvent(0x902);
    newEvent(0x903);
    auto held = h.eventCall(eventList({{0x901, 0, 1}}, {{0x902, kSignalAtEnd, 1}}));
    auto waiting = h.eventCall(eventList({{0x901, 0, 1}}, {}), 7);
    auto interrupted = h.eventCall(eventList({{0x903, 0, 1}}, {}), 7);
    CHECK(held.answered && !takeCall(h, hdr));
    CHECK(h.core->deadlineUs(waiting.request) == kNoDeadline);
    uint64_t remaining = 0;
    {
        Garbage g;
        CHECK(h.core->extendDeadline(h.generation, held.id, 1000, h.now, &remaining, g) == kReturnNotFound);
        h.drain(g);
    }
    const long arms = ledger.arms;
    h.now += 10 * kDefaultAsyncUs;
    h.arm();
    CHECK(ledger.arms == arms && h.expire() == 0);   // nothing to arm for
    CHECK(!h.callerDone(waiting) && h.stat(kPianoAneStat_events_waiting) == 3 && ledger.sends[held.port].empty());
    h.now += 3600 * 1000000ull;
    CHECK(!h.callerDone(waiting) && !h.callerDone(interrupted));
    CHECK(h.callerDone(interrupted, true));
    Outcome o = h.finish(interrupted);
    CHECK(o.status == kReturnAborted && o.reason == kPianoAneReason_caller_abort);
    // Its event: both are queued now; the answered one takes up its 60 s (the timer is armed for it), the waiting
    // caller is woken to take up its 10 s.
    setValue(w, 1);
    {
        const auto due = dueNotifications();
        CHECK(due.size() == 2);
        bool woken = false, rearmed = false;
        for (auto &[id, event, value] : due) {
            Garbage g;
            h.core->eventReached(id, event, value, h.now, g);
            woken |= g.wakeCallers && id == waiting.id;
            rearmed |= g.rearmTimer && id == held.id;
            h.drain(g);
        }
        CHECK(woken && rearmed);
    }
    CHECK(h.core->deadlineUs(waiting.request) == h.now + kDefaultDeadlineUs && h.expire() == h.now + kDefaultAsyncUs);
    h.now += kDefaultDeadlineUs;
    CHECK(h.callerDone(waiting));
    o = h.finish(waiting);
    CHECK(o.status == kReturnUnsupported && o.reason == kPianoAneReason_deadline);
    // ExtendDeadline while queued: capped at 600 s from the queueing (not from the call, more than an hour ago).
    {
        Garbage g;
        CHECK(h.core->extendDeadline(h.generation, held.id, 10 * kPianoAneMaxDeadlineMs, h.now, &remaining, g) == 0);
        h.drain(g);
    }
    CHECK(remaining == (kMaxDeadlineUs - kDefaultDeadlineUs) / kUsPerMs);
    CHECK(takeCall(h, hdr) && hdr.requestId == held.id);
    answer(h, held.id);
    CHECK(oneMessage(held.port, 0) && signalsOf(s) == std::vector<uint64_t>{1});

    // Past its bound: queued, the failure message now (after type 0); dequeued, once the helper completes the notice.
    auto dq = h.eventCall(eventList({}, {{0x902, kSignalAtEnd, 3}}));
    auto queued = h.eventCall(eventList({}, {{0x902, kSignalAtEnd, 2}}));
    takeAnnouncements(h, 2);
    CHECK(h.takeNext(hdr) && hdr.requestId == dq.id && hdr.remainingMs == kPianoAneDefaultAsyncMs);
    h.now += kDefaultAsyncUs;
    startOrder();
    CHECK(h.expire() == 0);
    CHECK((stopOrder() == std::vector<std::string>{"signal", "send", "release"}));
    CHECK(oneMessage(queued.port, kFailure) && signalsOf(s).back() == 2 && h.stat(kPianoAneStat_refused_deadline) == 3);
    CHECK(h.takeNext(hdr) && hdr.kind == kPianoAneKindCallCancelled && hdr.requestId == dq.id);
    CHECK(ledger.sends[dq.port].empty() && h.complete(dq.id, 0) == 0);
    CHECK(oneMessage(dq.port, kFailure) && signalsOf(s).back() == 3);
    CHECK(h.core->idle() && h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// Waiters share the request table. Exercise the former 17th and 33rd refusals, a producer on another
// client, real exhaustion, and reuse of the same slots while callbacks for the old occupants are outstanding.
static void testEventsCapacity()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    h.open(2, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *gate = newEvent(0xa01), *other = newEvent(0xa02);
    std::vector<Harness::Call> held;
    const auto list = eventList({{0xa01, 0, 1}}, {});
    for (unsigned i = 0; i < kMaxInFlight - 1; ++i) {
        held.push_back(h.eventCall(list));
        CHECK(held.back().answered);
    }
    CHECK(h.stat(kPianoAneStat_events_waiting) == held.size());
    auto producer = h.eventCall(eventList({}, {{0xa02, kSignalAtEnd, 5}}), 0, 2);
    CHECK(producer.answered && takeCall(h, hdr) && hdr.requestId == producer.id);
    answer(h, producer.id);
    CHECK(valueOf(other) == 5 && oneMessage(producer.port, 0));
    auto plain = h.call(Path::Direct, 2, blob(0xc50), 0x40, 0, true, 2);
    CHECK(plain.queued && h.takeNext(hdr) && hdr.requestId == plain.id);
    CHECK(h.complete(plain.id, 0, {}, 0, 0, kPianoAneAsyncFinal) == 0);
    CHECK(h.callerDone(plain) && h.finish(plain).status == 0);

    held.push_back(h.eventCall(list));
    CHECK(held.back().answered && h.stat(kPianoAneStat_events_waiting) == kMaxInFlight);
    CHECK(h.stat(kPianoAneStat_refused_queue_full) == 0);
    for (uint64_t scalar : {0, 7}) {
        auto over = h.eventCall(list, scalar);
        CHECK(!over.queued && over.refusal.reason == kPianoAneReason_queue_full && over.refusal.status == kReturnUnsupported);
        h.refusedSubmission(over);
    }
    CHECK(h.stat(kPianoAneStat_refused_queue_full) == 2);
    CHECK(h.core->lastRefusalSelector() == 2 && h.core->lastRefusalPath() == kPianoAnePathDirect);
    h.clientClosed(1);
    for (const auto &c : held) CHECK(noMessage(c.port));
    auto next = h.eventCall(eventList({{0xa02, 0, 6}}, {}), 0, 2);
    CHECK(next.answered && !takeCall(h, hdr));
    setValue(gate, 1);
    CHECK(h.fire() == held.size() && h.stat(kPianoAneStat_events_callbacks_stale) == held.size());
    CHECK(!takeCall(h, hdr) && h.stat(kPianoAneStat_events_waiting) == 1);
    setValue(other, 6);
    CHECK(h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == next.id);
    answer(h, next.id);
    CHECK(oneMessage(next.port, 0) && h.core->idle() && h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// (e) Where IOSurface is unkinder than a simple model: a notification passes the value it was registered with (one
// request with two waits on one event needs both); a failed registration stays registered and calls back later (the
// call was refused; the callback finds nothing); freeing the client's event reference signals it to ~0, which releases
// a held request (it may run once for a client that is going, as on the reference) and, after the client's close,
// finds nothing; the port name is gone with it.
static void testEventsModel()
{
    resetEvents();
    Harness h;
    h.attach();
    h.open(1, kCallback, kRefcon);
    h.open(2, kCallback, kRefcon);
    PianoAneRequestHeader hdr{};
    FakeEvent *e = newEvent(0xb01), *f = newEvent(0xb02), *d1 = newEvent(0xb03), *d2 = newEvent(0xb04);
    auto two = h.eventCall(eventList({{0xb01, 0, 1}, {0xb01, 0, 3}}, {}));
    CHECK(two.answered && !takeCall(h, hdr));
    setValue(e, 3);
    CHECK(h.fire(1) == 1 && !takeCall(h, hdr) && h.stat(kPianoAneStat_events_waits_reached) == 1);
    CHECK(h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == two.id);
    answer(h, two.id);

    world.failRegistration = world.registrations;
    auto failed = h.eventCall(eventList({{0xb02, 0, 1}}, {}));
    CHECK(!failed.answered && h.callerDone(failed));
    Outcome o = h.finish(failed);
    CHECK(o.status == kReturnNoMemory && o.reason == kPianoAneReason_no_memory && ledger.ipcReleases[failed.port] == 1);
    const uint64_t stale = h.stat(kPianoAneStat_events_callbacks_stale);
    setValue(f, 1);
    CHECK(h.fire() == 1 && h.stat(kPianoAneStat_events_callbacks_stale) == stale + 1 && !takeCall(h, hdr));

    auto going = h.eventCall(eventList({{0xb03, 0, 5}}, {}));
    CHECK(going.answered && !takeCall(h, hdr));
    dropClientRef(d1);
    CHECK(h.fire() == 1 && takeCall(h, hdr) && hdr.requestId == going.id);
    answer(h, going.id);
    CHECK(oneMessage(going.port, 0));
    auto closed = h.eventCall(eventList({{0xb04, 0, 5}}, {}), 0, 2);
    CHECK(closed.answered && !takeCall(h, hdr));
    h.clientClosed(2);
    dropClientRef(d2);
    CHECK(h.fire() == 1 && !takeCall(h, hdr) && noMessage(closed.port));
    auto gone = h.eventCall(eventList({{0xb03, 0, 1}}, {}));
    CHECK(!gone.queued && gone.refusal.status == kReturnNotFound);
    h.refusedSubmission(gone);
    CHECK(h.stat(kPianoAneStat_events_lost) == 0);
    h.detach();
    checkBalanced();
    checkEventsBalanced();
}

// Callers, the helper (it answers most announcements with the failure message, not all), the IOSurface work loop,
// the client's producer and client closes at once (TSan): every request ends once; each signals its start at most
// once and its end at most once; an answered call gets at most one message, exactly one when its failure message was
// set and its client never closed, and its type 0 goes exactly when its message does; a waiting caller held with no
// deadline is woken when its waits are reached; every retain is released.
static void testEventsThreads()
{
    resetEvents();
    Threaded t;
    {
        std::lock_guard<std::mutex> hold(t.lock);
        t.generation = t.core->attachHelper(1);
    }
    constexpr unsigned kCallers = 4, kCallsEach = 150;
    constexpr uint64_t kClosing = 9;          // the last caller's client, closed now and then
    constexpr uint64_t kStartMark = 1000000;
    std::vector<std::unique_ptr<ClientEvidence>> evidence;
    std::vector<FakeEvent *> waits, signals;
    for (unsigned i = 0; i < kCallers; ++i) {
        evidence.emplace_back(new ClientEvidence());
        uint8_t open[kClientOpenBytes] = {};
        put64(open + 8, 0xcb000000u | (i + 1));
        put64(open + 16, 0x5ef00000u | (i + 1));
        {
            std::lock_guard<std::mutex> hold(t.lock);
            t.core->noteClientOpen(evidence.back().get(), open);
        }
        waits.push_back(newEvent(0xa00 + i));
        signals.push_back(newEvent(0xb00 + i));
    }
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> port{0x200000};
    std::atomic<unsigned> answered{0};
    struct Mark {
        uint64_t port;
        uint64_t clientId;
        uint64_t id;
        bool answered;
    };
    std::mutex marksLock;
    std::map<uint32_t, Mark> marks;           // a request's mark (its signal values) -> what it was
    std::set<uint64_t> failureSet;            // requests whose failure message the helper set

    auto caller = [&](unsigned index) {
        const uint64_t clientId = index + 1 == kCallers ? kClosing : index + 1;
        for (unsigned i = 0; i < kCallsEach; ++i) {
            const uint64_t wakePort = port.fetch_add(0x10);
            uint64_t ref[8] = {wakePort | 1};
            const uint64_t scalar = i % 4 == 0 ? 7 : 0;
            std::vector<uint8_t> in = blob(0xc50);
            put64(in.data() + kRequestEvents, kListAddress);
            Submission s{};
            s.clientId = clientId;
            s.client = &fakeClient;
            s.process = "thread";
            s.path = Path::Direct;
            s.selector = 2;
            s.async = true;
            s.scalarInCount = 1;
            s.scalarIn = &scalar;
            s.structIn = in.data();
            s.structInSize = uint32_t(in.size());
            s.structOutSize = 0x40;
            s.asyncRef = ref;
            s.asyncRefCount = 1;
            s.wakePort = wakePort;
            s.clientEvidence = evidence[index].get();
            Request *r = TestCore::prepare(s);
            CHECK(r);
            const uint32_t mark = index << 16 | i;
            auto list = eventList({{0xa00 + index, 0, i / 2}},
                                  {{0xb00 + index, kSignalAtEnd, mark}, {0xb00 + index, kSignalAtSend, kStartMark + mark}});
            CHECK(loadTestEvents(r, &fakeClient, list) == 0);
            Garbage g;
            Outcome out{};
            bool first = false;
            std::unique_lock<std::mutex> hold(t.lock);
            auto ipcRelease = [&] {
                std::lock_guard<std::mutex> l(ledger.lock);
                ++ledger.ipcReleases[wakePort];
            };
            if (!t.core->submit(r, t.now(), false, g, &out, &first)) {
                t.wake(g);
                hold.unlock();
                TestCore::drain(g);
                ipcRelease();
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            const uint64_t id = r->id;
            t.wake(g);
            bool answeredHere = false;
            if (t.core->registering(r)) {
                hold.unlock();
                const uint32_t status = TestCore::armWaits(r, listen);
                hold.lock();
                answeredHere = t.core->settleEvents(r, status, t.now(), g);
                t.wake(g);
            }
            {
                std::lock_guard<std::mutex> l(marksLock);
                marks[mark] = Mark{wakePort, clientId, id, answeredHere};
            }
            if (answeredHere) {
                ++answered;
                hold.unlock();
                TestCore::drain(g);
                continue;
            }
            while (t.core->callerCheck(r, t.now(), false, g) == Step::Wait) {
                const uint64_t deadline = t.core->deadlineUs(r);
                if (deadline == kNoDeadline) t.callers.wait(hold);   // held: woken when its waits are reached
                else t.callers.wait_until(hold, t.at(deadline));
            }
            while (t.core->callerBusy(r)) t.callers.wait(hold);
            uint8_t reply[0x40];
            uint32_t size = 0, count = 0;
            uint64_t sc = 0;
            out = t.core->callerFinish(r, t.now(), reply, &size, &sc, &count, g);
            t.wake(g);
            hold.unlock();
            TestCore::drain(g);
            if (!(out.status == 0 && out.asyncAdopted)) ipcRelease();
        }
    };

    auto helper = [&] {
        std::mt19937 random(7);
        while (!stop.load()) {
            std::unique_lock<std::mutex> hold(t.lock);
            const uint64_t generation = t.generation;
            PianoAneRequestHeader h{};
            Request *pinned = nullptr;
            Garbage g;
            if (!t.core->takeNext(generation, t.now(), h, &pinned)) {
                t.core->expireAsync(t.now(), g);
                t.wake(g);
                hold.unlock();
                TestCore::drain(g);
                hold.lock();
                t.helpers.wait_for(hold, std::chrono::microseconds(200));
                continue;
            }
            if (pinned) t.core->unpin(pinned, g);
            const uint64_t index = h.clientId == kClosing ? kCallers : h.clientId;
            const uint64_t callback = 0xcb000000u | index, refcon = 0x5ef00000u | index;
            if (h.kind == kPianoAneKindCall && (h.flags & kPianoAneRequestAnnounce)) {
                if (random() % 8 &&
                    t.core->setAbortCompletion(generation, h.requestId, kFailure, true, callback, refcon, nullptr, 0) == 0) {
                    std::lock_guard<std::mutex> l(marksLock);
                    failureSet.insert(h.requestId);
                }
            } else if (h.kind == kPianoAneKindCall) {
                const unsigned action = random() % 20;
                const bool answeredCall = h.flags & kPianoAneRequestAnswered;
                if (action < 14) {
                    std::vector<uint8_t> out(answeredCall ? 0 : h.structOut, 0x5c);
                    if (t.core->complete(generation, h.requestId, 0, 0, 0, 0, out.data(), out.size(), t.now(), g) == 0) {
                        Notify n;
                        if (t.core->prepareNotify(generation, h.requestId, 0, true, callback, refcon, nullptr, 0, n, g) == 0) {
                            hold.unlock();
                            TestCore::signalBeforeSend(n);
                            TestEnv::sendAsync(n.ref, n.wakePort, n.callback, n.refcon, n.result, n.args, n.count);
                            hold.lock();
                            t.core->finishNotify(n, g);
                        }
                    }
                } else if (action < 18) {
                    t.core->complete(generation, h.requestId, kReturnUnsupported, 0, 0, 0, nullptr, 0, t.now(), g);
                } else if (action == 19) {
                    std::vector<uint8_t> out(answeredCall ? 0 : h.structOut, 0x5c);
                    t.core->complete(generation, h.requestId, 0, 0, 0, 0, out.data(), out.size(), t.now(), g);
                }   // 18: left to its deadline
            } else if (h.kind == kPianoAneKindCallCancelled) {
                t.core->complete(generation, h.requestId, 0, 0, 0, 0, nullptr, 0, t.now(), g);
            }
            t.core->expireAsync(t.now(), g);
            t.wake(g);
            hold.unlock();
            TestCore::drain(g);
        }
    };

    auto workLoop = [&] {
        while (!stop.load()) {
            const auto due = dueNotifications();
            for (auto &[id, event, value] : due) {
                Garbage g;
                {
                    std::lock_guard<std::mutex> hold(t.lock);
                    t.core->eventReached(id, event, value, t.now(), g);
                    t.wake(g);
                }
                TestCore::drain(g);
            }
            if (due.empty()) std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    };

    auto producer = [&] {
        for (uint64_t v = 1; v <= kCallsEach / 2 + 1 && !stop.load(); ++v) {
            for (FakeEvent *e : waits) setValue(e, v);
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    };

    auto closer = [&] {
        while (!stop.load()) {
            Garbage g;
            {
                std::lock_guard<std::mutex> hold(t.lock);
                t.core->clientClosed(kClosing, nullptr, g);
                t.wake(g);
            }
            TestCore::drain(g);
            std::this_thread::sleep_for(std::chrono::microseconds(700));
        }
    };

    std::vector<std::thread> threads;
    for (unsigned i = 0; i < kCallers; ++i) threads.emplace_back(caller, i);
    std::thread helperThread(helper), loopThread(workLoop), producerThread(producer), closerThread(closer);
    for (auto &thread : threads) thread.join();
    stop = true;
    helperThread.join();
    loopThread.join();
    producerThread.join();
    closerThread.join();
    uint64_t lost = 0;
    {
        Garbage g;
        {
            std::lock_guard<std::mutex> hold(t.lock);
            t.core->detachHelper(t.generation, g);
            CHECK(t.core->helperGone());
            CHECK(!t.core->beginStop(g));
            lost = t.core->stat(kPianoAneStat_events_lost);
        }
        TestCore::drain(g);
    }
    CHECK(answered.load() > 0);
    std::set<uint64_t> starts, ends;
    for (FakeEvent *e : signals) {
        for (uint64_t v : signalsOf(e)) CHECK((v >= kStartMark ? starts : ends).insert(v % kStartMark).second);
    }
    unsigned answeredCalls = 0, exactlyOne = 0, silentOpen = 0, silent = 0;
    for (auto &[mark, m] : marks) {
        const size_t sent = ledger.sends[m.port].size();
        const bool ended = ends.count(mark) != 0;
        CHECK(sent <= 1);
        if (!m.answered) {
            CHECK(!ended || starts.count(mark));   // a waiting caller's type 0 only after the helper took it
            continue;
        }
        ++answeredCalls;
        CHECK(ended == (sent == 1));               // type 0 exactly when the one message goes
        if (m.clientId != kClosing && failureSet.count(m.id)) {
            CHECK(sent == 1);
            ++exactlyOne;
        }
        if (!sent) {
            ++silent;
            silentOpen += m.clientId != kClosing;
        }
    }
    CHECK(answeredCalls > 0 && exactlyOne > 0);
    CHECK(lost >= silentOpen && lost <= silent);   // lost: every answered call of a client that stayed with no message
    {
        std::lock_guard<std::mutex> hold(t.lock);
        CHECK(t.core->idle());
    }
    checkBalanced();
    checkEventsBalanced();
}

// ---------------------------------------------------------------------------------------------------------------
// Wire header

static void testWire()
{
    CHECK(sizeof(PianoAneRequestHeader) == 136 && kPianoAneWaitBytes == 136 + 0xc50);
    CHECK(sizeof(PianoAneStats) == 8 + 8 * kPianoAneStatCount);
    CHECK(kPianoAneSelCount == 14 && kPianoAneSelGetStats == 13);
    CHECK(kPianoAneReason_no_helper == 1 && kPianoAneReason_bad_complete == 7);
    // Version 2: the shared events (the Answered and Announce flags, one reason, the events counters after
    // surface_locks_live and the shared table capacity).
    CHECK(kPianoAneControlVersion == 2 && kPianoAneRequestAnswered == 2 && kPianoAneRequestAsync == 1);
    CHECK(kPianoAneRequestAnnounce == 4);
    CHECK(kPianoAneMaxHeld == kMaxInFlight && kPianoAneMaxHeldPerClient == kMaxInFlight);
    CHECK(kPianoAneReason_bad_events == 9 && kPianoAneReasonCount == 10);
    CHECK(kPianoAneStat_refused_bad_events == kPianoAneStat_surface_locks_live + 1);
    CHECK(kPianoAneStat_events_waiting == kPianoAneStatCount - 1);
    CHECK(kEventsBytes == 0x1808 && kEventsSignals == kEventsWaits + kMaxEvents * kEventStride);
    CHECK(kEventsSignals + kMaxEvents * kEventStride == kEventsBytes && kRequestEvents + 8 <= 0xc50);
    CHECK(kPianoAneMaxInFlight == 64 && kPianoAneMaxCopyBytes == 1u << 20 && kPianoAneMaxCallerMapBytes == 1ull << 30);
    // Header + the largest inline input stay under the 4096-byte inline limit.
    CHECK(sizeof(PianoAneRequestHeader) + kPianoAneMaxInline < 4096);
}

// A snapshot for read_trace.py (run-ane-host.sh checks the decoded rows).
static void writeSnapshot(const char *path)
{
    TraceRing ring;
    TraceRecord a{};
    a.selector = 2;
    a.usage = 1;
    a.structureIn = 0xc50;
    a.structureOut = 0x40;
    a.scalarIn = 1;
    a.pid = 321;
    a.status = kUnsupported;
    a.flags = kDirect | kMatched | kForwarded | kAsync;
    a.requestId = 17;
    a.clientId = 4;
    a.waitUs = 10000123;
    a.reason = kPianoAneReason_deadline;
    std::snprintf(a.process, sizeof a.process, "%s", "probe");
    a.captured = 4;
    std::memcpy(a.prefix, "\x01\x02\x03\x04", 4);
    ring.record(a);
    TraceRecord b{};
    b.selector = 7;
    b.structureOut = 0x80;
    b.flags = kMatched;
    b.pid = 322;
    std::snprintf(b.process, sizeof b.process, "%s", "status");
    ring.record(b);
    auto snapshot = std::make_unique<TraceSnapshot>();
    CHECK(ring.snapshot(*snapshot));
    FILE *f = std::fopen(path, "wb");
    CHECK(f);
    CHECK(std::fwrite(snapshot.get(), sizeof(TraceSnapshot), 1, f) == 1);
    std::fclose(f);
}

int main(int argc, char **argv)
{
    if (argc > 1) writeSnapshot(argv[1]);
    testWire();
    testEnqueueDequeueComplete();
    testDeadlines();
    testQueueFullAndNoHelper();
    testHelperDeathSweep();
    testWaitCapacity();
    testCallerMapSplit();
    testAccessQuiescence();
    testHelperReplacement();
    testClientClose();
    testAsync();
    testTimerArm();
    testAsyncTargets();
    testEvidenceShapes();
    testEvidence();
    testEvidenceBudget();
    testSurfaces();
    testThreads();
    testNoHelperIdentity();
    testForwardOnlyWhenReady();
    testMethodsShapes();
    testOpenRules();
    testProperties();
    testPublishOrder();
    testWrap();
    testConcurrentTrace();
    testEventsLoad();
    testEventPointer();
    testEventOwners();
    testEventsSignals();
    testEventsAnnounce();
    testEventsWaits();
    testEventsClientClose();
    testEventsHelperDeath();
    testEventsDetachDuringRegistration();
    testEventsStop();
    testEventsStopRace();
    testEventsExpiry();
    testEventsCapacity();
    testEventsModel();
    testEventsThreads();
    std::printf("PianoAne host: %u checks passed\n", checks.load());
}
