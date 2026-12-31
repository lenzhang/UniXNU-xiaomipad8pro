// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
//
// Face unlock without a camera, a login window or root: the pure decisions of FaceCore.h, then the real FaceService between socket pairs
// (as the plug-in and Piano Monitor), a fake camera helper and a fake OpenDirectory.
//   face_host_test DIRECTORY [CASE]   (with fake_facecam in it)
//   face_host_test list
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <atomic>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>

// A helper that hangs in the camera's driver: SIGKILL has been sent, and it is not gone.
static std::atomic<bool> gStuck{false};
static pid_t reap(pid_t pid, int *status, int options) {
    while (gStuck) usleep(5000);
    return waitpid(pid, status, options);
}
#define waitpid reap
#include "../FaceService.h"
#undef waitpid

using namespace piano_face;
using piano_unlock::PeerRights;
using piano_unlock::peerRights;

static int gChecks;
#define CHECK(c) do { ++gChecks; if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); _exit(1); } } while (0)

static Embedding along(size_t axis, float other = 0) {
    Embedding e{};
    e[axis] = 1, e[127] = other;
    (void)normalise(e);
    return e;
}

static FaceObservation goodFace() {
    FaceObservation f;
    f.x = 200, f.y = 100, f.width = 200, f.height = 260, f.score = 0.9f, f.brightness = 0.4f;
    f.points = {250, 200, 350, 200, 300, 260, 260, 310, 340, 310};
    return f;
}

static void matching() {
    // Exactly at, just under and just over the limit; NaN and zero are nobody.
    Embedding probe{}, enrolled = along(0);
    for (float c : {0.363f, 0.449f, 0.451f, 1.f, 0.f, -1.f}) {
        probe = {};
        probe[0] = c, probe[1] = sqrtf(1 - c * c);
        CHECK(sameFace(probe, enrolled) == (c > 0.45f));
    }
    probe[0] = NAN;
    CHECK(!sameFace(probe, enrolled) && !normalise(probe));
    probe = {};
    CHECK(!normalise(probe));
    Embedding mean;
    CHECK(!centre({}, mean));
    CHECK(centre({along(0), along(1)}, mean) && fabsf(mean[0] - mean[1]) < 1e-6f && fabsf(cosine(mean, mean) - 1) < 1e-5f);

    CHECK(judge(goodFace(), true, 816) == Look::Good && judge(goodFace(), false, 816) == Look::None && judge(goodFace(), true, 0) == Look::None);
    FaceObservation f = goodFace();
    f.score = 0.64f; CHECK(judge(f, true, 816) == Look::None);
    f.score = NAN; CHECK(judge(f, true, 816) == Look::None);
    f = goodFace(); f.width = 97; CHECK(judge(f, true, 816) == Look::TooSmall);
    f = goodFace(); f.brightness = 0.07f; CHECK(judge(f, true, 816) == Look::TooDark);
    f = goodFace(); f.points[4] = 340; CHECK(judge(f, true, 816) == Look::Turned);
    f = goodFace(); f.points[2] = f.points[0], f.points[3] = f.points[1]; CHECK(judge(f, true, 816) == Look::Turned);
}

