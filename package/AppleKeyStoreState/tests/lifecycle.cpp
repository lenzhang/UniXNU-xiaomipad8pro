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

// The fingerprint driver's side (KeyStoreFinger.h): what a matched finger opens, and when only the password does.
void finger() {
    Service service;
    Client login(service, gLoginWindow, 0), secd(service, gSecd, kAlice), plain(service, gPlain, kAlice), dialog(service, gPlain, kAlice);
    MockCredentialManager &acm = gCredentialManager;
    gSessionUid = kAlice;
    const std::string matched = "a finger matched", typed = "a password typed", nothing = "nothing in there";
    const auto bytes = [](const std::string &context) { return (const uint8_t *)context.data(); };
    acm.contexts[matched] = {{3, ""}};
    acm.contexts[typed] = {{1, ""}, {7, kAlicePassword}};
    acm.contexts[nothing] = {};
    constexpr uint32_t kPassword = PIANO_AKS_FINGER_NEEDS_PASSWORD, kOut = PIANO_AKS_FINGER_LOCKED_OUT;

    // Before the first password of this start no finger opens anything, whoever asks.
    assert(piano_aks_finger_state(kAlice) == kPassword && piano_aks_finger_matched(kAlice, true, bytes(matched)) == kDenied);
    assert(login.unlock(-3, matched, 1) == kDenied && secd.state(-3) == 1 && service.announced().empty());
    assert(login.unlock(-3, kAlicePassword) == kOK && piano_aks_finger_state(kAlice) == 0);
    assert(login.call(8, {u64(-3)}) == kOK && secd.state(-3) == 5);

    // After it: a context with a match is not enough by itself, the driver has to have reported the match, and for the screen.
    assert(login.unlock(-3, matched, 1) == kDenied && piano_aks_finger_matched(kAlice, false, bytes(matched)) == kOK);
    assert(login.unlock(-3, matched, 1) == kDenied && secd.state(-3) == 5);
    for (const std::string &context : {typed, nothing}) assert(piano_aks_finger_matched(kAlice, true, bytes(context)) == kDenied);
    assert(secd.state(-3) == 5 && piano_aks_finger_matched(kAlice, true, bytes(matched)) == kOK && secd.state(-3) == 4);
    for (const std::string &context : {typed, nothing, matched + "x", std::string("short")}) assert(login.unlock(-3, context, 1) != kOK);
    assert(login.unlock(-3, matched, 1) == kOK && login.unlock(-501, matched, 1) == kOK && login.unlock(-502, matched, 1) == kDenied);
    assert(plain.unlock(-3, matched, 1) == kDenied);

    // It ends with the next lock and after half a minute.
    assert(login.call(32, {u64(-3)}) == kOK && login.unlock(-3, matched, 1) == kDenied && secd.state(-3) == 5);
    assert(piano_aks_finger_matched(kAlice, true, bytes(matched)) == kOK);
    pass(29);
    assert(login.unlock(-3, matched, 1) == kOK);
    pass(2, true);
    assert(login.unlock(-3, matched, 1) == kDenied);

    // Every lock ends it, each well within the half minute: one with a delay, from the request on, and the bag's.
    const auto touch = [&] { assert(piano_aks_finger_matched(kAlice, true, bytes(matched)) == kOK && secd.state(-3) == 4); };
    Client daemon(service, gKeyStoreDaemon, 0);
    assert(daemon.call(2, {}, 1) == kOK && daemon.call(5, {1, kAlice}) == kOK && login.setDelay(-3, 5, "") == kOK);
    touch();
    assert(login.call(8, {u64(-3)}) == kOK && login.unlock(-3, matched, 1) == kDenied);
    pass(6);
    assert(secd.state(-3) == 5 && login.unlock(-3, matched, 1) == kDenied && secd.state(-3) == 5);
    touch();
    assert(login.setDelay(-3, 0x7fffffff, "") == kOK && login.call(8, {u64(-3)}) == kOK && login.unlock(-3, matched, 1) == kOK);   // no lock at all
    for (uint32_t closes : {13u, 4u}) {
        std::vector<uint8_t> blob;
        touch();
        assert(daemon.call(closes, {u64(-501)}) == kOK && login.unlock(-3, matched, 1) == kDenied && secd.wrap(0, blob) == kDenied);
    }

    // A lock in the same moment, from another processor: whichever comes second counts, and a lock after the check is never undone.
    const auto lock = [&] { assert(login.call(32, {u64(-3)}) == kOK); };
    touch();
    gNextUnlock = lock;
    (void)login.unlock(-3, matched, 1);
    assert(!gNextUnlock && secd.state(-3) == 5);
    gNextUnlock = lock;
    (void)piano_aks_finger_matched(kAlice, true, bytes(matched));
    assert(!gNextUnlock && secd.state(-3) == 5 && login.unlock(-3, matched, 1) == kDenied);
    touch();

    // Five wrong fingers in a row, then the password. A right one in between starts the count again.
    for (uint32_t n = 1; n < 5; ++n) assert(piano_aks_finger_missed(kAlice) == n);
    assert(piano_aks_finger_matched(kAlice, false, bytes(matched)) == kOK && piano_aks_finger_state(kAlice) == 0);
    for (uint32_t n = 1; n < 5; ++n) assert(piano_aks_finger_missed(kAlice) == n);
    assert(piano_aks_finger_missed(kAlice) == (kOut | 5) && piano_aks_finger_missed(kAlice) == (kOut | 5));
    assert(piano_aks_finger_matched(kAlice, true, bytes(matched)) == kDenied && piano_aks_finger_matched(kAlice, false, bytes(matched)) == kDenied);
    assert(dialog.verify(-3, "wrong") != kOK && piano_aks_finger_state(kAlice) == (kOut | 5));
    assert(dialog.verify(-3, kAlicePassword) == kOK && piano_aks_finger_state(kAlice) == 0);
    while (!(piano_aks_finger_missed(kAlice) & kOut)) {}
    assert(login.call(32, {u64(-3)}) == kOK && login.unlock(-3, kAlicePassword) == kOK && piano_aks_finger_state(kAlice) == 0);

    // Accounts are apart, and what is no account's number has nothing.
    assert(piano_aks_finger_state(kBob) == kPassword && piano_aks_finger_missed(kBob) == (kPassword | 1) && piano_aks_finger_state(kAlice) == 0);
    assert(piano_aks_finger_matched(kBob, true, bytes(matched)) == kDenied && secd.state(-502) != 4);
    for (uint32_t uid : {0u, 88u, 0xffffffffu}) {
        assert(piano_aks_finger_state(uid) == kPassword && piano_aks_finger_missed(uid) == kPassword);
        assert(piano_aks_finger_matched(uid, true, bytes(matched)) == kIOReturnBadArgument);
    }
    acm.contexts.clear();
}

