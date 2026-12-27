// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Reference keys of two made-up accounts through the real driver, its real board file code and the system's own corecrypto: create, use,
// reclass, delete, a restart, a locked account, damaged keys, everything only a Secure Enclave could do, and the installation's secret.
// The cases follow onepluspad-2pro-macos's tests/keystore.cpp (UPSTREAM).
#include "KeyStoreClients.h"
#include "peer.h"
#include <algorithm>

namespace {
constexpr IOReturn kNoSuchMode = (IOReturn)0xe00002e6, kBad = kIOReturnBadArgument, kDamaged = kIOReturnError;
const std::string kSecret = "/private/var/db/piano-keystore-secret";
MockTask gCryptoTokenKit{{"com.apple.keystore.access-keychain-keys", "com.apple.keystore.sik.access"}, false};
MockTask gIdentityServices{{"com.apple.keystore.sik.access"}, false};

using Entry = std::pair<std::string, std::string>;   // a name and its encoded value
std::string dictionary(const std::vector<Entry> &entries) {
    std::vector<std::string> parts;
    for (const auto &[name, value] : entries) parts.push_back(Client::tlv(0x30, Client::tlv(0x0c, name) + value));
    std::sort(parts.begin(), parts.end());
    std::string body;
    for (const std::string &part : parts) body += part;
    return Client::tlv(0x31, body);
}
std::string integer(uint32_t v) { return Client::tlv(2, Client::number(v)); }
std::string octets(const std::string &s) { return Client::tlv(4, s); }
std::string octets(const Octets &b) { return octets(std::string(b.begin(), b.end())); }
Octets bytes(const std::string &s) { return {s.begin(), s.end()}; }
const std::string kYes("\x01\x01\x01", 3), kNo("\x01\x01\x00", 3);
// The access control SecAccessControlCreateWithFlags() makes for private key use alone.
const std::string kUse = dictionary({{"acl", dictionary({{"osgn", kYes}, {"ock", kYes}, {"okd", kYes}, {"oa", kYes}, {"odel", kYes}})}});

// A dictionary's entries, read here independently of the driver, in the order they came.
std::string content(const std::string &tlv, size_t *whole = nullptr) {
    const auto b = [&](size_t i) { return (size_t)(uint8_t)tlv.at(i); };
    const size_t head = b(1) < 0x80 ? 2 : b(1) == 0x81 ? 3 : 4, n = head == 2 ? b(1) : head == 3 ? b(2) : b(2) << 8 | b(3);
    if (whole) *whole = head + n; else assert(tlv.size() == head + n);
    return tlv.substr(head, n);
}
std::vector<Entry> entries(const std::string &set) {
    assert(set.at(0) == 0x31);
    std::vector<Entry> all;
    std::vector<std::string> order;
    for (std::string rest = content(set); !rest.empty();) {
        size_t n = 0, name = 0;
        const std::string pair = content(rest, &n), key = content(pair, &name);
        assert(rest[0] == 0x30 && pair[0] == 0x0c);
        all.emplace_back(key, pair.substr(name));
        order.push_back(rest.substr(0, n));
        rest = rest.substr(n);
    }
    assert(std::is_sorted(order.begin(), order.end()));   // DER's order
    return all;
}
std::string value(const std::string &set, const std::string &name) {
    for (const auto &[key, v] : entries(set)) if (key == name) return v;
    return {};
}
Octets publicKey(const std::string &blob) { return bytes(content(value(value(blob, "rk"), "pub"))); }

struct Keys : Client {
    using Client::Client;
    std::string reply;
    IOReturn ask(int64_t bag, const std::string &operation, std::vector<Entry> request, uint32_t room = 16384) {
        request.emplace_back("o", Client::tlv(0x0c, operation));
        return raw(bag, dictionary(request), room);
    }
    IOReturn raw(int64_t bag, const std::string &request, uint32_t room = 16384) {
        const IOReturn rc = call(43, {u64(bag)}, 0, bytes(request), room);
        reply = rc == kOK ? std::string(out.begin(), out.end()) : std::string();
        return rc;
    }
    IOReturn create(int64_t bag, uint32_t type, std::string &blob, uint32_t keyClass = 7, const std::string &external = kUse) {
        std::vector<Entry> request{{"kt", integer(type)}, {"bc", integer(keyClass)}};
        if (!external.empty()) request.emplace_back("ed", external);
        const IOReturn rc = ask(bag, "oc", request);
        if (rc == kOK) blob = reply;
        return rc;
    }
    IOReturn validate(int64_t bag, const std::string &blob) { const IOReturn rc = ask(bag, "ovk", {{"rk", blob}}); assert(reply.empty()); return rc; }
    IOReturn sign(int64_t bag, const std::string &blob, const Octets &digest) {
        const IOReturn rc = ask(bag, "osgn", {{"rk", blob}, {"d", octets(digest)}});
        if (rc != kOK) return rc;
        const Octets signature = bytes(content(reply)), key = publicKey(blob);
        assert(reply[0] == 4 && peerVerifies(key, digest, signature));
        Octets other = digest;
        other[0] ^= 1;
        assert(!peerVerifies(key, other, signature));
        return kOK;
    }
};
const Octets kDigest(32, 0x5a);
void save(const std::string &name, const std::string &blob) { writeFile(name, bytes(blob)); }
std::string load(const std::string &name) { const Octets b = readFile(name); return {b.begin(), b.end()}; }

// Every kind of key from its making to its deletion.
void lifecycle() {
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice), identity(service, gIdentityServices, kAlice);
    std::string blob, changed;
    for (uint32_t type : {4u, 5u, 7u, 8u}) {
        const size_t prime = type < 6 ? 32 : 48;
        assert(alice.create(-3, type, blob) == kOK);
        const std::string rk = value(blob, "rk");
        assert(value(blob, "ed") == kUse && value(rk, "kt") == integer(type) && value(rk, "bc") == integer(7) && value(rk, "kv") == integer(1));
        assert(entries(rk).size() == 6 && content(value(rk, "kid")).size() == 16 && publicKey(blob).size() == 1 + 2 * prime);
        for (int64_t bag : {0, -2, -3, -501}) assert(alice.validate(bag, blob) == kOK && alice.sign(bag, blob, kDigest) == kOK);
        for (size_t n : {1, 20, 48, 64, 128}) assert(alice.sign(0, blob, Octets(n, 7)) == kOK);
        assert(identity.sign(-2, blob, kDigest) == kOK);
        // A shared secret with an application's own key, given whole, compressed or as x alone.
        for (int round = 0; round < 4; ++round) {
            Octets peer, secret;
            assert(peerAgrees(publicKey(blob), peer, secret));
            const std::string whole(peer.begin(), peer.end()), x = whole.substr(1, prime);
            for (const std::string &form : {whole, std::string(1, peer.back() & 1 ? '\3' : '\2') + x, x})
                assert(alice.ask(0, "ock", {{"rk", blob}, {"pub", octets(form)}}) == kOK && alice.reply == octets(secret));
        }
        assert(alice.ask(0, "ock", {{"rk", blob}, {"pub", octets("abc")}}) == kBad && alice.ask(0, "ock", {{"rk", blob}}) == kBad);
        assert(alice.ask(0, "ock", {{"rk", blob}, {"pub", octets("\4" + std::string(2 * prime, '\0'))}}) == kDamaged);   // not on the curve
        assert(alice.sign(0, blob, {}) == kBad && alice.sign(0, blob, Octets(129)) == kBad && alice.ask(0, "osgn", {{"rk", blob}}) == kBad);
        for (const char *kem : {"okd", "oke"}) assert(alice.ask(0, kem, {{"rk", blob}, {"d", octets("x")}, {"pub", octets("x")}}) == kDamaged);
        // Another class, the same key.
        assert(alice.ask(0, "oskc", {{"rk", blob}, {"bc", integer(8)}}) == kOK);
        changed = alice.reply;
        assert(publicKey(changed) == publicKey(blob) && value(value(changed, "rk"), "bc") == integer(8) && value(changed, "ed") == kUse);
        assert(alice.sign(0, changed, kDigest) == kOK && alice.ask(0, "oskc", {{"rk", blob}}) == kBad);
        assert(alice.ask(0, "odel", {{"rk", changed}}) == kOK && alice.reply.empty());
    }
    const struct { uint32_t type; size_t publicBytes, sealedBytes; } kems[] = {{9, 1184, 1088}, {10, 1568, 1568}, {13, 1184, 1088}, {14, 1568, 1568}};
    for (const auto &kem : kems) {
        assert(identity.create(-3, kem.type, blob, 8, "") == kOK && publicKey(blob).size() == kem.publicBytes && value(blob, "ed").empty());
        assert(identity.ask(-3, "oke", {{"rk", blob}, {"pub", octets(publicKey(blob))}}) == kOK);
        const std::string sealed = value(identity.reply, "d"), secret = content(value(identity.reply, "ock"));
        assert(content(sealed).size() == kem.sealedBytes && secret.size() == 32 && secret != std::string(32, '\0'));
        assert(identity.ask(-3, "okd", {{"rk", blob}, {"d", sealed}}) == kOK && identity.reply == secret);
        assert(identity.ask(-3, "oskc", {{"rk", blob}, {"bc", integer(10)}}) == kOK);
        changed = identity.reply;
        assert(identity.ask(-3, "okd", {{"rk", changed}, {"d", sealed}}) == kOK && identity.reply == secret);
        std::string other = sealed;
        other.back() ^= 1;
        assert(identity.ask(-3, "okd", {{"rk", blob}, {"d", other}}) != kOK || identity.reply != secret);   // implicit rejection
        assert(identity.ask(-3, "okd", {{"rk", blob}, {"d", octets("abc")}}) == kBad && identity.ask(-3, "oke", {{"rk", blob}, {"pub", octets("abc")}}) == kBad);
        assert(identity.ask(-3, "osgn", {{"rk", blob}, {"d", octets(kDigest)}}) == kDamaged && identity.ask(-3, "ock", {{"rk", blob}, {"pub", octets("x")}}) == kDamaged);
        assert(identity.ask(-3, "odel", {{"rk", blob}}) == kOK);
    }
    // The largest key with the most external data comes back whole, through the caller's own memory.
    const std::string external = dictionary({{"x", octets(std::string(4081, 'B'))}}), larger = dictionary({{"x", octets(std::string(4082, 'B'))}});
    assert(external.size() == 4096 && alice.create(0, 14, blob, 7, larger) == kBad && alice.create(0, 14, blob, 7, external) == kOK && blob.size() > 10000);
    const std::string request = dictionary({{"o", Client::tlv(0x0c, "oskc")}, {"rk", blob}, {"bc", integer(9)}});
    IOMemoryDescriptor in, out;
    in.direction = kIODirectionOut;
    in.length = request.size();
    out.length = sizeof out.bytes;
    memcpy(in.bytes, request.data(), request.size());
    uint64_t bag = 0;
    IOExternalMethodArguments args{&bag, 1, nullptr, 0, nullptr, 0};
    args.structureInputDescriptor = &in;
    args.structureOutputDescriptor = &out;
    assert(alice.client->externalMethod(43, &args) == kOK && !in.wired && !out.wired);
    assert(alice.validate(0, std::string((const char *)out.bytes, args.structureOutputDescriptorSize)) == kOK);
    // Options come back; a reply without room is no reply.
    assert(alice.ask(0, "oc", {{"kt", integer(4)}, {"bc", integer(0x40000007)}, {"rko", integer(0x10)}, {"ed", kUse}}) == kOK);
    blob = alice.reply;
    assert(value(value(blob, "rk"), "rko") == integer(0x10) && value(value(blob, "rk"), "bc") == integer(0x40000007) && alice.sign(0, blob, kDigest) == kOK);
    assert(alice.ask(0, "osgn", {{"rk", blob}, {"d", octets(kDigest)}}, 8) == kIOReturnNoSpace && alice.ask(0, "oc", {{"kt", integer(4)}, {"bc", integer(7)}}, 64) == kIOReturnNoSpace);
}
// Whose key it is: two accounts and the system.
void owners() {
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice), bob(service, gCryptoTokenKit, kBob), system(service, gCryptoTokenKit, 259), identity(service, gIdentityServices, kAlice);
    std::string hers, his, systems, unused;
    assert(alice.create(-3, 4, hers) == kOK && bob.create(-3, 4, his) == kOK && system.create(0, 7, systems, 4) == kOK);
    assert(alice.sign(0, hers, kDigest) == kOK && bob.sign(0, his, kDigest) == kOK && system.sign(-3, systems, Octets(48, 1)) == kOK);
    for (const char *operation : {"ovk", "odel", "osgn", "ock", "oskc"}) {
        const std::vector<Entry> request{{"rk", hers}, {"d", octets(kDigest)}, {"pub", octets(publicKey(his))}, {"bc", integer(8)}};
        assert(bob.ask(0, operation, request) == kDamaged && system.ask(0, operation, request) == kDamaged && alice.ask(-6, operation, request) == kDamaged);
        assert(alice.ask(0, operation, request) == kOK);
        assert(bob.ask(-501, operation, request) == kDenied && system.ask(-501, operation, request) == kDenied && alice.ask(77, operation, request) == kDenied);
    }
    // The system's keys are for the keychain entitlement alone, through -6.
    assert(alice.validate(-6, systems) == kOK && identity.validate(-6, systems) == kDenied && identity.validate(-3, hers) == kOK);
    // Without either entitlement there is no key, and theirs opens nothing else.
    std::vector<uint8_t> wrapped;
    for (MockTask *task : {&gPlain, &gLoginWindow}) {
        Keys other(service, *task, kAlice);
        for (int64_t bag : {0, -3, -6, -501}) assert(other.create(bag, 4, unused) == kDenied && other.validate(bag, hers) == kDenied);
    }
    assert(identity.wrap(0, wrapped) == kDenied && identity.unlock(-3, kAlicePassword) == kDenied && identity.call(142, {}, 0, {}, 200) == kDenied);
    for (uint32_t selector : {2u, 6u, 76u, 85u}) assert(identity.call(selector, {}, 1) == kDenied);
    assert(alice.call(43, {}, 0, {1}) == kBad && alice.call(43, {0, 0}, 0, {1}) == kBad && alice.call(43, {0}, 1, {1}) == kBad && alice.call(43, {0}) == kBad);
    // A closed account's keys answer "locked", never "damaged", until its password; the other account's go on.
    Client login(service, gLoginWindow, 0), daemon(service, gKeyStoreDaemon, 0);
    gSessionUid = kAlice;
    newBag(daemon, kAlice);
    assert(daemon.call(13, {u64(-501)}) == kOK);
    for (int64_t bag : {0, -3, -501}) assert(alice.sign(bag, hers, kDigest) == kDenied && alice.create(bag, 4, unused) == kDenied);
    assert(bob.sign(0, his, kDigest) == kOK && login.unlock(-3, "wrong") == kDenied && alice.sign(0, hers, kDigest) == kDenied);
    assert(login.unlock(-3, kAlicePassword) == kOK && alice.sign(0, hers, kDigest) == kOK);
    save("alice.refkey", hers); save("bob.refkey", his); save("system.refkey", systems);
    writeFile("secret", gVolume.files.at(kSecret).bytes);
}
// Another start, with the callers' blobs and the volume.
void restart() {
    const std::string hers = load("alice.refkey"), his = load("bob.refkey"), systems = load("system.refkey");
    const MockFile kept{readFile("secret"), 0, 0600, false};
    std::string unused;
    // Hers, his and the system's open after a start that finds FILE there; what a new key then gets.
    const auto start = [&](const MockFile *file, IOReturn opens, IOReturn makes) {
        if (file) gVolume.files[kSecret] = *file; else gVolume.files.erase(kSecret);
        Service service;
        Keys alice(service, gCryptoTokenKit, kAlice), bob(service, gCryptoTokenKit, kBob), system(service, gCryptoTokenKit, 0);
        assert(alice.validate(0, hers) == opens && bob.validate(0, his) == opens && system.validate(0, systems) == opens);
        assert(alice.create(0, 4, unused) == makes);
        if (opens == kOK) assert(alice.sign(0, hers, kDigest) == kOK && bob.sign(0, his, kDigest) == kOK);
    };
    start(&kept, kOK, kOK);
    // Copied to another installation, which has its own secret, the keys stay shut.
    start(nullptr, kDamaged, kOK);
    assert(gVolume.files.at(kSecret).bytes.size() == 32 && gVolume.files.at(kSecret).bytes != kept.bytes && gVolume.files.at(kSecret).mode == 0600);
    // A file that is not root's private one is neither believed nor changed, and says nothing about the keys.
    for (const MockFile &file : {MockFile{kept.bytes, 501, 0600, false}, MockFile{kept.bytes, 0, 0644, false}, MockFile{kept.bytes, 0, 0600, true},
                                 MockFile{std::vector<uint8_t>(33, 1), 0, 0600, false}}) {
        start(&file, kIOReturnNotReady, kIOReturnNotReady);
        assert(gVolume.files.at(kSecret).bytes == file.bytes);
    }
    gVolume.openFails = true;
    start(&kept, kIOReturnNotReady, kIOReturnNotReady);
    gVolume.openFails = false;
    // The volume comes later (the first calls are made before it is mounted): the same service then opens them.
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice);
    gVolume.openFails = true;
    assert(alice.sign(0, hers, kDigest) == kIOReturnNotReady);
    gVolume.openFails = false;
    assert(alice.sign(0, hers, kDigest) == kOK);
    const std::vector<uint8_t> id = std::exchange(gChipId.bytes, {});
    assert(alice.sign(0, hers, kDigest) == kIOReturnNotReady);
    gChipId.bytes = {8, 7, 6, 5, 4, 3, 2, 1};
    assert(alice.sign(0, hers, kDigest) == kDamaged);
    gChipId.bytes = id;
    assert(alice.sign(0, hers, kDigest) == kOK);
    // Keys written by Python open for their owner alone (test_refkeys.py).
    gVolume.files[kSecret] = {std::vector<uint8_t>(32, 's'), 0, 0600, false};
    Service another;
    Keys her(another, gCryptoTokenKit, kAlice), him(another, gCryptoTokenKit, kBob), daemon(another, gCryptoTokenKit, 0);
    const std::string python = load("python.refkey"), system = load("python-system.refkey");
    assert(her.sign(0, python, kDigest) == kOK && him.validate(0, python) == kDamaged && daemon.validate(0, python) == kDamaged);
    assert(daemon.sign(0, system, kDigest) == kOK && her.validate(0, system) == kDamaged && her.validate(-6, system) == kOK);
}
// The secret's making cut at every byte or not reaching the volume: no key is made with a value that may be lost.
void interrupted() {
    std::string blob;
    for (long cut = -1; cut < 32; ++cut) {
        gVolume.files.erase(kSecret);
        {
            Service service;
            Keys alice(service, gCryptoTokenKit, kAlice);
            gVolume.syncFails = cut < 0;
            gVolume.writeStopsAfter = cut;
            assert(alice.create(0, 4, blob) == kIOReturnNotReady && blob.empty());
            gVolume.writeStopsAfter = -1;
            if (cut < 0) assert(alice.create(0, 4, blob) == kIOReturnNotReady);   // written whole by now, but still not on the volume
            gVolume.syncFails = false;
        }
        Service again;
        Keys alice(again, gCryptoTokenKit, kAlice);
        assert(alice.create(0, 4, blob) == kOK && gVolume.files.at(kSecret).bytes.size() == 32);
        Service later;
        Keys same(later, gCryptoTokenKit, kAlice);
        assert(same.sign(0, blob, kDigest) == kOK);
        blob.clear();
    }
}
// What only a Secure Enclave can do is refused, never answered.
void refused() {
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice);
    std::string blob, unused;
    assert(alice.create(0, 4, blob) == kOK);
    for (const char *operation : {"oa", "osa", "osc", "oga", "oska", "oskc2", "oskgp", "osko", "osks", "", "OC"})
        assert(alice.ask(0, operation, {{"rk", blob}, {"kt", integer(4)}, {"bc", integer(7)}}) == kNoSuchMode);
    for (uint32_t type : {0u, 1u, 2u, 3u, 6u, 11u, 12u, 15u, 0x7fffffffu}) assert(alice.create(0, type, unused) == kNoSuchMode);
    assert(alice.ask(0, "oc", {{"kt", integer(4)}, {"bc", integer(7)}, {"rko", integer(0x40)}}) == kNoSuchMode);
    assert(alice.create(0, 4, unused, 0) == kBad && alice.create(0, 4, unused, 20) == kDenied && alice.create(0, 4, unused, 32) == kBad);
    assert(alice.ask(0, "oskc", {{"rk", blob}, {"bc", integer(20)}}) == kDenied && alice.ask(0, "oc", {{"kt", integer(4)}}) == kBad);
    // A key that asks for a check at each use: a passcode, biometrics, an application password, an operation switched off, or nonsense.
    const std::string presence = dictionary({{"cpo", Client::tlv(0x0c, "DeviceOwnerAuthentication")}}), biometry = dictionary({{"cbio", dictionary({})}});
    const auto acl = [](const std::vector<Entry> &e) { return dictionary({{"acl", dictionary(e)}}); };
    const std::string asking[] = {acl({{"osgn", presence}, {"ock", presence}, {"odel", kYes}}), acl({{"osgn", biometry}}), acl({{"osgn", kYes}, {"prp", kYes}}),
                                  acl({{"osgn", kNo}}), dictionary({{"acl", kYes}}), dictionary({{"acl", dictionary({})}, {"acl", dictionary({{"prp", kYes}})}})};
    for (uint32_t type : {4u, 7u, 10u, 14u}) {
        for (const std::string &external : asking) assert(alice.create(0, type, unused, 7, external) == kNoSuchMode);
        assert(alice.create(0, type, unused, 7, acl({{"dacl", kYes}})) == kOK && alice.create(0, type, unused, 7, dictionary({})) == kOK);
        assert(alice.create(0, type, unused, 7, octets(kUse)) == kBad);
    }
}
// No changed blob is a key.
void damage() {
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice);
    std::string blob, bare;
    assert(alice.create(0, 4, blob) == kOK && alice.create(0, 4, bare, 7, "") == kOK);
    for (size_t i = 0; i < blob.size(); ++i) {
        std::string changed = blob;
        changed[i] ^= 1;
        const IOReturn rc = alice.raw(0, dictionary({{"o", Client::tlv(0x0c, "ovk")}, {"rk", changed}}));
        assert(rc == kDamaged || rc == kBad || rc == kNoSuchMode);
        assert(alice.raw(0, dictionary({{"o", Client::tlv(0x0c, "ovk")}, {"rk", blob.substr(0, i)}})) == kBad);
    }
    const std::string rk = value(blob, "rk");
    const auto valid = [&](const std::vector<Entry> &outer) { return alice.validate(0, dictionary(outer)); };
    assert(valid({{"rk", rk}, {"ed", kUse}}) == kOK && valid({{"rk", rk}}) == kDamaged && alice.validate(0, rk) == kBad);
    assert(valid({{"rk", rk}, {"ed", dictionary({})}}) == kDamaged);
    // An access control under another name, or anything twice.
    const std::string plain = value(bare, "rk");
    assert(valid({{"rk", plain}}) == kOK && valid({{"rk", plain}, {"ad", kUse}}) == kBad && valid({{"rk", plain}, {"rk", plain}}) == kBad && valid({{"rk", plain}, {"ed", kUse}}) == kDamaged);
    for (const Entry &extra : {Entry{"zz", integer(1)}, Entry{"kv", integer(1)}, Entry{"rko", integer(0)}}) {
        std::vector<Entry> inner = entries(rk);
        inner.push_back(extra);
        assert(valid({{"rk", dictionary(inner)}, {"ed", kUse}}) == kDamaged);
    }
    // A forged attested kind is unsupported for every use.
    for (const Entry &claim : {Entry{"kt", integer(6)}, Entry{"rko", integer(0x40)}}) {
        std::vector<Entry> inner = entries(rk);
        inner.erase(std::remove_if(inner.begin(), inner.end(), [&](const Entry &e) { return e.first == claim.first; }), inner.end());
        inner.push_back(claim);
        const std::string forged = dictionary({{"rk", dictionary(inner)}, {"ed", kUse}});
        for (const char *operation : {"ovk", "odel", "osgn", "ock", "okd", "oke", "oskc"})
            assert(alice.ask(0, operation, {{"rk", forged}, {"d", octets(kDigest)}, {"pub", octets(publicKey(blob))}, {"bc", integer(8)}}) == kNoSuchMode);
    }
    const std::string request = dictionary({{"o", Client::tlv(0x0c, "ovk")}, {"rk", blob}});
    for (size_t n = 1; n < request.size(); ++n) assert(alice.raw(0, request.substr(0, n)) == kBad);
    assert(alice.raw(0, request + '\0') == kBad && alice.raw(0, dictionary({{"rk", blob}})) == kBad && alice.raw(0, std::string(16385, '1')) == kBad);
}
// The first keys of several callers at once are made with one secret.
void together() {
    std::vector<std::string> blobs(4);
    {
        Service service;
        std::vector<std::thread> threads;
        for (size_t t = 0; t < blobs.size(); ++t) threads.emplace_back([&, t] {
            Keys alice(service, gCryptoTokenKit, kAlice);
            assert(alice.create(0, t % 2 ? 4 : 13, blobs[t]) == kOK && alice.validate(0, blobs[t]) == kOK);
        });
        for (std::thread &t : threads) t.join();
    }
    Service service;
    Keys alice(service, gCryptoTokenKit, kAlice);
    for (const std::string &blob : blobs) assert(alice.validate(0, blob) == kOK);
}
}  // namespace

int main(int argc, char **argv) {
    assert(argc == 3);
    gDirectory = argv[2];
    accounts();
    const std::map<std::string, std::function<void()>> phases{{"lifecycle", lifecycle}, {"owners", owners}, {"restart", restart}, {"interrupted", interrupted},
        {"refused", refused}, {"damage", damage}, {"threads", together}};
    phases.at(argv[1])();
    assert(!gVolume.opened && !gAllocated && gCalls.empty());
    puts((std::string("PASS: ") + argv[1]).c_str());
}
