// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The made-up accounts, tasks and libaks-shaped calls of the tests that run the real driver with the real board file code.
#pragma once
#include "KeyStoreHost.h"
#include "NativeKeyStoreEvents.cpp"
#include "PianoKeyStore.cpp"
#include <fstream>
#include <functional>
#include <iterator>
#include <thread>

namespace {
constexpr uint32_t kAlice = 501, kBob = 502, kEmpty = 503, kLong = 504, kNobody = 505, kTwice = 506, kBadRecord = 507;
constexpr IOReturn kDenied = kIOReturnNotPermitted, kOK = kIOReturnSuccess;
const std::string kUsers = "/private/var/db/dslocal/nodes/Default/users/", kDelay = "/private/var/db/piano-keystore-lock-delay.";
const std::string kAlicePassword = "alice fixture one", kAliceNew = "alice fixture two", kBobPassword = "bob fixture";
std::string gDirectory;

uint64_t u64(int64_t v) { return (uint64_t)v; }
std::vector<uint8_t> readFile(const std::string &name) {
    std::ifstream in(gDirectory + "/" + name, std::ios::binary);
    assert(in.good());
    return {std::istreambuf_iterator<char>(in), {}};
}
void writeFile(const std::string &name, const std::vector<uint8_t> &bytes) {
    std::ofstream(gDirectory + "/" + name, std::ios::binary).write((const char *)bytes.data(), (std::streamsize)bytes.size());
}
void record(const std::string &user, const std::string &from) { gVolume.files[kUsers + user + ".plist"] = {readFile(from), 0, 0600, false}; }
void accounts() {
    gVolume.files[kUsers.substr(0, kUsers.size() - 1)] = {{}, 0, 0700, true};
    record("alice", "alice.plist");
    record("bob", "bob.plist");
    record("empty", "empty.plist");
    record("long", "long.plist");
    record("twice", "twice.plist");
    record("again", "twice.plist");         // the same uid on two records
    record("bad", "bad.plist");             // cut short
    record("_service", "alice.plist");      // service accounts are not looked at
    gVolume.files[kUsers + "note.txt"] = {{1, 2, 3}, 0, 0600, false};
    gChipId.bytes = {1, 2, 3, 4, 5, 6, 7, 8};
    gSecretTexts = {kAlicePassword, kAliceNew, kBobPassword};
}

MockTask gSecd{{"com.apple.keystore.access-keychain-keys"}, false};
MockTask gLoginWindow{{"com.apple.keystore.device", "com.apple.keystore.config.set"}, false};
MockTask gKeyStoreDaemon{{"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid", "com.apple.keystore.device",
                          "com.apple.keystore.access-keychain-keys"}, true};
MockTask gPlain{};

struct Client {
    IOUserClient *client = nullptr;
    std::vector<uint8_t> out;      // the last call's struct output
    std::vector<uint64_t> scalars; // and its scalars
    Client(IOService &service, MockTask &task, uint32_t uid) {
        gCallerUid = uid;
        assert(service.newUserClient(&task, &task, 0, &client) == kOK && client);
        gCallerUid = 0;
        assert(call(0) == kOK);
    }
    ~Client() { if (client) close(); }
    void close() { client->clientClose(); client->release(); client = nullptr; }
    IOReturn call(uint32_t selector, std::vector<uint64_t> in = {}, uint32_t scalarsOut = 0, std::vector<uint8_t> data = {}, uint32_t room = 0) {
        out.assign(room, 0xa5);
        scalars.assign(scalarsOut, 0xa5a5);
        IOExternalMethodArguments args{in.data(), (uint32_t)in.size(), scalarsOut ? scalars.data() : nullptr, scalarsOut,
                                       room ? out.data() : nullptr, room, nullptr, 0, data.empty() ? nullptr : data.data(), (uint32_t)data.size()};
        const IOReturn rc = client->externalMethod(selector, &args);
        if (rc == kOK) out.resize(args.structureOutputSize);
        else for (uint8_t byte : out) assert(byte == 0xa5);   // a refusal leaves nothing behind
        return rc;
    }
    IOReturn wrap(int64_t bag, std::vector<uint8_t> &blob) {
        std::vector<uint8_t> key(40);
        for (size_t i = 0; i < key.size(); ++i) key[i] = (uint8_t)i;
        const IOReturn rc = call(10, {u64(bag), 7}, 1, key, 64);
        if (rc == kOK) blob = out;
        return rc;
    }
    IOReturn unwrap(int64_t bag, const std::vector<uint8_t> &blob) {
        const IOReturn rc = call(11, {u64(bag), 7}, 0, blob, 64);
        if (rc == kOK) { assert(out.size() == 40); for (size_t i = 0; i < 40; ++i) assert(out[i] == i); }
        return rc;
    }
    IOReturn unlock(int64_t bag, const std::string &password, uint64_t context = 0) {
        return call(9, {u64(bag), password.empty() ? 0 : (uint64_t)(uintptr_t)password.data(), password.size(), context});
    }
    // aks_verify_password's request, packed as libaks packs it.
    static std::string packed(const std::vector<std::string> &items) {
        const auto word = [](size_t v) { return std::string{(char)v, (char)(v >> 8), (char)(v >> 16), (char)(v >> 24)}; };
        std::string s = word(items.size());
        for (const std::string &item : items) s += word(item.size()) + item + std::string(-item.size() & 3, '\0');
        return s;
    }
    IOReturn verifyPacked(int64_t bag, const std::string &request, uint64_t isContext = 0, uint64_t memento = 0) {
        return call(42, {u64(bag), memento, (uint64_t)(uintptr_t)request.data(), request.size(), isContext});
    }
    IOReturn verify(int64_t bag, const std::string &password, const std::string &context = "", uint64_t isContext = 0) {
        return verifyPacked(bag, packed({password, context}), isContext);
    }
    IOReturn change(int64_t bag, const std::string &before, const std::string &after) {
        return call(15, {u64(bag), 0, 0, (uint64_t)(uintptr_t)before.data(), before.size(), (uint64_t)(uintptr_t)after.data(), after.size(), 0, 0, 0, 0}, 1);
    }
    uint64_t state(int64_t bag) { assert(call(7, {u64(bag)}, 1) == kOK); return scalars[0]; }   // 1 locked, 4 unlocked since boot
    int64_t field(int64_t bag, const std::string &key) {
        assert(call(35, {u64(bag)}, 0, {}, 200) == kOK);
        for (size_t at = 2; at < out.size(); at += 2 + out[at + 1]) {
            const uint8_t *entry = &out[at] + 2;
            if (std::string((const char *)entry + 2, entry[1]) != key) continue;
            const uint8_t *value = entry + 2 + entry[1];
            int64_t v = (int8_t)value[2];
            for (size_t i = 1; i < value[1]; ++i) v = v * 256 + value[2 + i];
            return v;
        }
        assert(!"key present");
        return 0;
    }
    // MKBDeviceSetGracePeriod's request, written here independently of the driver's reader.
    IOReturn setDelay(int64_t bag, uint32_t seconds, const std::string &password, const std::string &extra = "", const std::string &value = "x") {
        std::string body = item("gp", 2, number(seconds));
        if (!password.empty()) body += item("p", 4, password);
        if (!extra.empty()) body += item(extra, 4, value);
        const std::string der = tlv(0x31, body);
        return call(30, {u64(bag), (uint64_t)(uintptr_t)der.data(), der.size()});
    }
    // {delay, whether it is reported as set}
    std::pair<int64_t, bool> delay(int64_t bag) {
        assert(call(31, {u64(bag)}, 0, {}, 64) == kOK);
        const std::string reply((const char *)out.data(), out.size());
        for (int64_t seconds : {0, 5, 60, 300, 900, 3600, 0x7fffffff}) {
            if (reply == tlv(0x31, item("gp", 2, number((uint32_t)seconds)))) return {seconds, false};
            if (reply == tlv(0x31, item("cf", 2, number(1)) + item("gp", 2, number((uint32_t)seconds)))) return {seconds, true};
        }
        assert(!"a known configuration");
        return {};
    }
    static std::string tlv(int tag, const std::string &body) {
        assert(body.size() < 0x10000);
        std::string head(1, (char)tag);
        if (body.size() > 0xff) { head += '\x82'; head += (char)(body.size() >> 8); }
        else if (body.size() > 0x7f) head += '\x81';
        return head + (char)body.size() + body;
    }
    static std::string item(const std::string &key, int tag, const std::string &value) { return tlv(0x30, tlv(0x0c, key) + tlv(tag, value)); }
    static std::string number(uint32_t v) {
        std::string s;
        do { s.insert(s.begin(), (char)v); v >>= 8; } while (v);
        if (s[0] & 0x80) s.insert(s.begin(), '\0');
        return s;
    }
};
struct Service {
    AppleKeyStore *object = new AppleKeyStore;
    Service() { assert(object->init() && object->start(nullptr)); }
    ~Service() { object->release(); }
    operator IOService &() { return *object; }
    std::vector<UInt32> announced() {
        std::lock_guard<std::mutex> guard(object->messageMutex);
        return std::exchange(object->messages, {});
    }
};
using Messages = std::vector<UInt32>;
constexpr UInt32 kChanged = 0xe3ffd00d, kFirst = 0xe3ffd00f;

// What applekeystored does for an account at login: create and save, or load, then name the account.
[[maybe_unused]] std::vector<uint8_t> newBag(Client &daemon, uint32_t uid) {
    assert(daemon.call(14, {uid}, 1) == kIOReturnNotFound);
    assert(daemon.call(2, {}, 1) == kOK && daemon.scalars[0] == 1);
    assert(daemon.call(5, {1, uid}) == kOK);
    assert(daemon.call(3, {u64(-(int64_t)uid)}, 0, {}, 64) == kOK);
    std::vector<uint8_t> bag = daemon.out;
    assert(daemon.call(4, {1}) == kOK && daemon.call(4, {1}) == kIOReturnError);
    assert(daemon.call(14, {uid}, 1) == kOK && daemon.scalars[0] == u64(-(int64_t)uid));
    return bag;
}
[[maybe_unused]] void loadBag(Client &daemon, uint32_t uid, const std::vector<uint8_t> &bag) {
    assert(daemon.call(6, {}, 1, bag) == kOK && daemon.scalars[0] == 1);
    assert(daemon.call(5, {1, uid}) == kOK && daemon.call(4, {1}) == kOK);
}
}  // namespace