static void limits() {
    const Embedding me = along(0), other = along(1);
    { Check c(me); CHECK(c.feed(Look::Good, me, 0) == Verdict::Going && c.feed(Look::Good, me, 33) == Verdict::Match);
      CHECK(c.feed(Look::Good, other, 66) == Verdict::Match); }
    { Check c(me); CHECK(c.feed(Look::Good, me, 0) == Verdict::Going && c.feed(Look::Good, other, 33) == Verdict::Going &&
                         c.feed(Look::Good, me, 66) == Verdict::Going && c.feed(Look::Good, me, 99) == Verdict::Match); }   // two in a row
    { Check c(me); for (Look l : {Look::None, Look::TooSmall, Look::TooDark, Look::Turned}) CHECK(c.feed(l, me, 1) == Verdict::Going);
      CHECK(c.end() == Verdict::Nobody); }   // a face that is not clear matches nothing
    { Check c(me); for (uint32_t i = 1; i < kCheckFaces; ++i) CHECK(c.feed(Look::Good, other, i) == Verdict::Going);
      CHECK(c.feed(Look::Good, other, 20) == Verdict::Wrong); }
    { Check c(me); for (uint32_t i = 1; i < kCheckFrames; ++i) CHECK(c.feed(Look::None, me, i) == Verdict::Going);
      CHECK(c.feed(Look::None, me, 200) == Verdict::Nobody); }
    { Check c(me); CHECK(c.feed(Look::Good, me, 0) == Verdict::Going && c.feed(Look::Good, me, kCheckMs) == Verdict::Nobody); }   // too late
    { Check c(me); for (uint32_t i = 0; i < kCheckWrong - 1; ++i) (void)c.feed(Look::Good, other, i); CHECK(c.end() == Verdict::Nobody);
      (void)c.feed(Look::Good, other, 9); CHECK(c.end() == Verdict::Wrong); }

    Enrolment e;
    CHECK(e.feed(Look::Turned, me, 0) == Enrolment::Step::Wait && e.feed(Look::Good, me, 0) == Enrolment::Step::Kept);
    CHECK(e.feed(Look::Good, me, kEnrollGapMs - 1) == Enrolment::Step::Wait && e.feed(Look::Good, other, kEnrollGapMs) == Enrolment::Step::Another);
    for (uint32_t i = 1; i < kEnrollPictures; ++i)
        CHECK(e.feed(Look::Good, me, i * kEnrollGapMs) == (i + 1 < kEnrollPictures ? Enrolment::Step::Kept : Enrolment::Step::Done));

    Policy p;
    CHECK(!p.mayStart(false));
    p.enrolled = true;
    CHECK(!p.mayStart(false));          // no password in memory: after a restart the PIN, the pattern or the password comes first
    p.secretAccepted();
    CHECK(p.mayStart(false) && !p.mayStart(true));
    p.displayWent(false, 1000);
    CHECK(!p.mayStart(false) && !p.wakePending(1000));
    p.displayWent(true, 2000);
    CHECK(p.wakePending(2000) && !p.wakePending(2000 + kWakeWindowMs));
    p.started();
    CHECK(!p.wakePending(2001));        // one check for one wake
    for (uint32_t i = 1; i < kPauseFailures; ++i) CHECK(!p.finished(Verdict::Wrong, 1) && p.ready());
    CHECK(!p.finished(Verdict::Nobody, 1) && p.ready());   // nobody there is no failure
    CHECK(p.finished(Verdict::Wrong, 1) && p.paused() && !p.armed && !p.mayStart(false));
    p.secretAccepted();
    CHECK(p.ready() && !p.failures);
    p.finished(Verdict::Match, 5000);
    CHECK(p.takeMatch(5001) && !p.takeMatch(5002));        // once
    p.finished(Verdict::Match, 5000);
    CHECK(!p.takeMatch(5000 + kMatchHoldMs));
    p.finished(Verdict::Match, 5000);
    p.displayWent(false, 5001);
    p.displayWent(true, 5002);
    CHECK(!p.takeMatch(5003));                             // the display went off: whoever matched may have left
    // Four strangers, the owner, four strangers: no pause. The count is of failures in a row.
    p = Policy(); p.enrolled = true; p.secretAccepted();
    for (int round = 0; round < 3; ++round) {
        for (uint32_t i = 1; i < kPauseFailures; ++i) (void)p.finished(Verdict::Wrong, 1);
        (void)p.finished(Verdict::Match, 9000);
        CHECK(p.takeMatch(9001));
    }
}

static void callers() {
    const std::string agent = "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/XPCServices/SecurityAgentHelper-arm64.xpc/Contents/MacOS/SecurityAgentHelper-arm64";
    const PeerRights window = peerRights(92, agent), monitor = peerRights(501, "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor");
    CHECK(mayAsk(Ask::Wait, window, false, false));
    // Everybody else, whatever else is true of them: a root shell reads the vault's folder anyway, but is given nothing here.
    for (const PeerRights &r : {monitor, peerRights(501, agent), peerRights(501, "/tmp/SecurityAgentHelper-arm64"), peerRights(92, "/tmp/SecurityAgent"),
                                peerRights(92, "/System/Volumes/Data/SecurityAgent"), peerRights(501, "/usr/bin/nc"), peerRights(501, ""), peerRights(0, "/bin/sh"),
                                peerRights(0, "")})
        for (bool console : {false, true})
            for (bool password : {false, true}) CHECK(!mayAsk(Ask::Wait, r, console, password));
    for (bool console : {false, true})
        for (bool password : {false, true}) {
            CHECK(mayAsk(Ask::Enroll, monitor, console, password) == (console && password));
            CHECK(mayAsk(Ask::Delete, monitor, console, password) == console);
            for (const PeerRights &r : {window, peerRights(501, "/tmp/PianoMonitor"), peerRights(501, "/Volumes/x/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor")})
                CHECK(!mayAsk(Ask::Enroll, r, console, password) && !mayAsk(Ask::Delete, r, console, password));
        }
    CHECK(mayAsk(Ask::Delete, peerRights(0, "/bin/sh"), false, false) && !mayAsk(Ask::Enroll, peerRights(0, "/bin/sh"), true, true));

    CHECK(packetFits({kPacketMagic, kPacketLook, sizeof(LookPacket)}) && !packetFits({kPacketMagic, kPacketLook, sizeof(LookPacket) + 1}));
    CHECK(!packetFits({0, kPacketLook, sizeof(LookPacket)}) && !packetFits({kPacketMagic, 9, 4}) && !packetFits({kPacketMagic, kPacketPreview, kMaxPacket + 1}));
    CHECK(previewFits({2, 2, 0, 0, 0, 0, 0}, sizeof(PreviewPacket) + 12) && !previewFits({2, 2, 0, 0, 0, 0, 0}, sizeof(PreviewPacket) + 11));
    CHECK(!previewFits({0x10000, 0x10000, 0, 0, 0, 0, 0}, sizeof(PreviewPacket)));
}

