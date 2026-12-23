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

struct TestEnv {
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

    Call call(Path path, uint32_t selector, std::vector<uint8_t> input, uint32_t structOut, uint32_t scalarOutMax,
              bool async, uint64_t clientId = 1, bool closed = false)
    {
        Call c;
        c.async = async;
        uint64_t ref[8] = {};
        if (async) {
            c.port = (nextPort += 0x10);
            ref[0] = c.port | 1;   // kIOUCAsync64Flag, as is_io_connect_async_method sets it; refCnt 0 from the client
        }
        const uint64_t scalar = 7;
        Submission s{};
        s.clientId = clientId;
        s.client = &fakeClient;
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
        Garbage g;
        c.queued = core->submit(r, now, closed, g, &c.refusal, &c.first);
        if (c.queued) c.request = r;
        drain(g);
        return c;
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

static std::vector<uint8_t> blob(size_t size, uint8_t fill = 0)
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
// Wire header

static void testWire()
{
    CHECK(sizeof(PianoAneRequestHeader) == 136 && kPianoAneWaitBytes == 136 + 0xc50);
    CHECK(sizeof(PianoAneStats) == 8 + 8 * kPianoAneStatCount);
    CHECK(kPianoAneSelCount == 14 && kPianoAneSelGetStats == 13);
    CHECK(kPianoAneReason_no_helper == 1 && kPianoAneReason_bad_complete == 7);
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
    testMethodsShapes();
    testOpenRules();
    testProperties();
    testPublishOrder();
    testWrap();
    testConcurrentTrace();
    std::printf("PianoAne host: %u checks passed\n", checks.load());
}
