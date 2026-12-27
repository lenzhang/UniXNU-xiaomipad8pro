// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The key-state lifecycle of made-up accounts through the real driver and the real board file code (test_lifecycle.py builds the
// accounts' records and runs the two phases as two processes, so nothing but the volume survives between them).
#include "KeyStoreClients.h"

namespace {
void firstBoot() {
    Service service;
    Client login(service, gLoginWindow, 0), daemon(service, gKeyStoreDaemon, 0), secd(service, gSecd, kAlice), system(service, gSecd, 0);
    std::vector<uint8_t> blob, systemBlob;
    gSessionUid = kAlice;

    // New account: nothing was unlocked yet, and the system's own keys work without any login.
    assert(secd.state(-3) == 1 && secd.state(-6) == 1 && secd.field(-3, "ss") == 0 && secd.field(-3, "sls") == 1);
    assert(system.wrap(0, systemBlob) == kOK && system.unwrap(0, systemBlob) == kOK);
    writeFile("alice.bag", newBag(daemon, kAlice));

    // Wrong passwords, no password, another account's password, a context and an unreadable address do not unlock.
    assert(login.unlock(-3, "alice fixture onf") == kDenied && login.unlock(-3, "") == kDenied && login.unlock(-3, "") == kDenied);
    assert(login.unlock(-3, kBobPassword) == kDenied && login.unlock(-501, kBobPassword) == kDenied);
    assert(login.unlock(-3, kAlicePassword, 1) == kDenied);
    gCopyFails = true;
    assert(login.unlock(-3, kAlicePassword) == kIOReturnBadArgument);
    gCopyFails = false;
    assert(login.unlock(-3, std::string(1025, 'x')) == kIOReturnBadArgument);
    assert(login.call(9, {u64(-3), 0}) == kIOReturnBadArgument && login.unlock(77, kAlicePassword) == kIOReturnError);
    assert(secd.state(-3) == 1 && service.announced().empty());

    // The password does, and both changes are announced once.
    assert(login.unlock(-3, kAlicePassword) == kOK && (service.announced() == Messages{kChanged, kFirst}));
    assert(login.unlock(-3, kAlicePassword) == kOK && service.announced().empty());
    assert(secd.state(-3) == 4 && secd.state(-6) == 4 && secd.field(-3, "ss") == 4 && secd.field(-3, "sls") == 0);
    assert(secd.wrap(0, blob) == kOK && secd.unwrap(0, blob) == kOK && secd.unwrap(-501, blob) == kOK && secd.unwrap(-2, blob) == kOK);
    writeFile("alice.key", blob);
    writeFile("system.key", systemBlob);

    // Lock at once. The keys stay available to the account's background services; only the password unlocks.
    assert(login.call(8, {u64(-3)}) == kOK && service.announced() == Messages{kChanged});
    assert(secd.state(-3) == 5 && secd.unwrap(0, blob) == kOK && login.unlock(-3, "") == kDenied && login.unlock(-3, "x") == kDenied);
    assert(secd.state(-3) == 5 && login.unlock(-3, kAlicePassword) == kOK && secd.state(-3) == 4 && service.announced() == Messages{kChanged});

    // Lock delay: an account's password changes it, loginwindow needs none, others are refused, unknown keys do not look saved.
    Client settings(service, gPlain, kAlice);
    assert(settings.delay(-3) == std::make_pair(int64_t(0), false));
    assert(settings.setDelay(-3, 300, "") == kDenied && settings.setDelay(-3, 300, "wrong") == kDenied);
    // A credential-manager context counts only from a program of the system, and never makes up for a wrong password.
    gPlatformBinary = false;
    assert(settings.setDelay(-3, 300, "", "acmh") == kDenied && login.setDelay(-3, 0, "", "acmh") == kOK);
    gPlatformBinary = true;
    assert(settings.setDelay(-3, 300, "wrong", "acmh") == kDenied && settings.setDelay(-3, 300, "", "acmh", "") == kDenied);
    assert(settings.setDelay(-502, 300, "", "acmh") == kDenied && settings.setDelay(-3, 900, "", "acmh") == kOK);
    assert(settings.delay(-3) == std::make_pair(int64_t(900), true));
    gVolume.files.erase(kDelay + "501");
    assert(settings.setDelay(-3, 0x80000000, kAlicePassword) == kIOReturnBadArgument && settings.setDelay(-3, 300, kAlicePassword, "mua") == kIOReturnUnsupported);
    assert(!gVolume.files.count(kDelay + "501") && settings.delay(-3) == std::make_pair(int64_t(0), false));
    assert(settings.setDelay(-3, 300, kAlicePassword) == kOK && settings.delay(-3) == std::make_pair(int64_t(300), true));
    assert(login.setDelay(-3, 60, "") == kOK && settings.delay(-501) == std::make_pair(int64_t(60), true));
    assert(gVolume.files.at(kDelay + "501").mode == 0600 && gVolume.files.at(kDelay + "501").bytes.size() == 128);

    // Within the delay a wake without a password ends the lock; after it, only the password does.
    service.announced();
    assert(login.call(8, {u64(-3)}) == kOK && secd.field(-3, "sls") == 2 && secd.state(-3) == 4 && service.announced() == Messages{kChanged});
    pass(59);
    assert(login.call(8, {u64(-3)}) == kOK && secd.field(-3, "sls") == 2 && login.unlock(-3, "") == kOK && secd.field(-3, "sls") == 0);
    pass(120);
    assert(secd.state(-3) == 4 && login.call(8, {u64(-3)}) == kOK);
    service.announced();
    pass(30);
    assert(login.call(8, {u64(-3)}) == kOK);   // asking again does not start the delay again
    pass(30);
    assert(service.announced() == Messages{kChanged} && secd.state(-3) == 5 && login.unlock(-3, "") == kDenied);
    // Sleep counts: the timer's clock stood still, the state asked at wake is locked, and the late timer does no harm.
    for (bool stateFirst : {false, true}) {
        assert(login.unlock(-3, kAlicePassword) == kOK && login.call(8, {u64(-3)}) == kOK);
        pass(3600, true);
        if (stateFirst) assert(secd.state(-3) == 5);
        assert(login.unlock(-3, "") == kDenied && secd.state(-3) == 5);
    }
    pass(3600);
    // Screen lock off keeps it unlocked, and lock-now (32) locks whatever the delay is.
    assert(login.unlock(-3, kAlicePassword) == kOK && login.setDelay(-3, 0x7fffffff, "") == kOK && login.call(8, {u64(-3)}) == kOK);
    pass(1u << 30);
    assert(secd.state(-3) == 4 && login.call(32, {u64(-3)}) == kOK && secd.state(-3) == 5);
    assert(login.setDelay(-3, 60, "") == kOK && login.unlock(-3, kAlicePassword) == kOK);

    // Password change: either order against OpenDirectory's own write, by whoever knows one of the two.
    assert(login.change(-3, "wrong", kAliceNew) == kDenied && login.change(-3, "", "") == kDenied);
    assert(login.change(-3, kAlicePassword, kAliceNew) == kOK && login.scalars[0] == 0);
    assert(login.unlock(-3, kAlicePassword) == kOK);   // interrupted before OpenDirectory wrote: the old password still works
    record("alice", "alice-new.plist");
    assert(login.change(-3, kAlicePassword, kAliceNew) == kOK && login.change(-3, kAlicePassword, "other") == kDenied);
    assert(login.call(32, {u64(-3)}) == kOK && login.unlock(-3, kAlicePassword) == kDenied && secd.state(-3) == 5);
    assert(login.unlock(-3, kAliceNew) == kOK && secd.unwrap(0, blob) == kOK);

    // Clean exit: logout closes the account's keys, with an answer secd reads as locked, never as undecryptable.
    assert(daemon.call(4, {u64(-501)}) == kOK && daemon.call(4, {u64(-501)}) == kIOReturnError);
    assert(secd.unwrap(0, blob) == kDenied && secd.wrap(0, systemBlob) == kDenied && secd.state(-3) == 5 && system.unwrap(0, systemBlob) == kOK);
}

void secondBoot() {
    gVolume.files[kDelay + "501"] = {readFile("alice.delay"), 0, 0600, false};
    record("alice", "alice-new.plist");
    const std::vector<uint8_t> blob = readFile("alice.key"), bag = readFile("alice.bag");
    Service service;
    Client login(service, gLoginWindow, 0), daemon(service, gKeyStoreDaemon, 0), secd(service, gSecd, kAlice), system(service, gSecd, 0);
    gSessionUid = kAlice;
    assert(system.unwrap(0, readFile("system.key")) == kOK && secd.state(-3) == 1);
    // Every damaged bag is refused and leaves the staging place empty; the whole one closes the account until its password comes.
    for (size_t n = 0; n < bag.size(); ++n) {
        std::vector<uint8_t> damaged = bag;
        damaged[n] ^= 1;
        assert(daemon.call(6, {}, 1, damaged) == kIOReturnError);
        assert(daemon.call(6, {}, 1, {bag.begin(), bag.begin() + (long)n}) == kIOReturnError && daemon.call(3, {1}, 0, {}, 64) == kIOReturnError);
    }
    assert(daemon.call(14, {kAlice}, 1) == kIOReturnNotFound);
    assert(daemon.call(6, {}, 1, bag) == kOK && daemon.call(5, {1, kBob}) == kIOReturnError && daemon.call(4, {1}) == kOK);
    loadBag(daemon, kAlice, bag);
    assert(secd.unwrap(0, blob) == kDenied && daemon.call(12, {u64(-501)}) == kDenied && secd.state(-3) == 1);
    assert(login.unlock(-3, kAlicePassword) == kDenied && secd.unwrap(0, blob) == kDenied);
    assert(login.unlock(-3, kAliceNew) == kOK && secd.unwrap(0, blob) == kOK && daemon.call(12, {u64(-501)}) == kOK);
    // A load or a new bag after the password changes nothing, and lock_bag closes until the password.
    loadBag(daemon, kAlice, bag);
    assert(secd.unwrap(0, blob) == kOK && daemon.call(13, {u64(-501)}) == kOK && secd.unwrap(0, blob) == kDenied);
    assert(daemon.call(2, {}, 1) == kOK && daemon.call(5, {1, kAlice}) == kOK && secd.unwrap(0, blob) == kDenied);
    assert(login.unlock(-3, kAliceNew) == kOK && secd.unwrap(0, blob) == kOK);
    assert(secd.delay(-3) == std::make_pair(int64_t(60), true) && login.call(8, {u64(-3)}) == kOK && secd.field(-3, "sls") == 2);
}

// A save cut at every byte, or not reaching the volume, leaves the last value; the next save works. A file that is not root's
// private one is neither believed nor written.
void interruptedSave() {
    Service service;
    Client login(service, gLoginWindow, 0);
    gSessionUid = kAlice;
    const std::string path = kDelay + "501";
    for (int first : {0, 1, 2}) {   // the saves before: none, one, and both slots in use
        gVolume.files.erase(path);
        if (first) assert(login.setDelay(-3, 5, "") == kOK);
        if (first == 2) assert(login.setDelay(-3, 60, "") == kOK);
        const std::pair<int64_t, bool> before = login.delay(-3);
        const std::vector<uint8_t> saved = first ? gVolume.files.at(path).bytes : std::vector<uint8_t>{};
        for (long cut = 0; cut < 64; ++cut) {
            gVolume.writeStopsAfter = cut;
            assert(login.setDelay(-3, 300, "") == kIOReturnIOError);
            gVolume.writeStopsAfter = -1;
            assert(login.delay(-3) == before);
            {   // a restart sees the same, and a later save goes through
                Service again;
                Client later(again, gLoginWindow, 0);
                assert(later.delay(-3) == before && later.setDelay(-3, 900, "") == kOK && later.delay(-3) == std::make_pair(int64_t(900), true));
            }
            if (first) gVolume.files.at(path).bytes = saved; else gVolume.files.erase(path);
        }
    }
    gVolume.syncFails = true;
    assert(login.setDelay(-3, 300, "") == kIOReturnIOError);
    gVolume.syncFails = false;
    gVolume.openFails = true;
    assert(login.setDelay(-3, 3600, "") == kIOReturnIOError);
    gVolume.openFails = false;
    for (int64_t seconds : {5, 60, 300, 900, 3600, 5, 60}) assert(login.setDelay(-3, (uint32_t)seconds, "") == kOK && login.delay(-3).first == seconds);
    MockFile &file = gVolume.files.at(path);
    const MockFile good = file;
    file.uid = 501;
    assert(!login.delay(-3).second && login.setDelay(-3, 5, "") == kIOReturnIOError);
    file = good; file.mode = 0622;
    assert(!login.delay(-3).second && login.setDelay(-3, 5, "") == kIOReturnIOError);
    file = good; file.directory = true;
    assert(!login.delay(-3).second);
    file = good;
    gVolume.files[kDelay + "502"] = good;   // another account's record does not pass for this one
    gSessionUid = kBob;
    assert(!login.delay(-3).second);
    gVolume.files.erase(kDelay + "502");
    assert(!gVolume.opened);
}

void isolation() {
    gVolume.files.erase(kDelay + "501");
    record("alice", "alice.plist");
    Service service;
    Client login(service, gLoginWindow, 0), daemon(service, gKeyStoreDaemon, 0), other(service, gKeyStoreDaemon, 0);
    Client alice(service, gSecd, kAlice), bob(service, gSecd, kBob), plain(service, gPlain, kAlice), plainRoot(service, gPlain, 0);
    std::vector<uint8_t> blob, unused;
    const std::vector<uint8_t> aliceBag = newBag(daemon, kAlice), bobBag = newBag(daemon, kBob);
    // A process without the entitlement gets no key, no bag, no lock and no change, whoever runs it.
    gSessionUid = kAlice;
    assert(alice.wrap(0, blob) == kOK);
    for (Client *c : {&plain, &plainRoot}) {
        for (int64_t bag : {0, -2, -3, -6, -501}) assert(c->unwrap(bag, blob) == kDenied && c->wrap(bag, unused) == kDenied);
        for (uint32_t selector : {2u, 6u}) assert(c->call(selector, {}, 1, aliceBag) == kDenied);
        for (uint32_t selector : {3u, 4u, 5u, 8u, 12u, 13u, 32u}) assert(c->call(selector, {u64(-501), kAlice}) == kDenied);
        assert(c->unlock(-3, kAlicePassword) == kDenied && c->change(-3, kAlicePassword, kAliceNew) == kDenied && c->call(142, {}, 0, {}, 200) == kDenied);
    }
    // The bag daemon's entitlements count only for root's administrator.
    MockTask notAdministrator = gKeyStoreDaemon;
    notAdministrator.administrator = false;
    Client demoted(service, notAdministrator, 0);
    assert(demoted.call(2, {}, 1) == kDenied);
    // Bob's client does not reach Alice's bag or settings. Her password opens her account only.
    assert(bob.unwrap(-501, blob) == kDenied && alice.unwrap(-502, blob) == kDenied);
    assert(daemon.call(4, {u64(-502)}) == kOK && daemon.call(4, {u64(-501)}) == kOK);
    loadBag(daemon, kAlice, aliceBag);
    loadBag(daemon, kBob, bobBag);
    assert(login.unlock(-502, kAlicePassword) == kDenied && login.unlock(-3, kAlicePassword) == kOK);
    assert(alice.state(-3) == 4 && bob.state(-3) == 1 && alice.unwrap(0, blob) == kOK && bob.unwrap(0, blob) == kDenied);
    gSessionUid = kBob;
    assert(login.unlock(-3, kBobPassword) == kOK && login.call(8, {u64(-3)}) == kOK);
    assert(bob.state(-3) == 5 && alice.state(-3) == 4 && login.unlock(-501, "") == kOK && login.unlock(-502, "") == kDenied);
    assert(daemon.call(4, {u64(-502)}) == kOK && bob.unwrap(0, blob) == kDenied && alice.unwrap(0, blob) == kOK);
    Client aliceSettings(service, gPlain, kAlice), bobSettings(service, gPlain, kBob);
    assert(bobSettings.setDelay(-501, 300, kAlicePassword) == kDenied && bobSettings.setDelay(-3, 300, kAlicePassword) == kDenied);
    assert(aliceSettings.setDelay(-3, 300, kAlicePassword) == kOK && bobSettings.setDelay(-3, 5, kBobPassword) == kOK);
    assert(aliceSettings.delay(-3).first == 300 && bobSettings.delay(-3).first == 5 && !bobSettings.delay(-501).second);
    // Two daemons' staging bags are their own, and one that goes away leaves nothing.
    assert(daemon.call(2, {}, 1) == kOK && other.call(3, {1}, 0, {}, 64) == kIOReturnError && other.call(5, {1, kBob}) == kIOReturnError);
    daemon.close();
    assert(other.call(4, {1}) == kIOReturnError);
}

void records() {
    Service service;
    Client login(service, gLoginWindow, 0);
    assert(login.unlock(-(int64_t)kEmpty, "x") == kDenied && login.unlock(-(int64_t)kEmpty, "") == kOK);           // the empty password is a password
    assert(login.unlock(-(int64_t)kLong, std::string(200, 'L')) == kOK && login.unlock(-(int64_t)kLong, std::string(199, 'L')) == kDenied);
    for (uint32_t uid : {kNobody, kTwice, kBadRecord})
        for (const std::string &password : {std::string(), std::string("twice fixture"), kAlicePassword}) assert(login.unlock(-(int64_t)uid, password) == kDenied);
    // A record someone else owns or may write, and a directory read in pieces.
    MockFile &file = gVolume.files.at(kUsers + "bob.plist");
    file.uid = 502; assert(login.unlock(-502, kBobPassword) == kDenied);
    file.uid = 0; file.mode = 0660; assert(login.unlock(-502, kBobPassword) == kDenied);
    file.mode = 0600; gVolume.entriesPerRead = 1;
    assert(login.unlock(-502, kBobPassword) == kOK && login.unlock(-(int64_t)kTwice, "twice fixture") == kDenied);
    gVolume.entriesPerRead = 1000;
    // Every truncation and every single changed byte of a record is read within its bounds, and none of them lets a wrong one in.
    const std::vector<uint8_t> good = file.bytes;
    for (size_t n = 0; n < good.size(); ++n) {
        ShadowHash hash;
        file.bytes.assign(good.begin(), good.begin() + (long)n);
        assert(!native_aks_password_record(kBob, &hash));
        file.bytes = good;
        file.bytes[n] ^= 0xff;
        native_aks_password_record(kBob, &hash);
    }
    file.bytes = good;
    assert(!gVolume.opened);
}

// secd deletes an item when unwrap answers 0xe00002bc (SecKeybagSupport.c, SecItemDb.c): only a blob that does not verify may.
void answers() {
    Service service;
    Client secd(service, gSecd, kAlice);
    std::vector<uint8_t> blob;
    assert(secd.wrap(0, blob) == kOK);
    const std::vector<uint8_t> id = std::exchange(gChipId.bytes, {});
    assert(secd.unwrap(0, blob) == kIOReturnNotReady && secd.wrap(0, blob) == kIOReturnNotReady);
    gChipId.bytes = std::vector<uint8_t>(8, 0);
    assert(secd.unwrap(0, blob) == kIOReturnNotReady);
    gChipId.bytes = id;
    assert(secd.unwrap(0, blob) == kOK);
    blob[9] ^= 1;
    assert(secd.unwrap(0, blob) == kIOReturnError);
}

// Clients of two accounts at once, with timers firing: for ThreadSanitizer, and no answer may be another account's.
void together() {
    Service service;
    std::vector<std::thread> threads;
    std::atomic<bool> stop{false};
    std::thread clock([&] { while (!stop) { pass(1); std::this_thread::yield(); } });
    for (uint32_t uid : {kAlice, kBob, kAlice, kBob}) threads.emplace_back([&service, uid] {
        gSessionUid = uid;
        const std::string password = uid == kAlice ? kAlicePassword : kBobPassword, wrong = uid == kAlice ? kBobPassword : kAlicePassword;
        for (int i = 0; i < 25; ++i) {
            Client secd(service, gSecd, uid), login(service, gLoginWindow, 0), daemon(service, gKeyStoreDaemon, 0);
            std::vector<uint8_t> blob;
            assert(secd.wrap(0, blob) == kOK && secd.unwrap(0, blob) == kOK);
            assert(login.setDelay(-3, i % 2 ? 5 : 60, "") == kOK && login.unlock(-3, password) == kOK && login.call(8, {u64(-3)}) == kOK);
            assert(login.unlock(-3, wrong) == kDenied && daemon.call(2, {}, 1) == kOK && daemon.call(5, {1, uid}) == kOK);
            (void)secd.state(-3);
        }
    });
    for (std::thread &t : threads) t.join();
    stop = true;
    clock.join();
}
}  // namespace

int main(int argc, char **argv) {
    assert(argc == 3);
    gDirectory = argv[2];
    accounts();
    const std::string phase = argv[1];
    if (phase == "first") {
        firstBoot();
        writeFile("alice.delay", gVolume.files.at(kDelay + "501").bytes);
    } else if (phase == "restart") {
        secondBoot();
    } else if (phase == "threads") {
        together();
    } else {
        const std::map<std::string, std::function<void()>> parts{{"interrupted", interruptedSave}, {"isolation", isolation}, {"records", records}, {"answers", answers}};
        parts.at(phase)();
    }
    assert(!gVolume.opened && !gAllocated && gCalls.empty());   // every file closed, every allocation, lock and timer returned
    for (const std::string &secret : {kAlicePassword, kAliceNew, kBobPassword}) assert(gLog.find(secret) == std::string::npos);
    puts(("PASS: " + phase).c_str());
}
