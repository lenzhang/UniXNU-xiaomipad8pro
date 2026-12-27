// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// SecureTokens of two made-up accounts through the real driver, from the calls OpenDirectory makes: enabling, a second account, a
// password change, a restart, an interrupted migration and deletion. The cases follow onepluspad-2pro-macos's tests/keystore.cpp
// (UPSTREAM); test_securetoken.py writes one verifier and token with hashlib for the format.
#include "KeyStoreClients.h"

namespace {
using Blob = std::string;
constexpr IOReturn kAuth = (IOReturn)0xe00002ce, kNoSuchMode = (IOReturn)0xe00002e6, kBad = kIOReturnBadArgument;
MockTask gOpenDirectory{{"com.apple.keystore.filevault", "com.apple.keystore.domain.select"}, true};
MockTask gFileVault{{"com.apple.keystore.filevault"}, false};   // authd, storagekitd, coreautha
const Blob kNone, kParameters(24, '\0');
const Blob kAliceId = "alice's fixture.", kBobId = "bob's fixture id", kTokenId = "token fixture id", kContext = "an ACM context 16";
const std::string kAliceSecret = "alice token one", kAliceChanged = "alice token two", kBobSecret = "bob token";

std::string sequence(const std::vector<Blob> &items) {
    std::string body;
    for (const Blob &item : items) body += Client::tlv(4, item);
    return Client::tlv(0x30, body);
}
uint64_t at(const std::string &s) { return (uint64_t)(uintptr_t)s.data(); }
struct Tokens : Client {
    using Client::Client;
    IOReturn take(IOReturn rc, Blob &made) {
        if (rc != kOK) return rc;
        // SEQUENCE { OCTET STRING of 128 bytes }
        assert(out.size() == 134 && out[0] == 0x30 && out[1] == 0x81 && out[2] == 131 && out[3] == 0x04 && out[4] == 0x81 && out[5] == 128);
        made.assign(out.begin() + 6, out.end());
        return kOK;
    }
    IOReturn verifier(const std::string &password, const Blob &user, Blob &made, uint32_t room = 200) {
        const std::string der = sequence({kNone, password, user});
        return take(call(76, {0, at(der), der.size()}, 0, {}, room), made);
    }
    IOReturn token(const std::string &password, const Blob &verifier, const Blob &id, Blob &made) {
        const std::string der = sequence({kParameters, password, verifier, id});
        return take(call(74, {at(der), der.size()}, 0, {}, 200), made);
    }
    IOReturn rewrap(const std::string &password, const Blob &verifier, const Blob &user, const std::string &changed, Blob &made) {
        const std::string der = sequence({kNone, password, verifier, user, changed});
        return take(call(77, {at(der), der.size()}, 0, {}, 200), made);
    }
    IOReturn bind(const std::string &password, const Blob &verifier, const Blob &unbound, Blob &made, uint64_t flags = 0) {
        const std::string der = sequence({kNone, password, verifier, unbound});
        return take(call(84, {3, flags, at(der), der.size()}, 0, {}, 200), made);
    }
    IOReturn verify(const std::string &password, const Blob &verifier, const Blob &token, uint64_t options = 0, const Blob &context = kNone,
                    const Blob &parameters = kNone, uint32_t room = 32) {
        const std::string der = sequence({parameters, password, verifier, token, context});
        const IOReturn rc = call(75, {at(der), der.size(), options}, 0, {}, room);
        if (rc == kOK) assert(out == std::vector<uint8_t>({0x30, 0x00}));
        return rc;
    }
    // aks_fv_get_blob_state's dictionary: every value's bytes by key.
    IOReturn state(const Blob &blob, std::map<std::string, std::string> &values) {
        const std::string der = sequence({kParameters, blob});
        const IOReturn rc = call(85, {}, 0, {der.begin(), der.end()}, 512);
        if (rc != kOK) return rc;
        assert(out[0] == 0x31 && out[1] == 0x81 && out[2] == out.size() - 3);
        for (size_t p = 3; p < out.size(); p += 2 + out[p + 1]) {
            assert(out[p] == 0x30 && out[p + 2] == 0x0c);
            const uint8_t *key = &out[p + 4], *value = key + out[p + 3];
            assert(value + 2 + value[1] == &out[p] + 2 + out[p + 1]);
            values[std::string(key, value)] = std::string(value, value + 2 + value[1]);
        }
        return kOK;
    }
};
std::string number(uint32_t v) { return Client::tlv(2, Client::number(v)); }
void save(const std::string &name, const Blob &blob) { writeFile(name, {blob.begin(), blob.end()}); }
Blob load(const std::string &name) { const auto bytes = readFile(name); return {bytes.begin(), bytes.end()}; }

// Alice, then Bob get a SecureToken; Alice changes her password.
void enable() {
    Service service;
    Tokens od(service, gOpenDirectory, 0);
    Blob alice, bob, token, changed, unused;
    assert(od.verifier(kAliceSecret, kAliceId, alice) == kOK && od.token(kAliceSecret, alice, kTokenId, token) == kOK);
    assert(alice.size() == 128 && alice.substr(0, 4) == "EFV1" && token.substr(0, 4) == "EFT1");
    assert(od.verify(kAliceSecret, alice, token) == kOK && od.verify(kAliceSecret, alice, token, 2) == kOK);
    // Bob's needs Alice's password, and opens the same token with his own.
    assert(od.rewrap(kBobSecret, alice, kBobId, kBobSecret, unused) == kAuth);
    assert(od.rewrap(kAliceSecret, alice, kBobId, kBobSecret, bob) == kOK && od.verify(kBobSecret, bob, token) == kOK);
    assert(od.verify(kAliceSecret, bob, token) == kAuth && od.verify(kBobSecret, alice, token) == kAuth && od.verify("", alice, token) == kAuth);
    // An account of another volume key does not open it.
    Blob stranger;
    assert(od.verifier(kBobSecret, kBobId, stranger) == kOK && od.verify(kBobSecret, stranger, token) == kAuth);
    // The change: a wrong old password makes nothing; until OpenDirectory has saved the new verifier the old one works, and Bob's stays.
    assert(od.rewrap("wrong", alice, kAliceId, kAliceChanged, changed) == kAuth && changed.empty());
    assert(od.rewrap(kAliceSecret, alice, kAliceId, kAliceChanged, changed) == kOK);
    assert(od.verify(kAliceSecret, alice, token) == kOK && od.verify(kAliceChanged, changed, token) == kOK);
    assert(od.verify(kAliceSecret, changed, token) == kAuth && od.verify(kBobSecret, bob, token) == kOK);
    // The empty password is a password, and the longest loginwindow sends works.
    for (const std::string &password : {std::string(), std::string(1024, 'L')}) {
        Blob v, t;
        assert(od.verifier(password, kAliceId, v) == kOK && od.token(password, v, kTokenId, t) == kOK && od.verify(password, v, t) == kOK);
        assert(od.verify("x", v, t) == kAuth);
    }
    assert(od.verifier(std::string(1025, 'L'), kAliceId, unused) == kBad);
    // The same password twice gives nothing in common.
    assert(od.verifier(kAliceSecret, kAliceId, unused) == kOK && unused.substr(32, 96) != alice.substr(32, 96));
    save("alice.verifier", changed); save("bob.verifier", bob); save("token", token); save("alice.old", alice);
}
// Another start, with nothing but the records. Then Alice's account is deleted with hers.
void restart() {
    Service service;
    Tokens od(service, gOpenDirectory, 0);
    const Blob alice = load("alice.verifier"), bob = load("bob.verifier"), token = load("token");
    assert(od.verify(kAliceChanged, alice, token) == kOK && od.verify(kBobSecret, bob, token) == kOK && od.verify(kAliceSecret, alice, token) == kAuth);
    // Without her verifier her password opens nothing; Bob's account keeps his token and can give it to a new one.
    Blob next;
    assert(od.verify(kAliceChanged, bob, token) == kAuth && od.verify(kAliceChanged, kNone, token) == kIOReturnError);
    assert(od.rewrap(kBobSecret, bob, kAliceId, "a new account", next) == kOK && od.verify("a new account", next, token) == kOK);
    // Written by hashlib: the format is what the source says.
    assert(od.verify("written by hashlib", load("python.verifier"), load("python.token")) == kOK);
    assert(od.verify("written by hashlic", load("python.verifier"), load("python.token")) == kAuth);
    // On another tablet, or without an identity, the records are foreign.
    const std::vector<uint8_t> id = gChipId.bytes;
    gChipId.bytes[0] ^= 1;
    assert(od.verify(kBobSecret, bob, token) == kIOReturnError);
    gChipId.bytes.clear();
    assert(od.verify(kBobSecret, bob, token) == kIOReturnError && od.verifier(kBobSecret, kBobId, next) == kIOReturnError);
    gChipId.bytes = id;
    assert(od.verify(kBobSecret, bob, token) == kOK);
}
// An account that existed before: its token is made unbound and bound afterwards. Stopping after any step leaves the records so far
// valid, opens nothing early, and the step can be done again.
void migration() {
    Blob verifier, unbound, bound, again;
    {
        Service service;
        Tokens od(service, gOpenDirectory, 0);
        assert(od.token("", kNone, kTokenId, unbound) == kOK && od.token(kAliceSecret, kNone, kTokenId, again) == kBad);
    }
    {
        Service service;
        Tokens od(service, gOpenDirectory, 0);
        assert(od.verifier(kAliceSecret, kAliceId, verifier) == kOK && od.verify(kAliceSecret, verifier, unbound) == kAuth);
    }
    Service service;
    Tokens od(service, gOpenDirectory, 0);
    assert(od.bind("wrong", verifier, unbound, bound) == kAuth && od.bind(kAliceSecret, verifier, unbound, bound, 1) == kBad);
    assert(od.bind(kAliceSecret, verifier, unbound, bound) == kOK && od.bind(kAliceSecret, verifier, unbound, again) == kOK);
    for (const Blob &token : {bound, again}) {
        assert(od.verify(kAliceSecret, verifier, token) == kOK && token.substr(16, 32) == unbound.substr(16, 32));   // the same token
        Blob twice;
        assert(od.bind(kAliceSecret, verifier, token, twice) == kIOReturnError);
    }
    assert(od.verify(kAliceSecret, verifier, unbound) == kAuth);
    // The two kinds do not pass for each other.
    assert(od.verify(kAliceSecret, bound, verifier) == kIOReturnError && od.verify(kAliceSecret, verifier, verifier) == kIOReturnError);
    assert(od.bind(kAliceSecret, bound, unbound, again) == kIOReturnError && od.bind(kAliceSecret, verifier, verifier, again) == kIOReturnError);
    assert(od.token(kAliceSecret, bound, kTokenId, again) == kIOReturnError && od.rewrap(kAliceSecret, bound, kAliceId, "x", again) == kIOReturnError);
}
// What a blob says of itself, without a password.
void states() {
    Service service;
    Tokens od(service, gOpenDirectory, 0), dialog(service, gFileVault, kAlice);
    Blob verifier, token, unbound;
    assert(od.verifier(kAliceSecret, kAliceId, verifier) == kOK && od.token(kAliceSecret, verifier, kTokenId, token) == kOK &&
           od.token("", kNone, kTokenId, unbound) == kOK);
    const struct { const Blob &blob; uint32_t type, flags; const Blob &id; } cases[] = {
        {verifier, 2, 1u << 12, kAliceId}, {token, 1, 0, kTokenId}, {unbound, 1, 1u << 27, kTokenId}};
    for (const auto &c : cases) {
        std::map<std::string, std::string> v;
        assert(dialog.state(c.blob, v) == kOK && v.size() == 12);
        assert(v["kt"] == number(c.type) && v["f"] == number(c.flags) && v["kv"] == number(1) && v["id"] == Client::tlv(4, c.id));
        assert(v["kid"] == Client::tlv(4, c.blob.substr(32, 16)) && v["sr"] == Client::tlv(4, c.blob.substr(48, 8)));
        for (const char *none : {"sfa", "sfao", "mua", "sb", "sbo", "vgsg"}) assert(v[none] == number(0));
    }
    std::map<std::string, std::string> v;
    assert(od.state(Blob(400, 'Z'), v) == kIOReturnError);   // a Secure Enclave's
    for (uint64_t type : {1, 2}) for (size_t n : {0, 16, 24}) {
        const std::string der = sequence({Blob(n, '\0')});
        assert(od.call(78, {type}, 1, {der.begin(), der.end()}) == kOK && od.scalars[0] == 128);
    }
    const std::string der = sequence({kNone}), longer = sequence({Blob(25, '\0')});
    for (uint64_t type : {uint64_t(0), uint64_t(3), uint64_t(1) << 32 | 1}) assert(od.call(78, {type}, 1, {der.begin(), der.end()}) == kBad);
    assert(od.call(78, {1}, 1, {longer.begin(), longer.end()}) == kBad && od.call(78, {1}, 1) == kBad);
    // A structure above 4096 bytes comes as the caller's memory; so may a small one.
    const std::string request = sequence({kNone, verifier});
    IOMemoryDescriptor in, out;
    in.direction = kIODirectionOut;
    in.length = request.size();
    memcpy(in.bytes, request.data(), request.size());
    IOExternalMethodArguments args{};
    args.structureInputDescriptor = &in;
    args.structureOutputDescriptor = &out;
    assert(od.client->externalMethod(85, &args) == kOK && in.prepares == 1 && !in.wired && out.prepares == 1 && !out.wired && out.bytes[0] == 0x31);
    in.shortCopy = true;
    assert(od.client->externalMethod(85, &args) == kIOReturnIOError && !in.wired);
    in.prepareResult = kIOReturnVMError;
    assert(od.client->externalMethod(85, &args) == kIOReturnVMError && !in.wired);
    in.length = 4097;
    assert(od.client->externalMethod(85, &args) == kBad);
}
// Who may ask, and what only a Secure Enclave could do.
void denied() {
    Service service;
    Tokens od(service, gOpenDirectory, 0), other(service, gFileVault, kAlice), login(service, gLoginWindow, 0), secd(service, gSecd, kAlice),
           plain(service, gPlain, 0);
    Blob verifier, token, unused;
    std::map<std::string, std::string> v;
    assert(od.verifier(kAliceSecret, kAliceId, verifier) == kOK && od.token(kAliceSecret, verifier, kTokenId, token) == kOK);
    for (Tokens *c : {&login, &secd, &plain}) {
        assert(c->verifier(kAliceSecret, kAliceId, unused) == kDenied && c->token("", kNone, kTokenId, unused) == kDenied);
        assert(c->verify(kAliceSecret, verifier, token) == kDenied && c->rewrap(kAliceSecret, verifier, kBobId, "x", unused) == kDenied);
        assert(c->bind(kAliceSecret, verifier, token, unused) == kDenied && c->state(verifier, v) == kDenied && c->call(78, {1}, 1) == kDenied);
        for (uint64_t op : {16, 17}) assert(c->call(84, {op, 0, 0, 0}) == kDenied);
    }
    // The console's domain (option 2) is OpenDirectory's, and only as root's administrator.
    MockTask demoted = gOpenDirectory;
    demoted.administrator = false;
    Tokens notRoot(service, demoted, 0);
    for (Tokens *c : {&other, &notRoot}) assert(c->verify(kAliceSecret, verifier, token) == kOK && c->verify(kAliceSecret, verifier, token, 2) == kDenied);
    // The FileVault entitlement opens no bag, key or lock.
    std::vector<uint8_t> blob;
    assert(other.wrap(0, blob) == kDenied && other.unlock(-3, kAlicePassword) == kDenied && other.call(2, {}, 1) == kDenied);
    // Ownership of a volume is a Secure Enclave's to give: never a success. The rest of 84 has no answer.
    for (uint64_t op = 0; op < 64; ++op) {
        if (op == 3 || op == 0x1a) continue;
        assert(od.call(84, {op, 0, 0, 0}, 0, {}, 200) == (op == 16 || op == 17 ? kNoSuchMode : kIOReturnError));
    }
}
// The credential manager hears of a password only after it opened the account's verifier and token.
void credentials() {
    Service service;
    Tokens od(service, gOpenDirectory, 0);
    Blob verifier, token, unbound;
    const Blob context = kContext.substr(0, 16);
    assert(od.verifier(kAliceSecret, kAliceId, verifier) == kOK && od.token(kAliceSecret, verifier, kTokenId, token) == kOK &&
           od.token("", kNone, kTokenId, unbound) == kOK);
    auto &acm = gCredentialManager;
    assert(od.verify(kAliceSecret, verifier, token) == kOK && od.verify("wrong", verifier, token, 2, context) == kAuth);
    assert(od.verify(kAliceSecret, verifier, unbound, 2, context) == kAuth && od.verify(kAliceSecret, verifier, token, 2, "four") == kBad);
    assert(od.verify(kAliceSecret, verifier, token, 2, kContext) == kBad && od.verify(kAliceSecret, verifier, token, 2, context, kNone, 1) == kIOReturnNoSpace);
    assert(acm.calls.empty());
    const Blob volume = "a volume's UUID.";
    assert(od.verify(kAliceSecret, verifier, token, 2, context, volume + Blob(8, '\0')) == kOK && acm.calls.size() == 2);
    // The commands, byte for byte: header, context, credential {type, version, 0, any tag, ...}, payload, scope.
    const auto word = [](uint32_t v) { return std::string{(char)v, (char)(v >> 8), (char)(v >> 16), (char)(v >> 24)}; };
    const auto command = [&](uint32_t type, const std::string &payload) {
        return "DRCS" + std::string("\x05\0\0\x02", 4) + context + word(type) + word(1) + word(0) + word(0xffffffff) + Blob(12, '\0') +
               word((uint32_t)payload.size()) + payload + word(1);
    };
    const std::string expected[] = {command(1, word(2) + word(0) + word(0) + kAliceId), command(10, word(0x18) + kAliceId + kTokenId + volume)};
    for (size_t i = 0; i < 2; ++i) {
        const AcmCall &call = acm.calls[i];
        assert(call.function == "performCommandV3" && std::string(call.command.begin(), call.command.end()) == expected[i]);
        assert(std::string(call.context.begin(), call.context.end()) == word((uint32_t)-2) + Blob(8, '\0') + "\x05" + Blob(19, '\0'));
    }
    // A credential manager that refuses either, or is not there, is not a verified user.
    for (size_t n : {1, 2}) {
        acm.calls.clear();
        acm.failsAt = n;
        assert(od.verify(kAliceSecret, verifier, token, 2, context) == kIOReturnError && acm.calls.size() == n);
    }
    acm.failsAt = 0;
    acm.present = false;
    assert(od.verify(kAliceSecret, verifier, token, 2, context) == kIOReturnError && od.verify(kAliceSecret, verifier, token, 2) == kOK);
    assert(acm.references == 1);
}
// Damaged blobs and requests.
void damage() {
    Service service;
    Tokens od(service, gOpenDirectory, 0);
    Blob verifier, token, unused;
    std::map<std::string, std::string> v;
    assert(od.verifier(kAliceSecret, kAliceId, verifier) == kOK && od.token(kAliceSecret, verifier, kTokenId, token) == kOK);
    for (size_t i = 0; i < 128; ++i) for (Blob *blob : {&verifier, &token}) {
        (*blob)[i] ^= 1;
        assert(od.state(*blob, v) == kIOReturnError && od.state(blob->substr(0, i), v) == kIOReturnError);
        assert(i % 16 || od.verify(kAliceSecret, verifier, token) == kIOReturnError);
        (*blob)[i] ^= 1;
    }
    // The device key comes from a public number: who recomputes the outer tag still does not pass the inner one.
    Blob forged = verifier;
    forged[64] ^= 1;
    const DeviceKey device;
    fvTag(device.bytes, "FV-DMAC", (const uint8_t *)forged.data(), 112, (uint8_t *)forged.data() + 112);
    assert(od.state(forged, v) == kOK && od.verify(kAliceSecret, forged, token) == kAuth);
    const std::string good = sequence({kNone, kAliceSecret, kAliceId});
    for (size_t n = 0; n < good.size(); ++n) assert(od.call(76, {0, at(good), n}, 0, {}, 200) == kBad);
    const std::string shapes[] = {good + '\0', sequence({kNone, kAliceSecret}), sequence({kNone, kAliceSecret, kAliceId, kNone}),
                                  sequence({kNone, kAliceSecret, "short"}), sequence({Blob(25, '\0'), kAliceSecret, kAliceId}),
                                  std::string("\x30\x81\x06\x04\x00\x04\x00\x04\x00", 9), Client::tlv(0x31, good.substr(2))};
    for (const std::string &der : shapes) assert(od.call(76, {0, at(der), der.size()}, 0, {}, 200) == kBad);
    assert(od.call(76, {0, at(good), 4097}, 0, {}, 200) == kBad && od.call(76, {0, 0, 16}, 0, {}, 200) == kBad);
    assert(od.call(76, {1ull << 32, at(good), good.size()}, 0, {}, 200) == kBad && od.call(76, {at(good), good.size()}, 0, {}, 200) == kBad);
    assert(od.verifier(kAliceSecret, kAliceId, unused, 133) == kIOReturnNoSpace && od.verifier(kAliceSecret, kAliceId, unused, 134) == kOK);
    assert(od.verify(kAliceSecret, verifier, token, 1ull << 32) == kBad);
}
// Two services' worth of callers at once: for ThreadSanitizer.
void together() {
    Service service;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) threads.emplace_back([&service, t] {
        Tokens od(service, gOpenDirectory, 0);
        const std::string password = "thread " + std::to_string(t);
        Blob verifier, token;
        assert(od.verifier(password, kAliceId, verifier) == kOK && od.token(password, verifier, kTokenId, token) == kOK);
        assert(od.verify(password, verifier, token) == kOK && od.verify("wrong", verifier, token) == kAuth);
    });
    for (std::thread &t : threads) t.join();
}
}  // namespace

int main(int argc, char **argv) {
    assert(argc == 3);
    gDirectory = argv[2];
    accounts();
    const std::map<std::string, std::function<void()>> phases{{"enable", enable}, {"restart", restart}, {"migration", migration}, {"states", states},
        {"denied", denied}, {"credentials", credentials}, {"damage", damage}, {"threads", together}};
    phases.at(argv[1])();
    assert(!gVolume.opened && !gAllocated && gCalls.empty());
    for (const std::string &secret : {kAliceSecret, kAliceChanged, kBobSecret}) assert(gLog.find(secret) == std::string::npos);
    puts((std::string("PASS: ") + argv[1]).c_str());
}