static void storage() {
    Templates t = {"o\"wn\\er", {along(0, .3f), along(0, -.2f), along(0)}}, back;
    const std::string json = serializeTemplates(t);
    CHECK(parseTemplates(json, back) && back.username == t.username && back.faces.size() == 3);
    for (size_t i = 0; i < 3; ++i) CHECK(cosine(back.faces[i], t.faces[i]) > 0.99999f);
    // Cut anywhere before its last template, or changed: nobody is enrolled, and what was there stays as it was.
    const size_t last = json.find("\"face2\"");
    for (size_t cut = 0; cut < last + 200; cut += 7) CHECK(!parseTemplates(json.substr(0, cut), back) && back.faces.size() == 3);
    auto swapped = [&](const std::string &a, const std::string &b) { std::string s = json; s.replace(s.find(a), a.size(), b); return s; };
    for (const std::string &bad : {swapped("\"version\": 1", "\"version\": 2"), swapped(kFaceModel, "w600k_mbf"), swapped("\"count\": 3", "\"count\": 4"),
                                   swapped("\"count\": 3", "\"count\": 0"), swapped("\"count\": 3", "\"count\": 4000000000"), swapped("\"face1\"", "\"faceX\"")})
        CHECK(!parseTemplates(bad, back));
    Templates nan = t;
    nan.faces[1][5] = NAN;
    CHECK(!parseTemplates(serializeTemplates(nan), back));
    Templates anonymous = {"", t.faces};
    CHECK(!parseTemplates(serializeTemplates(anonymous), back));
}

// ---- the service -------------------------------------------------------------------------------------------------------------------------
static std::string gDir;
static std::mutex gFake;
static std::string gStored, gPassword = "p\"w\\\x01 é", gVault = "owner", gSeal = "1", gConsole = "owner";
static std::atomic<bool> gHold{false}, gAsked{false};   // OpenDirectory takes its time, and has been asked
static std::atomic<bool> gLockedOut{false}, gNoDirectory{false};
static std::atomic<int> gVerified{0}, gChanged{0};

static void scene(const std::string &s) { std::ofstream(gDir + "/scene", std::ios::trunc) << s << '\n'; }
struct Run { std::string mode; int quarters; pid_t pid; int open, env; };
static std::vector<Run> runs() {
    std::vector<Run> out;
    std::ifstream in(gDir + "/runs");
    for (Run r; in >> r.mode >> r.quarters >> r.pid >> r.open >> r.env;) out.push_back(r);
    return out;
}
static bool helperAlive() {
    for (const Run &r : runs()) if (kill(r.pid, 0) == 0) return true;
    return false;
}
static bool until(double seconds, const std::function<bool()> &f) {
    for (const uint64_t end = nowMs() + uint64_t(seconds * 1000); !f();) {
        if (nowMs() > end) return false;
        usleep(5000);
    }
    return true;
}

static void set(std::string &what, const std::string &to) { std::lock_guard<std::mutex> l(gFake); what = to; }