// aks_verify_password (42): is this the account's password. The dialogs send it inside a credential-manager context.
void verify() {
    constexpr IOReturn kWrong = (IOReturn)0xe00002ce, kBad = kIOReturnBadArgument, kUnknown = kIOReturnNotFound;
    const std::string typed = "the typed secret", request = "the dialog's own", other = "no such context.";
    Service service;
    MockTask gDialog{{"com.apple.keystore.device", "com.apple.keystore.device.verify"}, false};
    Client dialog(service, gDialog, 0), alice(service, gPlain, kAlice), bob(service, gPlain, kBob), root(service, gPlain, 0);
    MockCredentialManager &acm = gCredentialManager;
    gSessionUid = kAlice;

    // Right, wrong, empty and over-long passwords, without a context. The five scalars or, without the last one, four.
    for (int64_t bag : {-3, -501}) {
        assert(alice.verify(bag, kAlicePassword) == kOK && dialog.verify(bag, kAlicePassword) == kOK);
        for (const std::string &wrong : {kBobPassword, std::string(), kAlicePassword + "x", kAlicePassword.substr(1), std::string(1024, 'x')})
            assert(alice.verify(bag, wrong) == kWrong);
        for (size_t n : {1025, 1040, 5000}) assert(alice.verify(bag, std::string(n, 'x')) == kBad);
    }
    const std::string plain = Client::packed({kAlicePassword, ""});
    const uint64_t at = (uint64_t)(uintptr_t)plain.data();
    assert(alice.call(42, {u64(-3), 0, at, plain.size()}) == kOK);
    // The empty password is one account's, and a long one another's.
    assert(dialog.verify(-(int64_t)kEmpty, "") == kOK && dialog.verify(-(int64_t)kEmpty, "x") == kWrong);
    assert(dialog.verify(-(int64_t)kLong, std::string(200, 'L')) == kOK && dialog.verify(-(int64_t)kLong, std::string(199, 'L')) == kWrong);
    // Nothing was unlocked, announced or asked of the credential manager.
    Client secd(service, gSecd, kAlice);
    assert(secd.state(-3) == 1 && service.announced().empty() && acm.calls.empty());

    // Another account's password needs the entitlement, right or wrong; so does any for root's processes.
    for (const std::string &password : {kAlicePassword, kBobPassword}) {
        assert(bob.verify(-501, password) == kDenied && alice.verify(-502, password) == kDenied && root.verify(-501, password) == kDenied);
        assert(root.verify(-3, password) == kDenied && bob.verify(-3, password) == kDenied);   // -3 is the session's account, here Alice
    }
    assert(bob.verify(-502, kBobPassword) == kOK && dialog.verify(-502, kBobPassword) == kOK && dialog.verify(-502, kAlicePassword) == kWrong);
    // com.apple.keystore.device.verify alone is enough to ask, about any account, and for nothing else.
    MockTask gVerifier{{"com.apple.keystore.device.verify"}, false};
    Client verifier(service, gVerifier, kBob);
    assert(verifier.verify(-501, kAlicePassword) == kOK && verifier.verify(-3, kAlicePassword) == kOK && verifier.verify(-501, kBobPassword) == kWrong);
    assert(verifier.verify(-502, kBobPassword) == kOK && verifier.verify(-(int64_t)kNobody, "x") == kUnknown);
    assert(verifier.unlock(-501, kAlicePassword) == kDenied && verifier.unlock(-3, kAlicePassword) == kDenied);
    assert(verifier.call(8, {u64(-3)}) == kDenied && verifier.setDelay(-3, 5, kAlicePassword) == kDenied);
    std::vector<uint8_t> none;
    assert(verifier.wrap(0, none) != kOK && secd.state(-3) == 1 && service.announced().empty() && acm.calls.empty());
    // No such account, a handle that names none, and no usable record. A memento is never there.
    for (int64_t bag : {-(int64_t)kNobody, -(int64_t)kTwice, -(int64_t)kBadRecord, int64_t(77), int64_t(0)}) assert(dialog.verify(bag, "twice fixture") == kUnknown);
    gSessionUid = 0;
    assert(dialog.verify(-3, kAlicePassword) == kUnknown && root.verify(-3, "") == kDenied);
    gSessionUid = kAlice;
    assert(alice.verifyPacked(-3, plain, 0, 1) == kUnknown);

    // Damaged requests: every truncation that loses a byte of an item, wrong counts, lengths beyond the end, other scalars.
    for (size_t n = 0; n < plain.size(); ++n) assert(alice.verifyPacked(-3, plain.substr(0, n)) == kBad);
    for (const std::string &bad : {Client::packed({}), Client::packed({kAlicePassword}), Client::packed({kAlicePassword, "", ""}),
                                   Client::packed({kAlicePassword, "four"}), Client::packed({kAlicePassword, request + "x"})})
        assert(alice.verifyPacked(-3, bad) == kBad);
    for (size_t field : {size_t(4), plain.size() - 4}) for (uint32_t length : {16u, 1u << 5, 1u << 31, 0xfffffffdu, 0xffffffffu}) {
        std::string bad = plain;
        memcpy(bad.data() + field, &length, 4);
        assert(alice.verifyPacked(-3, bad) == kBad);
    }
    assert(alice.call(42) == kBad && alice.call(42, {u64(-3)}) == kBad && alice.call(42, {u64(-3), 0, at, plain.size(), 0, 0}) == kBad);
    assert(alice.call(42, {u64(-3), 0, at, plain.size(), 0}, 1) == kBad && alice.call(42, {u64(-3), 0, at, 1ull << 32 | plain.size(), 0}) == kBad);
    gCopyFails = true;
    assert(alice.verify(-3, kAlicePassword) == kBad);
    gCopyFails = false;
    assert(acm.calls.empty());

    // The credential goes into the context that is named, only for the right password: validated, for the keybag selector 23 reports.
    const auto word = [](uint32_t v) { return std::string{(char)v, (char)(v >> 8), (char)(v >> 16), (char)(v >> 24)}; };
    const auto text = [](const std::vector<uint8_t> &v) { return std::string(v.begin(), v.end()); };
    assert(alice.verify(-3, "wrong", request) == kWrong && acm.calls.empty() && alice.verify(-3, kAlicePassword, request) == kOK);
    assert(acm.calls.size() == 1 && alice.call(23, {u64(-3)}, 0, {}, 16) == kOK);
    const std::string credential = "DRCS" + std::string("\x05\0\0\x02", 4) + request + word(1) + word(1) + word(0) + word(0xffffffff) +
                                   std::string(12, '\0') + word(28) + word(2) + word(0) + word(0) + text(alice.out) + word(1);
    assert(text(acm.calls[0].command) == credential);

    // The dialogs: the password lies in a context, as extractable data or as "secure" data; the credential goes into another one.
    const auto get = [&](uint32_t type) { return "DRCS" + std::string("\x29\0\0\x02", 4) + typed + word(type) + std::string(5, '\0'); };
    for (uint32_t type : {7u, 5u}) {
        acm.contexts[typed] = {{type, kAlicePassword}};
        acm.calls.clear();
        assert(dialog.verify(-501, typed, request, 1) == kOK);
        assert(acm.calls.size() == (type == 7 ? 2 : 3) && text(acm.calls[0].command) == get(7) && text(acm.calls.back().command) == credential);
        assert(type == 7 || text(acm.calls[1].command) == get(5));
        assert(text(acm.calls[0].context) == word((uint32_t)-2) + std::string(8, '\0') + "\x29" + std::string(19, '\0'));
        acm.calls.clear();
        assert(dialog.verify(-501, typed, "", 1) == kOK && dialog.verify(-502, typed, request, 1) == kWrong);
        for (const AcmCall &call : acm.calls) assert(call.command[4] == 0x29);
    }
    // A password as long as the context allows, and none at all: the empty one.
    acm.contexts[typed] = {{7, std::string(256, 'x')}};
    assert(dialog.verify(-501, typed, request, 1) == kWrong);
    acm.contexts[typed] = {};
    assert(dialog.verify(-501, typed, request, 1) == kWrong && dialog.verify(-(int64_t)kEmpty, typed, request, 1) == kOK);
    // The handle is no password, and a password is no handle.
    acm.contexts[typed] = {{7, kAlicePassword}};
    assert(dialog.verify(-501, typed, request) == kWrong && dialog.verify(-501, kAlicePassword, request, 1) == kBad && dialog.verify(-501, "", request, 1) == kBad);
    // What the credential manager refuses is neither a right nor a wrong password.
    assert(dialog.verify(-501, other, request, 1) == kIOReturnError);
    for (size_t n : {1, 2}) {
        acm.calls.clear();
        acm.failsAt = n;
        assert(dialog.verify(-501, typed, request, 1) == kIOReturnError && acm.calls.size() == n);
    }
    acm.failsAt = 0;
    acm.present = false;
    assert(dialog.verify(-501, typed, request, 1) == kIOReturnError && alice.verify(-3, kAlicePassword, request) == kIOReturnError);
    assert(alice.verify(-3, kAlicePassword) == kOK && acm.references == 1);
    acm.present = true;

    // A changed password counts at once; repeated wrong ones do not lock the right one out. The account's keys may be open or closed.
    record("alice", "alice-new.plist");
    for (int i = 0; i < 20; ++i) assert(dialog.verify(-501, typed, request, 1) == kWrong);
    acm.contexts[typed] = {{7, kAliceNew}};
    assert(dialog.verify(-501, typed, request, 1) == kOK && alice.verify(-3, kAliceNew) == kOK && alice.verify(-3, kAlicePassword) == kWrong);
    Client login(service, gLoginWindow, 0);
    assert(login.unlock(-3, kAliceNew) == kOK && secd.state(-3) == 4 && dialog.verify(-501, "wrong") == kWrong && secd.state(-3) == 4);
    acm.calls.clear();
    acm.contexts.clear();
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
        const std::map<std::string, std::function<void()>> parts{{"interrupted", interruptedSave}, {"isolation", isolation}, {"records", records}, {"answers", answers},
                                                                         {"verify", verify}, {"finger", finger}};
        parts.at(phase)();
    }
    assert(!gVolume.opened && !gAllocated && gCalls.empty());   // every file closed, every allocation, lock and timer returned
    for (const std::string &secret : {kAlicePassword, kAliceNew, kBobPassword}) assert(gLog.find(secret) == std::string::npos);
    puts(("PASS: " + phase).c_str());
}
