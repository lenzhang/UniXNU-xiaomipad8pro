// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The driver itself, against a small QTEE: it loads the application, runs a try and matches, and then programs that lie, die in the
// middle of a call, or come and go a few thousand times.
#include "FingerHost.h"
#include "Sm8750Scm.h"
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

extern "C" volatile uint32_t sm8750_scm_bridged;
volatile uint32_t sm8750_scm_bridged = 1;
static std::set<uint64_t> gBridges;
static int gBridgesOn = 1, gBeginFails;   // 0: this secure world has no bridges
static bool gNoHandle;
static int piano_scm_bridge_enable(Sm8750Scm *, volatile uint32_t *, Sm8750SmcResult *) { return gBridgesOn; }
static int piano_scm_bridge_begin(Sm8750Scm *, const volatile uint32_t *, uint64_t pa, uint64_t, uint64_t *h)
{
    *h = 0;
    if (!gBridgesOn) return 0;
    if (gBeginFails) return -1;
    gBridges.insert(pa);
    if (!gNoHandle) *h = pa;
    return 0;
}
static int piano_scm_bridge_end(Sm8750Scm *, uint64_t h) { return gBridges.erase(h) ? 0 : -5; }

#define private public   // to release, as QTEE does, outside a call
#include "../PianoFingerprint.cpp"
#undef private

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static std::string gLog;
void hostLog(const char *format, ...)
{
    char line[512];
    va_list v;
    va_start(v, format);
    vsnprintf(line, sizeof line, format, v);
    va_end(v);
    gLog += line;
}
static int gPid = 70;
static uint32_t gAksState, gAksMissed, gAksMatched, gAcmAdded;
static bool gAksScreen;
extern "C" {
int proc_selfpid(void) { return gPid; }
bool piano_ram_page_managed(uint32_t) { return false; }
int piano_devauth_rpmb_buffer(uint8_t **, uint64_t *, uint32_t *) { return -1; }
int native_ufs_rpmb_info(uint32_t *s, uint32_t *f) { *s = 32768; *f = 39; return 0; }
int native_ufs_rpmb_read(const uint8_t *, void *, uint32_t) { return 0; }
int32_t ProcessRawCommand(const void *c, size_t, void *, uint32_t *, uint64_t) { gAcmAdded += static_cast<const uint8_t *>(c)[4] == 5; return 0; }
uint32_t piano_aks_finger_state(uint32_t) { return gAksState; }
uint32_t piano_aks_finger_missed(uint32_t uid) { gAksMissed = uid; return ++gAksState; }
IOReturn piano_aks_finger_matched(uint32_t uid, bool screen, const uint8_t *) { gAksMatched = uid; gAksScreen = screen; return 0; }
}

// ---- QTEE
enum : uint32_t { kEnv = 0x11, kLoader = 0x22, kApp = 0x33, kListener = 0x44 };
static PianoFingerprint *gDriver;
static std::map<uint32_t, int> gHeld;                       // the clients' objects in QTEE
static std::function<void(uint8_t *)> gSensor;              // what the application does to its buffer for 1015 and 1016
static int32_t gSensorStatus;
static bool gAsk;                                            // the application asks the storage listener in the middle
static uint32_t gListenerAnswer, gMapped, gCommands;
static std::map<uint32_t, int> gMaps;                        // the mappings QTEE holds, by id: none of them may be given out again
static bool gKeepsMap, gTakesTwice, gRefused;                // it does not release one; it takes one reference more; it got none
static Sm8750ScmStatus gEnd;                                 // how the next call to the application ends, when not in order
struct Step { int at; uint32_t object, op; uint8_t *buffer; } gStep;