static Hooks hooks() {
    Hooks h;
    h.helper = gDir + "/fake_facecam";
    h.load = [](std::string &j) { std::lock_guard<std::mutex> l(gFake); j = gStored; return !j.empty(); };
    h.save = [](const std::string &j) { std::lock_guard<std::mutex> l(gFake); gStored = j; return true; };
    h.remove = [] { std::lock_guard<std::mutex> l(gFake); gStored.clear(); };
    h.verify = [](const std::string &u, const std::string &p) {
        ++gVerified;
        gAsked = true;
        while (gHold) usleep(2000);
        std::lock_guard<std::mutex> l(gFake);
        return gNoDirectory ? PasswordIs::Unknown : u == "owner" && p == gPassword ? PasswordIs::Right : PasswordIs::Wrong;
    };
    h.lockedOut = [] { return gLockedOut.load(); };
    h.vault = [](VaultState &now) { std::lock_guard<std::mutex> l(gFake); now = {gVault, gSeal}; return !gVault.empty(); };
    h.consoleUser = [] { std::lock_guard<std::mutex> l(gFake); return gConsole; };
    h.changed = [] { ++gChanged; };
    return h;
}

static const std::string kAgent = "/System/Library/CoreServices/SecurityAgent.bundle/Contents/MacOS/SecurityAgentHelper-arm64";
static const Caller kWindow = {peerRights(92, kAgent), false, ""};
static const Caller kMonitor = {peerRights(501, "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor"), true, "owner"};
static const Caller kOtherApp = {peerRights(501, "/Applications/Other.app/Contents/MacOS/Other"), true, "owner"};

// One connection: what the service writes, as lines, with the pictures cut out.
struct Client {
    int fd = -1, far = -1;   // the service's end is far
    std::thread server;
    std::string buffer;
    size_t pictures = 0;

    // AS: the number the service's end gets, as when the last one was closed and its number is free again
    Client(FaceService &s, const Caller &who, const std::string &request, int as = -1) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) abort();
        int one = 1;
        for (int f : pair) setsockopt(f, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        fd = pair[0];
        if (as >= 0 && pair[1] != as) {
            if (fd == as) fd = dup(fd);
            if (dup2(pair[1], as) != as) abort();
            close(pair[1]), pair[1] = as;
        }
        far = pair[1];
        server = std::thread([&s, who, request, f = pair[1]] { if (!s.serve(f, request, who)) abort(); close(f); });
    }
    ~Client() { hangUp(); server.join(); }
    void hangUp() { if (fd >= 0) close(fd); fd = -1; }
    void tap() { (void)!write(fd, "look\n", 5); }
    bool fill(double seconds) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, int(seconds * 1000)) <= 0) return false;
        char b[4096];
        const ssize_t n = read(fd, b, sizeof(b));
        if (n > 0) buffer.append(b, size_t(n));
        return n > 0;
    }
    std::string line(double seconds = 3) {   // "": the end, or nothing came
        size_t at;
        while ((at = buffer.find('\n')) == std::string::npos) if (!fill(seconds)) return "";
        std::string l = buffer.substr(0, at);
        buffer.erase(0, at + 1);
        uint64_t bytes = 0;
        if (piano_unlock::json_detail::findJsonU64(l, "bytes", bytes)) {
            while (buffer.size() < bytes) if (!fill(seconds)) return "";
            CHECK(bytes == 24 && buffer[3] == '\n');
            buffer.erase(0, bytes);
            ++pictures;
        }
        return l;
    }
    std::string next(double seconds = 3) {   // the next event that is not a picture
        for (;;) {
            const std::string l = line(seconds);
            std::string e;
            if (l.empty()) return "closed";
            if (!piano_unlock::json_detail::findJsonString(l, "event", e)) return "?" + l;
            if (e == "preview") continue;
            last = l;
            return e;
        }
    }
    std::string last;
    std::string field(const char *key) const { std::string v; (void)piano_unlock::json_detail::findJsonString(last, key, v); return v; }
};

static std::string enrollRequest(const std::string &password) {
    return "{\"cmd\":\"face_enroll\",\"password\":\"" + piano_unlock::json_detail::escape(password) + "\"}\n";
}
static const std::string kWait = "{\"cmd\":\"face_wait\"}\n";
static void wake(FaceService &s) { s.displayWent(false), s.displayWent(true); }

static void service() {
    FaceService s(hooks());
    CHECK(s.statusJson() == ",\"faceEnrolled\":false,\"faceReady\":false,\"facePaused\":false");
    { Client c(s, kWindow, kWait); CHECK(c.next() == "off" && c.next() == "closed"); }

    // Recording: only Piano Monitor, only with the password, only where a PIN or pattern of this account is.
    scene("enroll");
    { Client c(s, kOtherApp, enrollRequest(gPassword)); CHECK(c.next() == "error" && c.field("error") == "unauthorized" && c.next() == "closed"); }
    CHECK(gVerified == 0);   // and it is no way to try passwords
    { Client c(s, {kMonitor.may, false, "owner"}, enrollRequest(gPassword)); CHECK(c.next() == "error" && c.field("error") == "unauthorized"); }
    { Client c(s, kMonitor, enrollRequest("wrong")); CHECK(c.next() == "error" && c.field("error") == "invalid_macos_password"); }
    { Client c(s, {kMonitor.may, true, "guest"}, enrollRequest(gPassword)); CHECK(c.next() == "error" && c.field("error") == "pin_first"); }
    set(gVault, "");
    { Client c(s, kMonitor, enrollRequest(gPassword)); CHECK(c.next() == "error" && c.field("error") == "pin_first"); }
    set(gVault, "owner");
    CHECK(runs().empty() && gStored.empty());   // none of them turned the camera on
    scene("broken");
    { Client c(s, kMonitor, enrollRequest(gPassword)); CHECK(c.next() == "looking" && c.next() == "error" && c.field("error") == "camera"); }
    scene("two");
    {
        Client c(s, kMonitor, enrollRequest(gPassword));
        CHECK(c.next() == "looking");
        std::string e;
        while ((e = c.next()) == "kept") {}
        CHECK(e == "another");
    }   // the window is closed in the middle
    CHECK(until(2, [] { return !helperAlive(); }) && gStored.empty());
    scene("enroll");
    {
        Client c(s, kMonitor, enrollRequest(gPassword));
        CHECK(c.next() == "looking" && c.next() == "kept" && until(1, helperAlive));
        s.displayWent(false);
        CHECK(!helperAlive());   // the call returns when the camera is off
        CHECK(c.next() == "error" && c.field("error") == "cancelled" && gStored.empty());
        s.displayWent(true);
    }
    {
        Client c(s, kMonitor, enrollRequest(gPassword));
        CHECK(c.next() == "looking");
        for (uint32_t i = 0; i < kEnrollPictures; ++i) CHECK(c.next() == "kept");
        CHECK(c.next() == "done" && c.pictures > 20 && c.next() == "closed");
    }
    CHECK(!helperAlive() && gChanged == 1);
    Templates kept;
    CHECK(parseTemplates(gStored, kept) && kept.username == "owner" && kept.faces.size() == kEnrollPictures);
    CHECK(gStored.find("p\\\"w") == std::string::npos && gStored.find("password") == std::string::npos);
    CHECK(s.statusJson() == ",\"faceEnrolled\":true,\"faceReady\":true,\"facePaused\":false");
    for (const Run &r : runs()) CHECK(r.open == 0 && r.env == 0);   // the helper inherits no descriptor and no environment

    // Unlocking
    scene("me");
    size_t before = runs().size();
    for (const Caller &who : {kOtherApp, kMonitor, Caller{peerRights(0, "/bin/sh"), false, "root"}}) {
        Client c(s, who, kWait);
        CHECK(c.next() == "error" && c.field("error") == "unauthorized" && c.last.find("p\\") == std::string::npos && c.next() == "closed");
    }
    {
        s.displayWent(false);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "ready" && c.next(0.3) == "closed");   // the panel is off: no camera
        c.tap();
        CHECK(c.next() == "ready" && runs().size() == before);
        s.displayWent(true);
        CHECK(c.next() == "looking" && c.next() == "match" && c.field("username") == "owner" && c.field("password") == gPassword);
        CHECK(!helperAlive() && runs().size() == before + 1);
        CHECK(c.next(0.3) == "closed");   // one password, once
    }
    {
        Client c(s, kWindow, kWait);   // locked again without a wake: it must not open by itself
        CHECK(c.next() == "ready" && c.next(0.4) == "closed" && runs().size() == before + 1);
        c.tap();
        CHECK(c.next() == "looking" && c.next() == "match" && runs().back().quarters == 2);   // it remembers which way up
    }
    {
        wake(s);
        Client c(s, kWindow, kWait);   // the login window came up after the wake
        CHECK(c.next() == "looking" && c.next() == "match");
    }
    // The first login window is gone in the middle, authd starts another one
    scene("slow");
    {
        wake(s);
        Client a(s, kWindow, kWait);
        CHECK(a.next() == "looking");
        Client b(s, kWindow, kWait);
        CHECK(a.next() == "closed" && b.next() == "looking" && b.next() == "match");
    }
    {
        wake(s);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "looking" && until(1, helperAlive));
        c.hangUp();
        CHECK(until(1, [] { return !helperAlive(); }));   // nobody waits: the camera goes off
    }
    {
        wake(s);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "looking" && until(1, helperAlive));
        s.willSleep();
        CHECK(!helperAlive() && c.next() == "ready");
    }
    // The PIN's lock-out holds for the face as well, also when it begins during a check
    scene("me");
    {
        gLockedOut = true;
        wake(s);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "ready" && c.next(0.3) == "closed");
        c.tap();
        CHECK(c.next() == "ready");
        gLockedOut = false;
    }
    // Nobody, no clear face, a camera that fails, a helper that lies: nothing opens and nothing counts
    for (const char *what : {"nobody", "away", "dead", "broken", "early", "garbage", "huge"}) {
        scene(what);
        wake(s);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "looking" && c.next(6) == "ready" && !helperAlive());
    }
    for (const char *what : {"hang", "never"}) {   // the service's own limits
        scene(what);
        wake(s);
        const uint64_t t0 = nowMs();
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "looking" && c.next(6) == "ready" && !helperAlive());
        const uint64_t took = nowMs() - t0, limit = !strcmp(what, "hang") ? kCheckMs : kStartMs;
        CHECK(took >= limit && took < limit + 1000);
    }
    CHECK(s.statusJson() == ",\"faceEnrolled\":true,\"faceReady\":true,\"facePaused\":false");

    // Five wrong faces
    scene("stranger");
    {
        s.displayWent(false);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "ready");
        for (uint32_t i = 1; i <= kPauseFailures; ++i) {
            wake(s);
            CHECK(c.next() == "looking" && c.next(6) == (i < kPauseFailures ? "ready" : "off"));
            if (i < kPauseFailures) CHECK(c.next(0.05) == "closed");
        }
        before = runs().size();
        scene("me");
        wake(s);
        CHECK(c.next() == "off");
        c.tap();
        CHECK(c.next() == "off" && runs().size() == before);
        CHECK(s.statusJson() == ",\"faceEnrolled\":true,\"faceReady\":false,\"facePaused\":true");
    }
    s.secretAccepted("guest", "x");
    { Client c(s, kWindow, kWait); CHECK(c.next() == "off"); }
    s.secretAccepted("owner", gPassword);
    {
        wake(s);
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "looking" && c.next() == "match");
    }
    // A directory that does not answer releases nothing and forgets nothing; a password that was changed is forgotten.
    gNoDirectory = true;
    { wake(s); Client c(s, kWindow, kWait); CHECK(c.next() == "looking" && c.next() == "ready"); }
    gNoDirectory = false;
    const std::string old = gPassword;
    { std::lock_guard<std::mutex> l(gFake); gPassword = "new"; }
    { wake(s); Client c(s, kWindow, kWait); CHECK(c.next() == "looking" && c.next() == "off" && c.last.find("password") == std::string::npos); }
    { std::lock_guard<std::mutex> l(gFake); gPassword = old; }

    // The service started again: the face is there, the password is not
    FaceService again(hooks());
    CHECK(again.statusJson() == ",\"faceEnrolled\":true,\"faceReady\":false,\"facePaused\":false");
    { wake(again); Client c(again, kWindow, kWait); CHECK(c.next() == "off"); }
    again.secretAccepted("owner", gPassword);
    { wake(again); Client c(again, kWindow, kWait); CHECK(c.next() == "looking" && c.next() == "match"); }

    // Deleting
    { Client c(again, kOtherApp, "{\"cmd\":\"face_delete\"}\n"); CHECK(c.next() == "error" && !gStored.empty()); }
    {
        scene("slow");
        wake(again);
        Client w(again, kWindow, kWait);
        CHECK(w.next() == "looking" && until(1, helperAlive));
        Client c(again, kMonitor, "{\"cmd\":\"face_delete\"}\n");
        CHECK(c.next() == "done" && gStored.empty() && !helperAlive());
        std::string e, end;
        while ((e = w.next(0.3)) != "closed") { CHECK(e == "off" || e == "ready"); end = e; }
        CHECK(end == "off");
    }
    CHECK(again.statusJson() == ",\"faceEnrolled\":false,\"faceReady\":false,\"facePaused\":false");
}