static uint8_t *at(uint64_t pa)
{
    if (!gTeeWork) return nullptr;
    if (gTeeWork->inBuf.pa == pa) return gTeeWork->inBuf.va;
    if (gTeeWork->outBuf.pa == pa) return gTeeWork->outBuf.va;
    for (ContigBuf &b : gTeeWork->shm) if (b.mem && b.pa == pa) return b.va;
    return nullptr;
}
static uint32_t rd(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

static Sm8750ScmStatus done(Sm8750SmcResult *r, int32_t result) { r->x0 = 0; r->x1 = 1; r->x2 = uint64_t(int64_t(result)); return Sm8750ScmOk; }
static Sm8750ScmStatus ask(Sm8750SmcResult *r, uint32_t object, uint32_t op, uint32_t counts, const std::vector<uint32_t> &args)
{
    uint8_t *out = gTeeWork->outBuf.va;
    memset(out, 0, gTeeWork->outBuf.bytes);
    wr(out + 4, object); wr(out + 8, op); wr(out + 12, counts);
    for (size_t i = 0; i < args.size(); ++i) wr(out + 16 + 4 * i, args[i]);
    r->x0 = 0; r->x1 = QTEE_RESULT_CALLBACK;
    return Sm8750ScmOk;
}

// The call in the inbound buffer, in steps: map the buffer, ask the listener, work, release.
static Sm8750ScmStatus work(Sm8750SmcResult *r)
{
    uint8_t *in = gTeeWork->inBuf.va, *out = gTeeWork->outBuf.va;
    const uint32_t object = rd(in), op = rd(in + 4) & 0xffff, counts = rd(in + 8);
    auto slot = [&](unsigned i) { return in + 12 + 8 * i; };
    const unsigned ib = counts & 15, ob = counts >> 4 & 15, io = counts >> 8 & 15;
    if (op == QTEE_OP_RELEASE) {
        if (gStep.at) return done(r, 0);
        CHECK(gHeld[object] > 0);
        --gHeld[object];
        if (object == kListener) { gStep.at = 1; return ask(r, PIANO_FP_OBJ_USER_BASE, QTEE_OP_RELEASE, 0, {}); }
        return done(r, 0);
    }
    if (object == 1) { wr(slot(io), kEnv); ++gHeld[kEnv]; return done(r, 0); }
    if (object == kEnv) {
        const uint32_t id = rd(in + rd(slot(0))) == 122 ? kLoader : kListener;
        wr(slot(1), id); ++gHeld[id];
        return done(r, 0);
    }
    if (object == kListener) return done(r, 0);
    if (object == kLoader) {   // it is through with the image
        memset(out, 0, gTeeWork->outBuf.bytes);
        wr(out, 1u << 16); wr(out + 4, QTEE_OP_RELEASE); wr(out + 8, 1); wr(out + 12, rd(slot(ib + ob)));
        wr(slot(ib + ob + io), kApp); ++gHeld[kApp];
        return done(r, 0);
    }
    CHECK(object == kApp);
    const uint32_t shm = rd(slot(ib + ob));
    if (gStep.at == 0) {
        gStep.at = 1;
        // MapRegion on the primordial object: one output, the buffer in, the mapping out.
        return ask(r, QTEE_OBJ_LOCAL, 0, 1u << 4 | 1u << 8 | 1u << 12, {40, 20, shm, 0, 0, 0});
    }
    if (gStep.at == 1) {
        if ((gRefused = rd(out) != 0)) {   // no mapping: the call fails, and the buffer is released
            memset(out, 0, gTeeWork->outBuf.bytes);
            wr(out, 1u << 16); wr(out + 4, QTEE_OP_RELEASE); wr(out + 8, 1); wr(out + 12, shm);
            return done(r, QTEE_ERR_UNAVAIL);
        }
        uint64_t pa; memcpy(&pa, out + 40, 8);
        gMapped = rd(out + 16 + 16);
        CHECK(!gMaps.count(gMapped));
        gMaps[gMapped] = 1;
        gStep.buffer = at(pa);
        CHECK(gStep.buffer);
        gStep.at = 4;
        if (gTakesTwice) { ++gMaps[gMapped]; return ask(r, gMapped, QTEE_OP_RETAIN, 0, {}); }
    }
    if (gStep.at == 4) {
        gStep.at = 2;
        if (gAsk) return ask(r, PIANO_FP_OBJ_USER_BASE, 0, 0, {});
    }
    if (gStep.at == 2) { gListenerAnswer = rd(out); gStep.at = 3; }
    ++gCommands;
    const uint8_t *request = in + rd(slot(0));
    int32_t status[2] = {0, 0};
    if ((rd(request + 32) == 1016 || rd(request + 32) == 1015) && gSensor) { gSensor(gStep.buffer); status[0] = gSensorStatus; }
    memcpy(in + rd(slot(ib + 1)), status, 8);
    // Both references go with the answer, as one asynchronous message.
    memset(out, 0, gTeeWork->outBuf.bytes);
    wr(out, 1u << 16); wr(out + 4, QTEE_OP_RELEASE); wr(out + 8, gKeepsMap ? 1 : 2); wr(out + 12, shm); wr(out + 16, gMapped);
    if (!gKeepsMap && !--gMaps[gMapped]) gMaps.erase(gMapped);
    return done(r, 0);
}

extern "C" {
void Sm8750ScmInit(Sm8750Scm *s, const Sm8750ScmOps *o) { s->ops = o; }
void Sm8750ScmSetLimit(Sm8750Scm *, uint32_t, int (*)(void *)) {}
Sm8750ScmStatus Sm8750ScmWaitqInfo(Sm8750Scm *, uint32_t *q, uint32_t *i, Sm8750SmcResult *) { *q = 2; *i = 0; return Sm8750ScmOk; }
size_t Sm8750ScmFormatEvent(char *, size_t, const char *, const Sm8750SmcResult *) { return 0; }
int Sm8750ScmSmcInstruction(void *, uint64_t *) { return 0; }
Sm8750ScmStatus Sm8750ScmCall(Sm8750Scm *, uint32_t fid, uint32_t, const uint64_t a[4], Sm8750SmcResult *r)
{
    *r = {};
    if (!a[0]) return Sm8750ScmOk;
    if (gEnd && gStep.at == 2) return std::exchange(gEnd, Sm8750ScmOk);
    if (fid == 0x72000602u) gStep = {};
    return work(r);
}
}

// ---- a program
struct Program {
    PianoFingerprintUserClient *client = new PianoFingerprintUserClient;
    PianoFpTeeReply reply;
    Program() { CHECK(client->initWithTask(2, nullptr, 0, nullptr) && client->start(gDriver)); call(kPianoFpSelTeeOpen, {}, 2); }
    std::vector<uint64_t> call(uint32_t selector, std::vector<uint64_t> in, unsigned outs, IOReturn want = 0)
    {
        std::vector<uint64_t> out(outs);
        IOExternalMethodArguments a = {in.data(), uint32_t(in.size()), nullptr, 0, out.data(), outs, nullptr, 0};
        const IOReturn got = client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
        if (got != want) { fprintf(stderr, "selector %u: %#x, not %#x\n", selector, got, want); exit(1); }
        return out;
    }
    IOReturn send(uint32_t selector, const void *in, uint32_t size)
    {
        IOExternalMethodArguments a = {nullptr, 0, in, size, nullptr, 0, &reply, sizeof reply};
        return client->externalMethod(selector, &a, nullptr, nullptr, nullptr);
    }
    struct Arg { uint8_t type; std::string bytes; uint32_t size, object; };
    IOReturn invoke(uint32_t object, uint32_t op, const std::vector<Arg> &args)
    {
        PianoFpTeeRequest q = {};
        q.cxt = object; q.op = op; q.num_args = uint32_t(args.size());
        for (size_t i = 0; i < args.size(); ++i) {
            q.args[i] = {args[i].type, {}, q.data_bytes, args[i].type == QteeIB ? uint32_t(args[i].bytes.size()) : args[i].size, args[i].object};
            if (args[i].type == QteeIB) { memcpy(q.data + q.data_bytes, args[i].bytes.data(), args[i].bytes.size()); q.data_bytes += (args[i].bytes.size() + 7) & ~7u; }
        }
        return send(kPianoFpSelTeeInvoke, &q, sizeof q);
    }
    uint32_t object(uint32_t of, uint32_t op, const std::vector<Arg> &args) { CHECK(!invoke(of, op, args)); CHECK(reply.state == 0 && !reply.qtee_result); return reply.args[args.size() - 1].object; }
    void release(uint32_t object) { CHECK(!invoke(object, QTEE_OP_RELEASE, {})); }

    uint32_t handle = 0, id = 0;
    uint8_t *view = nullptr;
    void memory(uint32_t bytes, bool direct)
    {
        auto o = call(kPianoFpSelTeeAllocShm, {bytes, direct ? 1u : 0u}, 3);
        handle = uint32_t(o[0]); id = uint32_t(o[1]);
        IOMemoryDescriptor *m = nullptr;
        CHECK(!client->clientMemoryForType(handle, nullptr, &m));
        view = m->bytes;
        m->release();
    }
    void open(bool direct = false)
    {
        const uint32_t service = 122;
        object(1, 2, {{QteeIO, "", 0, PIANO_FP_OBJ_USER_BASE + 9}, {QteeOO, "", 0, 0}});
        object(kEnv, 0, {{QteeIB, std::string(reinterpret_cast<const char *>(&service), 4), 0, 0}, {QteeOO, "", 0, 0}});
        memory(4096, true);
        object(kLoader, 0, {{QteeIB, "gfpia", 0, 0}, {QteeIO, "", 0, id}, {QteeOO, "", 0, 0}});
        call(kPianoFpSelTeeFreeShm, {handle}, 0);
        memory(0xd134, direct);
    }
    void command(uint32_t number, uint32_t bytes)
    {
        uint8_t q[128] = {};
        wr(q + 12, 1); wr(q + 32, number); wr(q + 36, bytes);
        const std::string echo(reinterpret_cast<const char *>(q), 128), zero(64, '\0'), offsets(16, '\0'), wide(4, '\1');
        CHECK(!invoke(kApp, 0, {{QteeIB, echo, 0, 0}, {QteeIB, zero, 0, 0}, {QteeIB, offsets, 0, 0}, {QteeIB, wide, 0, 0}, {QteeOB, "", 128, 0},
                                {QteeOB, "", 64, 0}, {QteeIO, "", 0, id}, {QteeIO, "", 0, 0}, {QteeIO, "", 0, 0}, {QteeIO, "", 0, 0}}));
    }
    void begin(uint32_t uid) { memset(view, 0, 0xd134); wr(view + 0x6c, 0x40000000 | uid); command(1010, 0x80); memset(view, 0, 0xd134); wr(view + 0x2c5, 0x02000000); }
    IOReturn vouch(uint32_t uid, bool unlock = true, uint8_t context = 7)
    {
        PianoFpAcmMatchReq q = {};
        q.acm_handle[0] = context; q.uid = uid; q.unlock = unlock;
        return send(kPianoFpSelAcmInjectMatch, &q, sizeof q);
    }
    void die() { CHECK(!client->clientClose()); client->stop(gDriver); delete client; client = nullptr; }
};
// What the application writes for a match of UID's finger.
static void match(uint8_t *b, uint32_t uid)
{
    wr(b + 0x6c, 1u << 7); wr(b + 0x70, 1); wr(b + 0x80, 0x40000000 | uid); wr(b + 0x84, 0x1234);
    b[0x2ac] = 0; wr(b + 0x2b5, 99); wr(b + 0x2c9, 5); wr(b + 0x2d1, 77);
}
// Releases that come later: one reference on each of these mappings.
static void letGo(std::vector<uint32_t> ids)
{
    TeeWork *w = gTeeWork;
    IOLockLock(gDriver->fTeeLock);
    for (uint32_t id : ids) {
        uint8_t m[16] = {};
        uint32_t none[PIANO_FP_TEE_MAX_RELEASES], n = 0;
        wr(m, 1u << 16); wr(m + 4, QTEE_OP_RELEASE); wr(m + 8, 1); wr(m + 12, id);
        drainAsyncReleases(w, m, sizeof m, 0, none, &n);
        if (!--gMaps[id]) gMaps.erase(id);
    }
    gDriver->tidyTee();
    IOLockUnlock(gDriver->fTeeLock);
}
static uint32_t waiting()
{
    PianoFpStatus s;
    gDriver->fillStatus(&s);
    return s.shm_waiting;
}
// What a restart does. The old state stays reachable, so that a leak checker sees only real leaks.
static void restart()
{
    static std::vector<TeeWork *> old;
    old.push_back(std::exchange(gTeeWork, nullptr));
    for (BootSlab &s : gBootSlabs) s = {};
    gHeld.clear(); gBridges.clear(); gMaps.clear(); gLog.clear(); gEnd = Sm8750ScmOk;
}
static void clean(int line = __builtin_LINE())
{
    PianoFpStatus s;
    gDriver->fillStatus(&s);
    bool held = false;
    for (auto &h : gHeld) held |= h.second != 0;
    if (held || s.tee_objects || s.shm_buffers) {
        fprintf(stderr, "%s:%d: QTEE or the driver still holds something (%u objects, %u buffers)\n", __FILE__, line, s.tee_objects, s.shm_buffers);
        exit(1);
    }
}

int main()
{
    gDriver = new PianoFingerprint;
    CHECK(gDriver->start(nullptr));
    CHECK(gMemories == 0 && !gRail && !gTeeWork);   // nothing is taken before a program asks

    // A finger, the right account, one request.
    {
        Program p;
        p.open();
        CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); };
        p.begin(501);
        p.command(1016, 0xd134);
        CHECK(rd(p.view + 0x84) == 0x1234);   // the program sees the answer too
        CHECK(p.vouch(502) == kIOReturnNotPermitted && p.vouch(501) == kIOReturnNotPermitted);   // a wrong guess ends it
        p.begin(501); p.command(1016, 0xd134);
        CHECK(p.vouch(501, true, 0) == kIOReturnBadArgument);
        p.command(1109, 0xc0);                // the closing commands do not take the match away
        CHECK(!p.vouch(501) && gAksMatched == 501 && gAksScreen && gAcmAdded == 1);
        CHECK(p.vouch(501) == kIOReturnNotPermitted);
        p.begin(501); p.command(1016, 0xd134);
        CHECK(!p.vouch(501, false) && !gAksScreen);
        // Too late; another process; after the next try began.
        p.begin(501); p.command(1016, 0xd134); gNowNs += 11000000000ull; CHECK(p.vouch(501) == kIOReturnNotPermitted);
        p.begin(501); p.command(1016, 0xd134); gPid = 71; CHECK(p.vouch(501) == kIOReturnNotPermitted); gPid = 70;
        p.begin(501); p.command(1016, 0xd134); p.begin(501); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        // The key store wants the password.
        for (uint32_t state : {0x100u, 0x205u}) {
            p.begin(501); p.command(1016, 0xd134); gAksState = state; CHECK(p.vouch(501) == kIOReturnNotPermitted); gAksState = 0;
        }
        // A match that the sensor's session outlives: the program closes it, then asks.
        p.begin(501); p.command(1016, 0xd134);
        p.release(kApp); p.release(kLoader); p.release(kEnv);
        Program q;
        p.die();
        CHECK(!q.vouch(501));
        q.die();
        clean();
    }
    // Lies. The program writes a match itself, before and while the application works, and after.
    {
        Program p;
        p.open();
        gSensor = [](uint8_t *) {};
        p.begin(501); match(p.view, 501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [&](uint8_t *) { match(p.view, 501); };
        p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); };
        // The same bytes from another command, a short event, an enrolment, one without a token, without a picture, another account's finger.
        p.begin(501); p.command(1015, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        p.begin(501); p.command(1016, 0x100); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); wr(b + 0x70, 0); };
        p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); wr(b + 0x2b5, 0); wr(b + 0x2c9, 0); };
        p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); wr(b + 0x6c, 2); };
        p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        gSensor = [](uint8_t *b) { match(b, 501); };
        gSensorStatus = 1064; p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted); gSensorStatus = 0;
        gSensor = [](uint8_t *b) { match(b, 502); };
        p.begin(501); p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted && p.vouch(502) == kIOReturnNotPermitted);
        // Android's own group is nobody's account here.
        gSensor = [](uint8_t *b) { match(b, 0); wr(b + 0x80, 501); };
        p.begin(501); wr(p.view + 0x6c, 501); p.command(1010, 0x80); memset(p.view, 0, 0xd134); wr(p.view + 0x2c5, 0x02000000);
        p.command(1016, 0xd134); CHECK(p.vouch(501) == kIOReturnNotPermitted);
        // Objects that are not QTEE's.
        CHECK(p.invoke(QTEE_OBJ_LOCAL | 5, 0, {}) == kIOReturnBadArgument && p.invoke(0, 0, {}) == kIOReturnBadArgument);
        p.die();
        clean();
        // A buffer the program shares with QTEE proves nothing.
        Program d;
        d.open(true);
        gSensor = [](uint8_t *b) { match(b, 501); };
        d.begin(501); d.command(1016, 0xd134); CHECK(d.vouch(501) == kIOReturnNotPermitted);
        d.die();
        clean();
    }
    // Wrong fingers count, mistaken touches and bad pictures do not.
    {
        Program p;
        p.open();
        gAksState = 0;
        gSensor = [](uint8_t *b) { wr(b + 0x6c, 1u << 7); wr(b + 0x70, 1); };
        gSensorStatus = 1006; p.begin(501); p.command(1016, 0xd134); CHECK(gAksState == 1 && gAksMissed == 501);
        gSensorStatus = 1119; p.begin(501); p.command(1016, 0xd134); CHECK(gAksState == 2);
        gSensorStatus = 1011; p.begin(501); p.command(1016, 0xd134); CHECK(gAksState == 2);
        gSensor = [](uint8_t *b) { wr(b + 0x6c, 1u << 7); wr(b + 0x70, 1); b[0x79] = 1; };
        gSensorStatus = 1006; p.begin(501); p.command(1016, 0xd134); CHECK(gAksState == 2);
        gSensorStatus = 0; gAksState = 0;
        p.die();
        clean();
    }
    // A program dies while QTEE waits for its answer: QTEE gets one, its objects and memory come back, and the next program works.
    {
        Program p;
        p.open();
        const uint32_t service = 87;
        p.object(kEnv, 0, {{QteeIB, std::string(reinterpret_cast<const char *>(&service), 4), 0, 0}, {QteeOO, "", 0, 0}});
        gAsk = true;
        const uint32_t before = gCommands;
        p.command(1010, 0x80);
        CHECK(p.reply.state == kPianoFpTeeNeedCallback && p.reply.cb_cxt == PIANO_FP_OBJ_USER_BASE && gCommands == before);
        Program other;
        PianoFpTeeCbReply answer = {};
        CHECK(other.send(kPianoFpSelTeeCallbackReply, &answer, sizeof answer) == kIOReturnNotReady);   // not its call
        CHECK(other.invoke(1, 2, {{QteeIO, "", 0, 0}, {QteeOO, "", 0, 0}}) == kIOReturnBusy);
        other.call(kPianoFpSelTeeFreeShm, {p.handle}, 0, kIOReturnNotFound);
        IOMemoryDescriptor *m = nullptr;
        CHECK(other.client->clientMemoryForType(p.handle, nullptr, &m) == kIOReturnNotFound);
        other.die();
        CHECK(gTeeWork->callbackPending);
        p.die();
        CHECK(gListenerAnswer == uint32_t(QTEE_ERR_DEFUNCT) && gCommands == before + 1);
        gAsk = false;
        clean();
        Program next;
        next.open();
        gSensor = [](uint8_t *b) { match(b, 501); };
        next.begin(501); next.command(1016, 0xd134); CHECK(!next.vouch(501));
        // An answer in order.
        gAsk = true;
        next.command(1010, 0x80);
        CHECK(!next.send(kPianoFpSelTeeCallbackReply, &answer, sizeof answer) && next.reply.state == kPianoFpTeeDone && gListenerAnswer == 0);
        gAsk = false;
        next.die();
        clean();
    }
    // Memory QTEE still holds stays wired after its program died.
    {
        Program p;
        p.open();
        ++gTeeWork->shm[p.handle].refs;
        p.die();
        PianoFpStatus s;
        gDriver->fillStatus(&s);
        CHECK(s.shm_buffers == 1 && s.shm_waiting == 1 && gBridges.size() == 3);
        for (ContigBuf &b : gTeeWork->shm) if (b.dead) b.refs = 0;
        Program q;
        q.die();
        clean();
    }
    // A few thousand uses: the ids do not run out.
    {
        Program p;
        p.open();
        gSensor = nullptr;
        for (int i = 0; i < 9000; ++i) p.command(1010, 0x80);
        CHECK(p.reply.state == kPianoFpTeeDone && p.reply.qtee_result == 0);
        p.die();
        clean();
        for (int i = 0; i < 200; ++i) { Program q; q.open(); q.command(1010, 0x80); q.die(); }
        clean();
    }
    CHECK(gLog.empty());
    // A program gives memory back while QTEE still has it: with and without bridges it goes when QTEE releases it, not before.
    for (int bridges : {1, 0}) {
        restart();
        gBridgesOn = bridges;
        Program p;
        p.open();
        gKeepsMap = true;
        p.command(1010, 0x80);
        gKeepsMap = false;
        const uint32_t held = gMapped;
        const long memories = gMemories;
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        CHECK(waiting() == 1 && gMemories == memories);
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0, kIOReturnNotFound);
        letGo({held});
        CHECK(waiting() == 0 && gMemories == memories - 2);   // the buffer and the program's copy
        // And in the middle of a call.
        p.memory(4096, true);
        const uint32_t idle = p.handle;
        p.memory(0xd134, false);
        gAsk = true;
        p.command(1010, 0x80);
        CHECK(p.reply.state == kPianoFpTeeNeedCallback);
        p.call(kPianoFpSelTeeFreeShm, {idle}, 0);
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        CHECK(waiting() == 2);
        PianoFpTeeCbReply answer = {};
        CHECK(!p.send(kPianoFpSelTeeCallbackReply, &answer, sizeof answer) && p.reply.state == kPianoFpTeeDone);
        gAsk = false;
        CHECK(waiting() == 0);
        p.die();
        clean();
    }
    // QTEE takes a second reference on a mapping and releases one: the id is not free, and the memory stays.
    {
        restart();
        gBridgesOn = 1;
        Program p;
        p.open();
        gTakesTwice = true;
        p.command(1010, 0x80);
        gTakesTwice = false;
        const uint32_t held = gMapped;
        for (uint32_t i = 0; i < kMapIds + 8; ++i) p.command(1010, 0x80);   // the mock QTEE checks each id it gets
        CHECK(gMaps.size() == 1);
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        CHECK(waiting() == 1);
        letGo({held});
        CHECK(waiting() == 0);
        p.die();
        clean();
    }
    // It holds every id: no mapping is made, also not with the ids of memory that is gone, until it releases some.
    {
        restart();
        Program p;
        p.open();
        gKeepsMap = true;
        for (uint32_t i = 0; i < kMapIds; ++i) p.command(1010, 0x80);
        CHECK(!gRefused && gMaps.size() == kMapIds);
        gTeeWork->shm[p.handle].refs = 0;   // QTEE's count and ours do not agree
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        p.memory(0xd134, false);
        p.command(1010, 0x80);
        CHECK(gRefused && p.reply.qtee_result != 0);
        gKeepsMap = false;
        letGo({PIANO_FP_OBJ_MAP_BASE + 5});
        CHECK(gTeeWork->shm[p.handle].refs == 0);
        p.command(1010, 0x80);
        CHECK(!gRefused && gMapped == PIANO_FP_OBJ_MAP_BASE + 5);
        p.die();
        gMaps.clear();
        clean();
    }
    // A call without a certain end: no memory goes back any more, with and without bridges, whoever gives it or dies.
    for (int bridges : {1, 0}) for (Sm8750ScmStatus end : {Sm8750ScmTimeout, Sm8750ScmWaitqError, Sm8750ScmIoError}) {
        restart();
        gBridgesOn = bridges;
        Program p;
        p.open();
        p.memory(4096, true);
        const uint32_t idle = p.handle;
        p.memory(0xd134, false);
        gAsk = true;
        p.command(1010, 0x80);
        gAsk = false;
        gEnd = end;
        PianoFpTeeCbReply answer = {};
        CHECK(!p.send(kPianoFpSelTeeCallbackReply, &answer, sizeof answer) && p.reply.state == kPianoFpTeeError);
        const long memories = gMemories;
        p.call(kPianoFpSelTeeFreeShm, {idle}, 0);
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        CHECK(p.invoke(1, 2, {}) == kIOReturnNotOpen);
        p.call(kPianoFpSelTeeAllocShm, {4096, 1}, 3, kIOReturnNotOpen);
        p.die();
        CHECK(gMemories == memories && waiting() == 3 && gTeeWork->failed);
    }
    // No bridge came, or one without a handle: the secure world may have it all the same.
    {
        restart();
        gBridgesOn = 1;
        Program p;
        long memories = gMemories;
        gNoHandle = true;
        p.memory(4096, true);
        gNoHandle = false;
        p.call(kPianoFpSelTeeFreeShm, {p.handle}, 0);
        CHECK(waiting() == 1 && gMemories == memories + 1);
        gBeginFails = 1;
        p.call(kPianoFpSelTeeAllocShm, {4096, 1}, 3, kIOReturnNotPermitted);
        gBeginFails = 0;
        CHECK(waiting() == 2 && gMemories == memories + 2);
        p.call(kPianoFpSelTeeAllocShm, {4096, 1}, 3, kIOReturnNotOpen);
        p.die();
        CHECK(gMemories == memories + 2);
        restart();
    }
    // Nothing that does not fit.
    {
        Program p;
        PianoFpTeeRequest q = {};
        q.cxt = 1; q.op = 2; q.num_args = 2;
        q.args[0] = {QteeOB, {}, 0, 8, 0}; q.args[1] = {QteeOB, {}, 0, 0xfffffff8u, 0};
        CHECK(p.send(kPianoFpSelTeeInvoke, &q, sizeof q) == kIOReturnNoSpace);
        p.call(21, {1}, 1, kIOReturnUnsupported);   // the RPMB transfers are gone
        p.call(22, {1}, 1, kIOReturnUnsupported);
        p.die();
    }
    // The big memory: held when a finger is enrolled, else only while it is used.
    {
        const long idle = gMemories;
        Program p;
        p.call(kPianoFpSelTeeReserve, {1}, 0);
        CHECK(gMemories == idle + 3);
        p.memory(1028 * 1024, true);
        CHECK(gMemories == idle + 4);
        p.call(kPianoFpSelTeeReserve, {0}, 0);
        CHECK(gMemories == idle + 2);
        p.die();
        CHECK(gMemories == idle && !gMemoryHeld);
        // QTEE keeps the application's image: ioreg shows it.
        Program q;
        q.memory(12 * 1024 * 1024, true);
        ++gTeeWork->shm[q.handle].refs;
        q.memory(1028 * 1024, true);
        q.die();
        CHECK(gMemoryHeld && gMemories == idle + 2);
        for (ContigBuf &b : gTeeWork->shm) b.refs = 0;
        Program().die();
        CHECK(!gMemoryHeld && gMemories == idle);
    }
    // The sensor: the old user's late close does not turn it off for the new one.
    {
        Program a, b;
        a.call(kPianoFpSelSensorOpen, {}, 1);
        CHECK(gRail);
        b.call(kPianoFpSelSensorOpen, {}, 1);
        a.call(kPianoFpSelSensorWaitIrq, {10}, 2, kIOReturnNotOpen);
        a.call(kPianoFpSelSensorAckIrq, {}, 0, kIOReturnNotOpen);
        a.call(kPianoFpSelSensorClose, {}, 0);
        a.die();
        CHECK(gRail);
        ++pianoirq::tlmm::gEdges;
        CHECK(b.call(kPianoFpSelSensorWaitIrq, {10}, 2)[0] == 1);
        b.die();
        CHECK(!gRail);
    }
    puts("PianoFingerprint: matches, lies, misses, deaths, ids, memory QTEE keeps, and the sensor's owner pass");
    return 0;
}