// ---- whose password it is ----------------------------------------------------------------------------------------------------------------
static const std::string kReady = ",\"faceEnrolled\":true,\"faceReady\":true,\"facePaused\":false", kNoSecret = ",\"faceEnrolled\":true,\"faceReady\":false,\"facePaused\":false";

// The owner's face is recorded and a PIN was right: a match would unlock.
struct Armed : FaceService {
    static Hooks prepared() {
        set(gStored, serializeTemplates({"owner", {along(0)}}));
        set(gVault, "owner"), set(gSeal, "1"), set(gConsole, "owner");
        gHold = gStuck = gLockedOut = false;
        scene("me");
        return hooks();
    }
    Armed() : FaceService(prepared()) {
        secretAccepted("owner", gPassword);
        CHECK(statusJson() == kReady);
    }
};

// What ended the password ended it for good: not for the login window that waits, not for a new one, and not when all is as it was before.
static void ended(FaceService &s, Client &waiting) {
    CHECK(waiting.next() == "off");
    set(gVault, "owner"), set(gSeal, "1");
    const size_t before = runs().size();
    waiting.tap();
    CHECK(waiting.next() == "off");
    wake(s);
    Client c(s, kWindow, kWait);
    CHECK(c.next() == "off" && runs().size() == before && s.statusJson() == kNoSecret);
    s.secretAccepted("owner", gPassword);
    CHECK(s.statusJson() == kReady);
}
template <class What> static void ends(What &&what) {
    Armed s;
    s.displayWent(false);
    Client c(s, kWindow, kWait);
    CHECK(c.next() == "ready");
    what(static_cast<FaceService &>(s));
    ended(s, c);
}
static void otherLogin() { ends([](FaceService &s) { s.secretAccepted("guest", "x"); }); }
static void otherLoginOfVault() { ends([](FaceService &s) { set(gVault, "guest"); s.secretAccepted("guest", "x"); }); }
static void otherConsole() {
    ends([](FaceService &s) {
        s.consoleIs(""), s.consoleIs("owner");   // the login window and the owner end nothing
        CHECK(s.statusJson() == kReady);
        s.consoleIs("guest");
    });
}
static void otherOwner() { ends([](FaceService &s) { set(gVault, "guest"); s.vaultChanged(); }); }
static void otherPin() { ends([](FaceService &s) { set(gSeal, "2"); s.vaultChanged(); }); }
static void noPin() { ends([](FaceService &s) { set(gVault, ""); s.vaultChanged(); }); }
static void otherPassword() { ends([](FaceService &s) { s.passwordChanged(); }); }
static void unannounced() {   // the vault's file is another one and nobody said so
    for (std::string *what : {&gVault, &gSeal}) {
        Armed s;
        wake(s);
        set(*what, "other");
        const size_t before = runs().size();
        Client c(s, kWindow, kWait);
        CHECK(c.next() == "off" && runs().size() == before);
        set(gVault, "owner"), set(gSeal, "1");
        CHECK(s.statusJson() == kNoSecret);
    }
}
static void duringCheck() {   // the check that runs for the last password ends, and does not hold up the login that ended it
    Armed s;
    scene("slow");
    wake(s);
    Client c(s, kWindow, kWait);
    CHECK(c.next() == "looking" && until(1, helperAlive));
    s.secretAccepted("guest", "x");
    CHECK(until(0.5, [] { return !helperAlive(); }));
    for (std::string e; (e = c.next(1)) != "closed";) CHECK(e == "off");
}

// ---- one session ---------------------------------------------------------------------------------------------------------------------------
// A match, OpenDirectory is slow, and WHAT happens meanwhile: the password goes nowhere.
template <class What> static void stale(What &&what) {
    Armed s;
    wake(s);
    gAsked = false, gHold = true;
    Client c(s, kWindow, kWait);
    CHECK(c.next() == "looking" && until(3, [] { return gAsked.load(); }));
    what(static_cast<FaceService &>(s), c);
    gHold = false;
    if (c.fd >= 0) for (std::string e; (e = c.next(0.5)) != "closed";) CHECK(e != "match");
}
static void staleSleep() { stale([](FaceService &s, Client &) { s.willSleep(); }); }
static void staleDisplay() {
    stale([](FaceService &s, Client &) { s.displayWent(false); });
    stale([](FaceService &s, Client &) { scene("nobody"); wake(s); });   // on again: a new look, which sees nobody
}
static void staleOther() { stale([](FaceService &s, Client &) { s.secretAccepted("guest", "x"); }); }
static void staleVault() { stale([](FaceService &, Client &) { set(gSeal, "2"); }); }
static void staleLockout() { stale([](FaceService &, Client &) { gLockedOut = true; }); gLockedOut = false; }
static void staleDeleted() { stale([](FaceService &s, Client &) { Client d(s, kMonitor, "{\"cmd\":\"face_delete\"}\n"); CHECK(d.next() == "done"); }); }
static void staleAge() { stale([](FaceService &, Client &) { usleep((kMatchHoldMs + 100) * 1000); }); }
static void staleWindow(bool closedFirst) {   // another login window, on a descriptor with the same number
    std::unique_ptr<Client> next;
    stale([&](FaceService &s, Client &c) {
        const int number = c.far;
        if (closedFirst) {
            c.hangUp();
            CHECK(until(2, [&] { return fcntl(number, F_GETFD) < 0; }));   // its own thread closed it; the matching one still has the number
        }
        next = std::make_unique<Client>(s, kWindow, kWait, closedFirst ? number : -1);
        CHECK(next->next() == "ready");
        gHold = false;
        for (std::string e; (e = next->next(0.5)) != "closed";) CHECK(e != "match");
        next.reset();
    });
}
static void staleClosed() { staleWindow(true); }
static void staleReplaced() { staleWindow(false); }

// ---- a recording is for who began it ---------------------------------------------------------------------------------------------------------
template <class What> static void switched(What &&what, bool soon) {
    Armed s;
    set(gStored, "");
    scene("enroll");
    Client c(s, kMonitor, enrollRequest(gPassword));
    CHECK(c.next() == "looking" && c.next() == "kept");
    what(static_cast<FaceService &>(s));
    std::string e;
    int kept = 1;
    while ((e = c.next()) == "kept") ++kept;
    CHECK(e == "error" && c.field("error") == "user_changed" && gStored.empty() && !helperAlive());
    CHECK(!soon || kept <= 2);
}
static void switchedUser() { switched([](FaceService &) { set(gConsole, "guest"); }, false); }
static void switchedToWindow() { switched([](FaceService &) { set(gConsole, ""); }, false); }
static void switchedAndBack() { switched([](FaceService &s) { s.consoleIs("guest"), s.consoleIs("owner"); }, true); }   // at once, and not undone
static void switchedOwner() { switched([](FaceService &) { set(gVault, "guest"); }, false); }
static void switchedPin() { switched([](FaceService &) { set(gSeal, "2"); }, false); }

// ---- a helper that does not go away ------------------------------------------------------------------------------------------------------------
static void stuckHelper() {
    Armed s;
    scene("stranger");   // the check is over soon, its process is not
    wake(s);
    gStuck = true;
    Client c(s, kWindow, kWait);
    CHECK(c.next() == "looking" && until(3, helperAlive));
    usleep(700000);      // ten faces have been seen: the service waits for the helper's end
    std::atomic<bool> done{false};
    const uint64_t t0 = nowMs();
    std::thread pin([&] { s.secretAccepted("owner", gPassword); (void)s.statusJson(); done = true; });
    const bool free = until(0.5, [&] { return done.load(); });
    CHECK(free && nowMs() - t0 < 500);
    pin.join();
    for (int i = 0; i < 2; ++i) {   // sleep and the display wait a second for the camera, not longer
        const uint64_t t = nowMs();
        i ? s.willSleep() : s.displayWent(false);
        CHECK(nowMs() - t < 1500);
    }
    gStuck = false;
    CHECK(until(2, [] { return !helperAlive(); }));
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    gDir = argv[1];
    const bool list = !strcmp(argv[1], "list");   // their names, to run them side by side in folders of their own
    signal(SIGPIPE, SIG_IGN);
    const struct { const char *name; void (*run)(); } cases[] = {
        {"matching", matching}, {"limits", limits}, {"callers", callers}, {"storage", storage}, {"service", service},
        {"otherLogin", otherLogin}, {"otherLoginOfVault", otherLoginOfVault}, {"otherConsole", otherConsole}, {"otherOwner", otherOwner},
        {"otherPin", otherPin}, {"noPin", noPin}, {"otherPassword", otherPassword}, {"unannounced", unannounced}, {"duringCheck", duringCheck},
        {"staleSleep", staleSleep}, {"staleDisplay", staleDisplay}, {"staleOther", staleOther}, {"staleVault", staleVault}, {"staleLockout", staleLockout},
        {"staleDeleted", staleDeleted}, {"staleAge", staleAge}, {"staleClosed", staleClosed}, {"staleReplaced", staleReplaced},
        {"switchedUser", switchedUser}, {"switchedToWindow", switchedToWindow}, {"switchedAndBack", switchedAndBack}, {"switchedOwner", switchedOwner},
        {"switchedPin", switchedPin}, {"stuckHelper", stuckHelper}};
    int ran = 0;
    for (const auto &c : cases) {
        if (argc > 2 && strcmp(argv[2], c.name) != 0) continue;
        list ? (void)puts(c.name) : c.run();
        ++ran;
    }
    if (list) return 0;
    if (!ran) return fprintf(stderr, "no case %s\n", argv[2]), 2;
    printf("PASS: face_host_test (%d cases, %d checks: decisions, storage, and the service with a fake camera)\n", ran, gChecks);
    fflush(stdout);
    _exit(0);
}
