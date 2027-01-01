"""Compile the actual service against the host double (KeyStoreHost.h) and check its open/answer boundaries.

This is not real IOKit registration. With the provider disabled the service does not start and every open is refused (closed
boundary); with it the user client of a keychain daemon wraps and unwraps keys (10, 11) in a form checked against hashlib here, and
answers the handshake/assertion selectors, get_system (14), lock state (7) and device state (17, 35; decoded below the way libaks
decodes it), the fv multiplexer's SIDP status read (84 when scalarIn[0] is op 0x1a; every other fv op of 84 stays refused) and the
configuration (31: the grace period only, read back through models of libaks's parser, a strict DER reader and every reader of it on
the system, against a known-positive reply shaped like a Mac's). Bag, lock and password calls are refused to a client without their
entitlement (test_lifecycle.py covers them with it); every other selector gets kAksError, the code libaks returns by itself without
a connection (UniXNU-piano, UPSTREAM). Outputs above 4096 bytes arrive as an unprepared memory descriptor: the double only copies
into it while it is prepared.
The test is built twice, plain and with AddressSanitizer + UndefinedBehaviorSanitizer. --mutants also builds it against mutated
copies of the driver (wrong key, value, tag, selector, extra keys, missing wiring or bounds checks) and fails if one passes.
UniXNU-piano: adapted from AppleKeyStoreState 58e5461's test_closed_boundary.py (package/AppleKeyStoreState/UPSTREAM).
"""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))   # python3 -I
from host_build import PACKAGE, PLAIN, SANITIZED, build, shims

# UniXNU-piano: aks_get_configuration (selector 31) as its readers see it. Written from macOS 27.3's AppleKeyStore.framework and
# MobileKeyBag and the readers named below (their 27.3 code), not from the driver: if the driver's reply changes, these models
# say what each reader then does.
CONFIG_READER = r'''
#pragma once
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
namespace reader {
// One ccder TL: tag byte, short or long (0x81..0x88) length, content inside [p, end). nullptr when it does not fit.
inline const uint8_t *tl(const uint8_t *p, const uint8_t *end, uint8_t &tag, size_t &len) {
    if (!p || p >= end) return nullptr;
    tag = *p++;
    if (p >= end) return nullptr;
    uint8_t b = *p++;
    if (b < 0x80) len = b;
    else {
        size_t k = b & 0x7f;
        if (!k || k > 8) return nullptr;
        len = 0;
        while (k--) { if (p >= end) return nullptr; len = len << 8 | *p++; }
    }
    if (len > (size_t)(end - p)) return nullptr;
    return p;
}
// _der_get_number: INTEGER with 1..8 content bytes, sign-extended; anything else reads as 0.
inline int64_t number(const uint8_t *p, const uint8_t *end) {
    uint8_t tag; size_t len; const uint8_t *c = tl(p, end, tag, len);
    if (!c || tag != 0x02 || len < 1 || len > 8) return 0;
    uint64_t v = (c[0] & 0x80) ? ~(uint64_t)0 : 0;
    for (size_t i = 0; i < len; ++i) v = v << 8 | c[i];
    return (int64_t)v;
}
struct Value {
    char type = 0;        // 'N' CFNumber (SInt64), 'B' CFBoolean, 'D' CFData
    int64_t n = 0; bool b = false; std::string d;
    bool operator==(const Value &o) const { return type == o.type && n == o.n && b == o.b && d == o.d; }
};
using Dict = std::map<std::string, Value>;
// aks_get_configuration's table (_der_key_config_* at 0x1eb277980.., CF names from __set_cf_key's calls).
struct Key { const char *der; const char *name; char type; };
static const Key kKeys[15] = {
    {"gp", "GracePeriod", 'N'}, {"bd", "BackOffDelay", 'N'}, {"mua", "MaxUnlockAttempts", 'N'},
    {"epp", "EscrowPasscodePeriod", 'N'}, {"etp", "EscrowTokenPeriod", 'N'}, {"cf", "ConfigFlags", 'N'},
    {"uuuid", "UserUUID", 'D'}, {"guuid", "GroupUUID", 'D'}, {"ri", "RecoveryIterations", 'N'}, {"rf", "RecoveryFlags", 'N'},
    {"rti", "RecoveryTargetIterations", 'N'}, {"ms", "MementoSupported", 'B'}, {"mbe", "MementoBlobExists", 'B'},
    {"cmpg", "MementoPasscodeGeneration", 'N'}, {"cpg", "PasscodeGeneration", 'N'}};
// The whole of aks_get_configuration after a successful call: der_dict_iterate (SET of SEQUENCE{UTF8String key (2-byte header),
// value}), _dict_find_params_cb (full key TLV compared, unknown keys skipped, a repeated key stops the walk), __set_cf_key, then
// InactivityRebootEnabled = ConfigFlags bit 1 and OnenessAutomaticMode = bit 3. size > 0x8000 is the caller's own error.
inline bool libaks(const uint8_t *buf, size_t size, Dict &out) {
    if (size > 0x8000) return false;
    const uint8_t *end = buf + size, *found[15] = {};
    uint8_t tag; size_t len;
    const uint8_t *set = tl(buf, end, tag, len);
    if (set && tag == 0x31) {
        const uint8_t *at = set, *setEnd = set + len;
        for (;;) {
            size_t sl; const uint8_t *seq = tl(at, setEnd, tag, sl);
            if (!seq || tag != 0x30) break;
            const uint8_t *seqEnd = seq + sl;
            size_t kl; const uint8_t *key = tl(seq, seqEnd, tag, kl);
            if (!key || tag != 0x0c || key - seq != 2) break;
            const uint8_t *value = key + kl;
            bool stop = false;
            for (unsigned i = 0; i < 15; ++i) {
                size_t n = strlen(kKeys[i].der);
                if (n != kl || memcmp(kKeys[i].der, key, n)) continue;
                if (found[i]) stop = true; else found[i] = value;
                break;
            }
            if (stop) break;
            at = seqEnd;
        }
    }
    out.clear();
    for (unsigned i = 0; i < 15; ++i) {
        if (!found[i]) continue;
        Value v; v.type = kKeys[i].type;
        if (v.type == 'N') v.n = number(found[i], end);
        else if (v.type == 'B') { const uint8_t *c = tl(found[i], end, tag, len); v.b = c && tag == 0x01 && len == 1 && c[0]; }
        else { const uint8_t *c = tl(found[i], end, tag, len); if (!c || tag != 0x04) continue; v.d.assign((const char *)c, len); }
        out[kKeys[i].name] = v;
    }
    int64_t flags = number(found[5], end);
    Value t; t.type = 'B';
    t.b = flags & 2; out["InactivityRebootEnabled"] = t;
    t.b = flags & 8; out["OnenessAutomaticMode"] = t;
    return true;
}
// A strict DER reader in the manner of SwiftASN1 (AKSIdentity.Config(derEncoded:)): minimal definite lengths, minimal INTEGERs,
// BOOLEAN 00/FF, every SEQUENCE exactly {UTF8String, value}, no byte left over at any level, no repeated key.
inline bool strictLength(const uint8_t *p, const uint8_t *end, size_t &len, size_t &header) {
    if (end - p < 2) return false;
    uint8_t b = p[1];
    if (b < 0x80) { len = b; header = 2; }
    else if (b == 0x81) { if (end - p < 3 || p[2] < 0x80) return false; len = p[2]; header = 3; }
    else if (b == 0x82) {
        if (end - p < 4 || p[2] == 0) return false;
        len = (size_t)p[2] << 8 | p[3];
        if (len < 0x100) return false;
        header = 4;
    }
    else return false;
    return len <= (size_t)(end - p) - header;
}
inline bool strict(const uint8_t *buf, size_t size, std::map<std::string, std::string> &items) {
    const uint8_t *end = buf + size; size_t len, h;
    if (!size || buf[0] != 0x31 || !strictLength(buf, end, len, h) || h + len != size) return false;
    items.clear();
    for (const uint8_t *at = buf + h; at < end;) {
        size_t sl, sh;
        if (at[0] != 0x30 || !strictLength(at, end, sl, sh)) return false;
        const uint8_t *seq = at + sh, *seqEnd = seq + sl;
        size_t kl, kh;
        if (seq >= seqEnd || seq[0] != 0x0c || !strictLength(seq, seqEnd, kl, kh) || !kl) return false;
        std::string key((const char *)seq + kh, kl);
        const uint8_t *v = seq + kh + kl; size_t vl, vh;
        if (v >= seqEnd || !strictLength(v, seqEnd, vl, vh) || v + vh + vl != seqEnd) return false;
        const uint8_t *c = v + vh;
        if (v[0] == 0x02 && (!vl || (vl > 1 && ((c[0] == 0 && !(c[1] & 0x80)) || (c[0] == 0xff && (c[1] & 0x80)))))) return false;
        if (v[0] == 0x01 && (vl != 1 || (c[0] != 0 && c[0] != 0xff))) return false;
        if (v[0] != 0x02 && v[0] != 0x01 && v[0] != 0x04) return false;
        if (!items.emplace(key, std::string((const char *)v, vh + vl)).second) return false;
        at = seqEnd;
    }
    return true;
}
// The readers (27.3 cache; host 27.2.1 binaries whose bytes match the tablet's). nullptr = MKBGetDeviceConfigurations' NULL.
constexpr int64_t kIntMax = 0x7fffffff;
inline const Value *get(const Dict *d, const char *k) {
    if (!d) return nullptr;
    auto i = d->find(k);
    return i == d->end() ? nullptr : &i->second;
}
// MKBDeviceGetGracePeriod: NULL without a configuration, else a dictionary holding GracePeriod when it is a CFNumber.
inline bool mkbGracePeriod(const Dict *d, Dict &out) {
    if (!d) return false;
    out.clear();
    if (const Value *v = get(d, "GracePeriod")) if (v->type == 'N') out["GracePeriod"] = *v;
    return true;
}
// LockScreen.appex fetchDeviceGracePeriod() (0x9348) and LockScreenIntentsExtension (0x71e8): force-unwraps both.
inline bool lockScreenOpens(const Dict *d, int64_t &value) {
    Dict g;
    if (!mkbGracePeriod(d, g) || !g.count("GracePeriod")) return false;   // brk #1
    value = g["GracePeriod"].n;
    return true;
}
// loginwindow -[LWKeybagSupport gracePeriod]: 0 when the dictionary or the int value is missing (CFNumberGetValue,
// kCFNumberIntType).
inline int64_t loginwindowGracePeriod(const Dict *d) {
    Dict g;
    if (!mkbGracePeriod(d, g) || !g.count("GracePeriod")) return 0;
    int64_t v = g["GracePeriod"].n;
    return v < INT32_MIN || v > INT32_MAX ? 0 : v;
}
// loginwindow shouldMigrateScreenlockPreferencesToUpdatedGracePeriod: with valid ConfigFlags bit 0 (kMKBConfigFlagGracePeriodSet)
// decides; without them the oneTimeSSMigrationComplete preference does. true = erase askForPassword* and set the grace period.
inline bool loginwindowFlagsFound(const Dict *d) {
    const Value *f = get(d, "ConfigFlags");
    return f && f->type == 'N' && f->n >= INT32_MIN && f->n <= INT32_MAX;
}
inline bool loginwindowMigrates(const Dict *d, bool oneTimeDone) {
    if (loginwindowFlagsFound(d)) return !(get(d, "ConfigFlags")->n & 1);
    return !oneTimeDone;
}
// MKBScreenLockEnabled: true unless GracePeriod is INT_MAX.
inline bool screenLockEnabled(const Dict *d) {
    const Value *v = get(d, "GracePeriod");
    return !(v && v->type == 'N' && v->n == kIntMax);
}
// sysadminctl -screenLock status: [nil integerValue] = 0.
inline std::string sysadminctlStatus(const Dict *d) {
    Dict g; int64_t v = 0;
    if (mkbGracePeriod(d, g) && g.count("GracePeriod")) v = g["GracePeriod"].n;
    return v == 0 ? "immediate" : v == kIntMax ? "off" : std::to_string(v) + " seconds";
}
// SecurityPrivacyExtension (sub_10013d874): screen lock off = GracePeriod == INT_MAX; false without a dictionary.
inline bool securityPrivacyScreenLockOff(const Dict *d) {
    Dict g;
    return mkbGracePeriod(d, g) && g.count("GracePeriod") && g["GracePeriod"].n == kIntMax;
}
// HomeKitDaemon isDeviceUnlockedWithAutoLoginOrAutoLockDisabled: auto-lock disabled when GracePeriod is missing or INT_MAX.
inline bool homeKitAutoLockDisabled(const Dict *d) {
    Dict g;
    if (!mkbGracePeriod(d, g) || !g.count("GracePeriod")) return true;
    return g["GracePeriod"].n == kIntMax;
}
// keybagd keybag_get_uuid: needs UserUUID as 16 bytes of CFData.
inline bool keybagdHasUuid(const Dict *d) { const Value *v = get(d, "UserUUID"); return v && v->type == 'D' && v->d.size() == 16; }
// CoreCDP -[CDPLocalDevice localSecretGeneration]: kAKSConfigPasscodeGeneration as an NSNumber.
inline bool coreCdpHasGeneration(const Dict *d) { const Value *v = get(d, "PasscodeGeneration"); return v && v->type == 'N'; }
}  // namespace reader
'''


def der_set(items):
    """DER SET of SEQUENCE{UTF8String key, value TLV}, written independently of the driver (lengths below 64 KiB)."""
    def tlv(tag, body):
        n = len(body)
        head = bytes([n]) if n < 0x80 else bytes([0x81, n]) if n < 0x100 else bytes([0x82, n >> 8, n & 0xff])
        return bytes([tag]) + head + body
    def value(v):
        if isinstance(v, bytes):
            return tlv(0x04, v)
        return tlv(0x02, v.to_bytes(max(1, (v.bit_length() + 8) // 8), 'big', signed=True))
    return tlv(0x31, b''.join(tlv(0x30, tlv(0x0c, k.encode()) + value(v)) for k, v in items))


# Known-positive control: the reply of a Mac with a Secure Enclave (a host Mac, macOS 27.2, one read-only selector 31 call): its
# keys, order, values and size; the two keybag identifiers are zeroed here.
mac_reply = der_set([("etp", 172800), ("epp", 604800), ("guuid", bytes(16)), ("mua", 10), ("cf", 1), ("bd", 5),
                     ("uuuid", bytes(16)), ("gp", 0x7fffffff), ("cpg", 0)])
assert len(mac_reply) == 131 and mac_reply[:3] == bytes([0x31, 0x81, 0x80])   # as measured
# The device-state reply (17/35), pinned so that a change of the shared encoder shows: a daemon's own bag, and the screen of a system
# nobody has unlocked yet.
state_reply = {lock: der_set([("ss", 0 if lock else 4), ("sls", lock), ("sb", 0), ("sfa", 0), ("sgs", 0), ("sas", 0), ("sgpe", 0),
                              ("srcd", 0), ("sms", 0), ("bh", 0)]).hex() for lock in (0, 1)}
# The on-disk blob format: existing keychain items depend on it, so the test pins it independently of the C++ code.
identity = bytes(range(1, 9))
device_key = hashlib.sha256(b"UniXNU AppleKeyStore v1" + identity).digest()
plain_key = bytes(range(40))
tag = hashlib.sha256(device_key + b"T" + plain_key).digest()[:8]
stream = b"".join(hashlib.sha256(device_key + b"S" + tag + i.to_bytes(4, "little")).digest() for i in range(2))
expected_blob = (tag + bytes(a ^ b for a, b in zip(plain_key, stream))).hex()
expected_uuid = hashlib.sha256(device_key + b"U").hexdigest()[:32]
with tempfile.TemporaryDirectory() as directory:
    work = Path(directory)
    shims(work)
    (work / "test.cpp").write_text(r'''
#include "KeyStoreHost.h"
#include <initializer_list>
static bool enabled;
static unsigned refused, opened, calls;
extern "C" bool native_aks_state_enabled() { return enabled; }
extern "C" void native_keyevents_open_refused() { ++refused; }
extern "C" void native_aks_opened() { ++opened; }
extern "C" void native_aks_call(uint32_t, int32_t) { ++calls; }
static bool haveIdentity = true;
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    assert(capacity >= 8);
    if (!haveIdentity) return 0;
    for (unsigned i = 0; i < 8; ++i) out[i] = (uint8_t)(i + 1);
    return 8;
}
static std::string hex(const uint8_t *p, size_t n) {
    static const char digits[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; ++i) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
    return s;
}
#include "NativeKeyStoreEvents.cpp"
// No session, no accounts, no saved lock delay: test_lifecycle.py has them.
extern "C" bool native_aks_session_user(uint32_t *) { return false; }
extern "C" bool native_aks_password_record(uint32_t, ShadowHash *) { return false; }
extern "C" size_t native_aks_config_read(uint32_t, uint8_t *, size_t) { return 0; }
extern "C" bool native_aks_config_write(uint32_t, size_t, const uint8_t *, size_t) { return false; }
extern "C" bool native_aks_installation_secret(uint8_t *) { return false; }
#include "config_reader.h"
static std::string unhex(const char *s) {
    std::string out;
    for (; s[0] && s[1]; s += 2) out += (char)std::stoi(std::string(s, 2), nullptr, 16);
    return out;
}

// The decoder libaks uses (_der_dict_iterate/_der_get_number): SET { SEQUENCE { UTF8String key, INTEGER } ... }.
static bool decode(const uint8_t *p, size_t n, std::map<std::string, int64_t> &out) {
    size_t i = 0;
    auto len = [&](size_t &l) { if (i >= n) return false; uint8_t b = p[i++]; if (b < 0x80) { l = b; return true; }
        if (b != 0x81 || i >= n) return false; l = p[i++]; return true; };
    if (n < 2 || p[i++] != 0x31) return false;
    size_t total; if (!len(total) || i + total != n) return false;
    while (i < n) {
        if (p[i++] != 0x30) return false;
        size_t sl; if (!len(sl) || i + sl > n) return false;
        size_t end = i + sl;
        if (p[i++] != 0x0c) return false;
        size_t kl; if (!len(kl) || i + kl > end) return false;
        std::string key((const char *)p + i, kl); i += kl;
        if (p[i++] != 0x02) return false;
        size_t il; if (!len(il) || i + il != end || il == 0 || il > 8) return false;
        int64_t v = (int8_t)p[i]; for (size_t k = 1; k < il; ++k) v = (v << 8) | p[i + k];
        i = end; out[key] = v;
    }
    return true;
}
int main() {
    // UniXNU-piano: without the switch there is no service at all.
    {
        AppleKeyStore off;
        assert(!off.start(nullptr) && !off.publications && !off.properties);
    }
    enabled = true;
    auto *device = new AppleKeyStore;
    assert(device->init());
    IOService *base = device;
    assert(base->start(nullptr) && device->publications == 1);
    enabled = false;
    IOUserClient sentinel2 = *(IOUserClient *)nullptr;
}
'''.replace('    IOUserClient sentinel2 = *(IOUserClient *)nullptr;\n', '''
    struct Probe : IOUserClient { IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override { return 0; } };
    Probe sentinel;
    // Closed boundary (default): every open is refused and clears the output.
    for (UInt32 type : {0u, 1u, 7u, 0xffffffffu}) {
        IOUserClient *out = &sentinel;
        assert(base->newUserClient(nullptr, nullptr, type, nullptr, &out) == kIOReturnNotReady && !out);
        out = &sentinel;
        assert(base->newUserClient(nullptr, nullptr, type, &out) == kIOReturnNotReady && !out);
        assert(base->newUserClient(nullptr, nullptr, type, nullptr, nullptr) == kIOReturnNotReady);
    }
    assert(refused == 12 && !opened);
    // State mode: the client opens and answers only the state queries.
    enabled = true;
    MockTask daemon{{"com.apple.keystore.access-keychain-keys"}, false};
    IOUserClient *client = nullptr;
    assert(base->newUserClient(&daemon, &daemon, 0, nullptr, &client) == kIOReturnSuccess && client && client->started);
    assert(opened == 1);
    uint64_t in[1] = {0}, outScalar[1] = {0};
    IOExternalMethodArguments a{in, 1, outScalar, 1, nullptr, 0};
    assert(client->externalMethod(7, &a) == kIOReturnSuccess && outScalar[0] == 4);
    a.scalarInputCount = 2; assert(client->externalMethod(7, &a) == kIOReturnBadArgument);
    // get_system hands out the system bag handle 0; handshake and bookkeeping selectors succeed without outputs.
    outScalar[0] = 99; IOExternalMethodArguments sys{in, 0, outScalar, 1, nullptr, 0};
    assert(client->externalMethod(14, &sys) == kIOReturnSuccess && outScalar[0] == 0 && sys.scalarOutputCount == 1);
    IOExternalMethodArguments nosys{in, 0, nullptr, 0, nullptr, 0};
    assert(client->externalMethod(14, &nosys) == kIOReturnBadArgument);
    for (uint32_t sel : {0u, 26u, 27u, 55u, 101u, 102u, 150u}) {
        IOExternalMethodArguments h{nullptr, 0, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(sel, &h) == kIOReturnSuccess);
    }
    // 150 takes nothing and writes nothing. Without room for an output it succeeds; a request for the DSME key is refused (W-575).
    {
        uint8_t extra[4] = {};
        IOExternalMethodArguments scalar{in, 1, nullptr, 0, nullptr, 0}, bytes{nullptr, 0, nullptr, 0, nullptr, 0};
        bytes.structureInput = extra; bytes.structureInputSize = sizeof extra;
        assert(client->externalMethod(150, &scalar) == kIOReturnBadArgument && client->externalMethod(150, &bytes) == kIOReturnBadArgument);
        IOExternalMethodArguments probe{nullptr, 0, outScalar, 1, extra, 0};
        assert(client->externalMethod(150, &probe) == kIOReturnSuccess && !probe.scalarOutputCount && !probe.structureOutputSize);
        // In band, and as libaks asks: 0x4000 bytes, which arrive as the caller's memory. The entitlement changes nothing.
        MockTask asset{{"com.apple.keystore.dsme_access"}, false};
        IOUserClient *entitled = nullptr;
        assert(base->newUserClient(&asset, &asset, 0, nullptr, &entitled) == kIOReturnSuccess && entitled);
        for (IOUserClient *caller : {client, entitled}) {
            uint8_t key[32];
            memset(key, 0xa5, sizeof key);
            IOExternalMethodArguments inBand{nullptr, 0, nullptr, 0, key, sizeof key}, asked{nullptr, 0, nullptr, 0, nullptr, 0};
            assert(caller->externalMethod(150, &inBand) == kIOReturnNotPrivileged && !inBand.structureOutputSize);
            for (uint8_t byte : key) assert(byte == 0xa5);
            IOMemoryDescriptor ool;
            ool.length = 0x4000;
            asked.structureOutputDescriptor = &ool; asked.structureOutputDescriptorSize = 0x4000;
            assert(caller->externalMethod(150, &asked) == kIOReturnNotPrivileged && !asked.structureOutputDescriptorSize && !ool.prepares);
        }
        entitled->release();
    }
    // UniXNU-piano: the bag, lock, password (2..6, 8, 9, 12, 13, 15, 32) and internal state (142) calls need an entitlement this
    // client does not have, and a configuration change (30) its arguments; the SecureToken calls (74..78, 84, 85) do too. fs migration /
    // signing key (49) and 169 (ram1-0408 census, 27.3) stay unanswered. A password check (42) needs its arguments, and an account.
    for (uint32_t sel : {2u, 3u, 4u, 5u, 6u, 8u, 9u, 12u, 13u, 15u, 32u, 74u, 75u, 76u, 77u, 78u, 84u, 85u, 142u}) {
        IOExternalMethodArguments h{nullptr, 0, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(sel, &h) == kIOReturnNotPermitted);
    }
    IOExternalMethodArguments change{nullptr, 0, nullptr, 0, nullptr, 0};
    assert(client->externalMethod(30, &change) == kIOReturnBadArgument);
    {
        static const uint32_t request[] = {2, 0, 0};
        uint64_t check[] = {(uint64_t)-3, 0, (uint64_t)(uintptr_t)request, sizeof request, 0};
        IOExternalMethodArguments none{nullptr, 0, nullptr, 0, nullptr, 0}, asked{check, 5, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(42, &none) == kIOReturnBadArgument && client->externalMethod(42, &asked) == kIOReturnNotPermitted);
    }
    for (uint32_t sel : {49u, 169u}) {
        IOExternalMethodArguments h{nullptr, 0, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(sel, &h) == (IOReturn)0xe00002bc);
    }
    // UniXNU-piano: the fv multiplexer (84) answers anyone's op 0x1a (aks_fv_sidp_status) with the unprovisioned SIDP status, DER
    // SEQUENCE(0x17){ OCTET STRING(0x15) } of 21 zero bytes, what the SEP returns unprovisioned (Setup Assistant's init gate
    // forgives only rc 0/0xe00002e6; a short output buffer decodes the same because the caller pre-zeroes its slots).
    {
        MockTask fileVault{{"com.apple.keystore.filevault"}, false};
        IOUserClient *vault = nullptr;
        assert(base->newUserClient(&fileVault, &fileVault, 0, nullptr, &vault) == kIOReturnSuccess && vault);
        uint64_t fvIn[4] = {0x1a, 0, 0, 0};   // the wire: { op, param, bufferEnd, 0 }
        uint8_t reply[25];
        memset(reply, 0xaa, sizeof reply);   // every one of the 25 bytes must be written
        IOExternalMethodArguments ok{fvIn, 4, nullptr, 0, reply, sizeof reply};
        assert(client->externalMethod(84u, &ok) == kIOReturnSuccess && ok.structureOutputSize == 25);
        static const uint8_t want[25] = {0x30, 0x17, 0x04, 0x15};
        assert(!memcmp(reply, want, sizeof reply) && hex(reply, 25) == "3017" "0415" + std::string(42, '0'));
        // The reply decodes as SEQUENCE{ OCTET STRING(21 zero bytes) }, and a short buffer still succeeds (no output is fine).
        assert(reply[0] == 0x30 && reply[1] == 0x17 && reply[2] == 0x04 && reply[3] == 0x15 && reply[4] == 0 && reply[24] == 0);
        uint8_t tiny[10];
        IOExternalMethodArguments small{fvIn, 4, nullptr, 0, tiny, sizeof tiny};
        assert(client->externalMethod(84u, &small) == kIOReturnSuccess);
        IOExternalMethodArguments none{fvIn, 4, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(84u, &none) == kIOReturnSuccess);
        // Every other fv op is refused without the FileVault entitlement; with it, ownership (0x10, 0x11) is unsupported and the
        // stash path (7, 8, 0xc, 0xd) and the rest get the no-connection code.
        for (uint64_t op : {0x11u, 0x1cu, 7u, 8u, 0xcu, 0xdu, 0u, 0x1bu}) {
            uint64_t other[1] = {op};
            IOExternalMethodArguments refused{other, 1, nullptr, 0, reply, sizeof reply};
            assert(client->externalMethod(84u, &refused) == kIOReturnNotPermitted);
            assert(vault->externalMethod(84u, &refused) == (IOReturn)(op == 0x11 ? 0xe00002e6 : 0xe00002bc));
        }
        IOExternalMethodArguments noScalar{nullptr, 0, nullptr, 0, reply, sizeof reply};
        assert(vault->externalMethod(84u, &noScalar) == (IOReturn)0xe00002bc);
        vault->release();
    }
    uint8_t buffer[0x1000];
    for (uint32_t want : {0u, 1u}) {   // the daemon's own bag, and the screen (-6) nobody has unlocked yet
        in[0] = want ? (uint64_t)-6 : 0;
        for (uint32_t sel : {17u, 35u}) {
            IOExternalMethodArguments s{in, 1, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &s) == kIOReturnSuccess && s.structureOutputSize > 20 && s.structureOutputSize < 200);
            std::map<std::string, int64_t> state;
            assert(decode(buffer, s.structureOutputSize, state));
            assert(state.size() == 10 && state["sls"] == want && state["ss"] == (want ? 0 : 4) && state["bh"] == 0 && state.count("sgpe") && state.count("srcd"));
            // Large outputs come through a descriptor.
            IOMemoryDescriptor descriptor;
            IOExternalMethodArguments d{in, 1, nullptr, 0, nullptr, 0, &descriptor, 0};
            assert(client->externalMethod(sel, &d) == kIOReturnSuccess && d.structureOutputDescriptorSize == s.structureOutputSize);
            std::map<std::string, int64_t> viaDescriptor;
            assert(decode(descriptor.bytes, d.structureOutputDescriptorSize, viaDescriptor) && viaDescriptor == state);
            IOMemoryDescriptor tiny; tiny.length = 10;
            IOExternalMethodArguments td{in, 1, nullptr, 0, nullptr, 0, &tiny, 0};
            assert(client->externalMethod(sel, &td) == kIOReturnNoSpace);
            IOExternalMethodArguments none{nullptr, 0, nullptr, 0, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &none) == kIOReturnSuccess);
            IOExternalMethodArguments small{in, 1, nullptr, 0, buffer, 10};
            assert(client->externalMethod(sel, &small) == kIOReturnNoSpace);
            IOExternalMethodArguments bad{in, 1, outScalar, 1, buffer, sizeof buffer};
            assert(client->externalMethod(sel, &bad) == kIOReturnBadArgument);
        }
    }
    in[0] = 0;
    // Everything else gets the no-connection code; so does a missing argument block.
    for (uint32_t sel : {1u, 16u, 18u, 36u, 73u, 1000u}) {
        IOExternalMethodArguments x{in, 1, outScalar, 1, buffer, sizeof buffer};
        assert(client->externalMethod(sel, &x) == (IOReturn)0xe00002bc);
    }
    assert(client->externalMethod(7, nullptr) == (IOReturn)0xe00002bc);
    // Without an identity no key is derived, and wrapping does not claim that the blob can never be opened.
    {
        haveIdentity = false;
        uint64_t wrapIn[2] = {0, 7}, wrapOut[1] = {0};
        uint8_t key[40], blob[64];
        for (unsigned i = 0; i < sizeof key; ++i) key[i] = (uint8_t)i;
        IOExternalMethodArguments w{wrapIn, 2, wrapOut, 1, blob, sizeof blob, nullptr, 0, key, sizeof key};
        assert(client->externalMethod(10, &w) == kIOReturnNotReady);
        haveIdentity = true;
        // The blob matches the independently computed format and the class comes back unchanged.
        w = IOExternalMethodArguments{wrapIn, 2, wrapOut, 1, blob, sizeof blob, nullptr, 0, key, sizeof key};
        assert(client->externalMethod(10, &w) == kIOReturnSuccess && w.structureOutputSize == 48 && wrapOut[0] == 7);
        assert(hex(blob, 48) == EXPECTED_BLOB);
        uint8_t opened_key[64] = {};
        IOExternalMethodArguments u{wrapIn, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
        assert(client->externalMethod(11, &u) == kIOReturnSuccess && u.structureOutputSize == 40 && !memcmp(opened_key, key, 40));
        // A different stored class opens the same key; the class is not part of the blob.
        uint64_t otherClass[2] = {0, 11};
        IOExternalMethodArguments v{otherClass, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
        assert(client->externalMethod(11, &v) == kIOReturnSuccess);
        // Every changed byte is refused, in the tag and in the ciphertext.
        for (unsigned at : {0u, 7u, 8u, 47u}) {
            blob[at] ^= 1;
            IOExternalMethodArguments bad{wrapIn, 2, nullptr, 0, opened_key, sizeof opened_key, nullptr, 0, blob, 48};
            assert(client->externalMethod(11, &bad) == (IOReturn)0xe00002bc);
            blob[at] ^= 1;
        }
        // Sizes and layouts: 1 and 256 bytes round trip, the rest is refused before any output.
        static uint8_t big[257], wrapped[300], back[300];
        for (size_t n : {size_t(1), size_t(33), size_t(256)}) {
            for (size_t i = 0; i < n; ++i) big[i] = (uint8_t)(i * 3);
            IOExternalMethodArguments r{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, (uint32_t)n};
            assert(client->externalMethod(10, &r) == kIOReturnSuccess && r.structureOutputSize == n + 8);
            IOExternalMethodArguments q{wrapIn, 2, nullptr, 0, back, sizeof back, nullptr, 0, wrapped, r.structureOutputSize};
            assert(client->externalMethod(11, &q) == kIOReturnSuccess && q.structureOutputSize == n && !memcmp(back, big, n));
        }
        IOExternalMethodArguments tooBig{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 257};
        assert(client->externalMethod(10, &tooBig) == kIOReturnBadArgument);
        IOExternalMethodArguments empty{wrapIn, 2, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 0};
        assert(client->externalMethod(10, &empty) == kIOReturnBadArgument);
        IOExternalMethodArguments noScalar{wrapIn, 1, wrapOut, 1, wrapped, sizeof wrapped, nullptr, 0, big, 32};
        assert(client->externalMethod(10, &noScalar) == kIOReturnBadArgument);
        IOExternalMethodArguments shortOut{wrapIn, 2, wrapOut, 1, wrapped, 39, nullptr, 0, big, 32};
        assert(client->externalMethod(10, &shortOut) == kIOReturnNoSpace);
        IOExternalMethodArguments shortBlob{wrapIn, 2, nullptr, 0, back, sizeof back, nullptr, 0, wrapped, 8};
        assert(client->externalMethod(11, &shortBlob) == kIOReturnBadArgument);
        // The bag identifier is stable and the bookkeeping selectors succeed.
        uint8_t uuid[16];
        uint64_t bag[1] = {0};
        IOExternalMethodArguments id{bag, 1, nullptr, 0, uuid, sizeof uuid};
        assert(client->externalMethod(23, &id) == kIOReturnSuccess && id.structureOutputSize == 16 && hex(uuid, 16) == EXPECTED_UUID);
        uint64_t generation[1] = {9};
        IOExternalMethodArguments gen{wrapIn, 2, generation, 1, nullptr, 0};
        assert(client->externalMethod(40, &gen) == kIOReturnSuccess && generation[0] == 0);
        IOExternalMethodArguments flow{bag, 1, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(160, &flow) == kIOReturnSuccess);
    }
    // UniXNU-piano: the configuration (31). libaks asks with the user id and an out-of-line 0x8000-byte buffer and reads
    // the reply with the parser modelled in config_reader.h (reader::libaks); every reader of the result is compared with what it
    // does today, without a configuration (MKBGetDeviceConfigurations returns NULL).
    {
        auto u8 = [](const std::string &s) { return (const uint8_t *)s.data(); };
        // Known-positive control: a Mac's reply reads back whole through both parsers, every key with its type.
        std::string mac = unhex(MAC_REPLY);
        reader::Dict macDict;
        std::map<std::string, std::string> macItems;
        assert(reader::libaks(u8(mac), mac.size(), macDict) && reader::strict(u8(mac), mac.size(), macItems));
        assert(macItems.size() == 9 && macDict.size() == 11);
        assert(macDict.at("GracePeriod").n == reader::kIntMax && macDict.at("MaxUnlockAttempts").n == 10);
        assert(macDict.at("BackOffDelay").n == 5 && macDict.at("ConfigFlags").n == 1);
        assert(macDict.at("PasscodeGeneration").type == 'N');
        assert(macDict.at("EscrowPasscodePeriod").n == 604800 && macDict.at("EscrowTokenPeriod").n == 172800);
        assert(macDict.at("UserUUID").type == 'D' && macDict.at("UserUUID").d.size() == 16);
        assert(macDict.at("GroupUUID").type == 'D' && macDict.at("GroupUUID").d.size() == 16);
        assert(!macDict.at("InactivityRebootEnabled").b && !macDict.at("OnenessAutomaticMode").b);
        assert(reader::keybagdHasUuid(&macDict) && reader::coreCdpHasGeneration(&macDict));
        assert(reader::loginwindowFlagsFound(&macDict));
        assert(!reader::loginwindowMigrates(&macDict, false) && !reader::screenLockEnabled(&macDict));
        assert(reader::sysadminctlStatus(&macDict) == "off" && reader::securityPrivacyScreenLockOff(&macDict));
        // The parsers discriminate: a non-minimal INTEGER passes libaks (as 0) but not the strict reader, and a key length in the
        // long form fails libaks's 2-byte key header check (nothing found).
        std::string loose = unhex("310a3008" "0c026770" "02020000"), longKey = unhex("310a3008" "0c81026770" "020100");
        reader::Dict d1, d2;
        std::map<std::string, std::string> s1, s2;
        assert(reader::libaks(u8(loose), loose.size(), d1) && d1.at("GracePeriod").n == 0);
        assert(!reader::strict(u8(loose), loose.size(), s1));
        assert(reader::libaks(u8(longKey), longKey.size(), d2) && d2.size() == 2);
        assert(!reader::strict(u8(longKey), longKey.size(), s2));

        // The reply as libaks receives it: user id -3 (MKBGetDeviceConfigurations), the caller's 0x8000 bytes, unprepared.
        uint64_t uid[1] = {(uint64_t)-3};
        IOMemoryDescriptor ool;
        ool.length = 0x8000;
        memset(ool.bytes, 0xaa, sizeof ool.bytes);
        IOExternalMethodArguments c{uid, 1, nullptr, 0, nullptr, 0, &ool, 0};
        assert(client->externalMethod(31, &c) == kIOReturnSuccess && c.structureOutputDescriptorSize == 11);
        assert(hex(ool.bytes, 11) == "3109" "3007" "0c026770" "020100" && ool.bytes[11] == 0xaa && ool.bytes[0x7fff] == 0xaa);
        assert(ool.prepares == 1 && ool.completes == 1 && !ool.wired);
        reader::Dict ours;
        std::map<std::string, std::string> items;
        assert(reader::libaks(ool.bytes, c.structureOutputDescriptorSize, ours) &&
               reader::strict(ool.bytes, c.structureOutputDescriptorSize, items));
        assert(items.size() == 1 && items.at("gp") == unhex("020100"));
        assert(ours.size() == 3 && ours.at("GracePeriod").type == 'N' && ours.at("GracePeriod").n == 0);
        assert(!ours.at("InactivityRebootEnabled").b && !ours.at("OnenessAutomaticMode").b);
        // Every reader against today: the Lock Screen pane now opens (showing "immediately") and HomeKit no longer takes the
        // missing grace period for "auto-lock disabled"; loginwindow, sysadminctl, MKBScreenLockEnabled, Privacy & Security,
        // keybagd and CoreCDP see what they see today.
        const reader::Dict *today = nullptr;
        int64_t shown = -1;
        assert(!reader::lockScreenOpens(today, shown) && reader::lockScreenOpens(&ours, shown) && shown == 0);
        assert(reader::loginwindowGracePeriod(today) == 0 && reader::loginwindowGracePeriod(&ours) == 0);
        for (bool done : {false, true})
            assert(reader::loginwindowMigrates(today, done) == reader::loginwindowMigrates(&ours, done));
        assert(!reader::loginwindowFlagsFound(&ours));
        assert(reader::screenLockEnabled(today) && reader::screenLockEnabled(&ours));
        assert(reader::sysadminctlStatus(today) == "immediate" && reader::sysadminctlStatus(&ours) == "immediate");
        assert(!reader::securityPrivacyScreenLockOff(today) && !reader::securityPrivacyScreenLockOff(&ours));
        assert(reader::homeKitAutoLockDisabled(today) && !reader::homeKitAutoLockDisabled(&ours));
        assert(!reader::keybagdHasUuid(today) && !reader::keybagdHasUuid(&ours));
        assert(!reader::coreCdpHasGeneration(today) && !reader::coreCdpHasGeneration(&ours));
        // Why no ConfigFlags: without bit 0 (grace period set) loginwindow would migrate at every login, erasing the user's
        // screensaver password settings; with it, loginwindow would skip its own one-time decision.
        reader::Value flags;
        flags.type = 'N';
        reader::Dict withFlags = ours;
        withFlags["ConfigFlags"] = flags;
        assert(reader::loginwindowMigrates(&withFlags, true));
        withFlags["ConfigFlags"].n = 1;
        assert(!reader::loginwindowMigrates(&withFlags, false));

        // In-band buffers (4096 bytes or less): exact and oversized succeed and write 11 bytes; short, empty and missing ones are
        // refused before any byte is written.
        uint8_t small[32];
        for (uint32_t size : {11u, 32u}) {
            memset(small, 0xaa, sizeof small);
            IOExternalMethodArguments b{uid, 1, nullptr, 0, small, size};
            assert(client->externalMethod(31, &b) == kIOReturnSuccess && b.structureOutputSize == 11);
            assert(hex(small, 11) == "31093007" "0c026770" "020100" && small[11] == 0xaa);
        }
        for (uint32_t size : {10u, 1u, 0u}) {
            memset(small, 0xaa, sizeof small);
            IOExternalMethodArguments b{uid, 1, nullptr, 0, small, size};
            assert(client->externalMethod(31, &b) == kIOReturnNoSpace && b.structureOutputSize == size);
            for (uint8_t byte : small) assert(byte == 0xaa);
        }
        IOExternalMethodArguments noBuffer{uid, 1, nullptr, 0, nullptr, 0};
        assert(client->externalMethod(31, &noBuffer) == kIOReturnNoSpace && !noBuffer.structureOutputSize);
        // Descriptors: exact, too short (refused before wiring), failing to wire (its code, nothing reported), a short copy
        // (an I/O error, unwired again).
        IOMemoryDescriptor exact;
        exact.length = 11;
        IOExternalMethodArguments e{uid, 1, nullptr, 0, nullptr, 0, &exact, 0};
        assert(client->externalMethod(31, &e) == kIOReturnSuccess && e.structureOutputDescriptorSize == 11);
        assert(exact.prepares == 1 && exact.completes == 1 && !exact.wired);
        assert(hex(exact.bytes, 11) == "31093007" "0c026770" "020100");
        IOMemoryDescriptor shortOol;
        shortOol.length = 10;
        memset(shortOol.bytes, 0xaa, 16);
        IOExternalMethodArguments s{uid, 1, nullptr, 0, nullptr, 0, &shortOol, 0};
        assert(client->externalMethod(31, &s) == kIOReturnNoSpace && !s.structureOutputDescriptorSize && !shortOol.prepares);
        assert(shortOol.bytes[0] == 0xaa && shortOol.bytes[9] == 0xaa);
        IOMemoryDescriptor emptyOol;
        emptyOol.length = 0;
        IOExternalMethodArguments z{uid, 1, nullptr, 0, nullptr, 0, &emptyOol, 0};
        assert(client->externalMethod(31, &z) == kIOReturnNoSpace && !z.structureOutputDescriptorSize && !emptyOol.prepares);
        IOMemoryDescriptor unwired;
        unwired.length = 0x8000;
        unwired.prepareResult = kIOReturnVMError;
        memset(unwired.bytes, 0xaa, 16);
        IOExternalMethodArguments u{uid, 1, nullptr, 0, nullptr, 0, &unwired, 0};
        assert(client->externalMethod(31, &u) == kIOReturnVMError && !u.structureOutputDescriptorSize);
        assert(unwired.prepares == 1 && !unwired.completes && !unwired.wired && unwired.bytes[0] == 0xaa);
        IOMemoryDescriptor partial;
        partial.length = 0x8000;
        partial.shortCopy = true;
        IOExternalMethodArguments p{uid, 1, nullptr, 0, nullptr, 0, &partial, 0};
        assert(client->externalMethod(31, &p) == kIOReturnIOError && !p.structureOutputDescriptorSize);
        assert(partial.prepares == 1 && partial.completes == 1 && !partial.wired);
        // Request shape (as 17/35): at most the one scalar in, no scalar out; a structure input is not read.
        uint64_t two[2] = {(uint64_t)-3, 0}, scalarOut[1] = {7};
        IOMemoryDescriptor any;
        any.length = 0x8000;
        IOExternalMethodArguments twoIn{two, 2, nullptr, 0, nullptr, 0, &any, 0};
        assert(client->externalMethod(31, &twoIn) == kIOReturnBadArgument && !any.prepares);
        IOExternalMethodArguments withOut{uid, 1, scalarOut, 1, nullptr, 0, &any, 0};
        assert(client->externalMethod(31, &withOut) == kIOReturnBadArgument && scalarOut[0] == 7 && !any.prepares);
        IOExternalMethodArguments noIn{nullptr, 0, nullptr, 0, nullptr, 0, &any, 0};
        assert(client->externalMethod(31, &noIn) == kIOReturnSuccess && noIn.structureOutputDescriptorSize == 11);
        uint8_t ignored[4] = {1, 2, 3, 4};
        IOExternalMethodArguments withStruct{uid, 1, nullptr, 0, nullptr, 0, &any, 0, ignored, sizeof ignored};
        assert(client->externalMethod(31, &withStruct) == kIOReturnSuccess && withStruct.structureOutputDescriptorSize == 11);
        assert(any.prepares == 2 && any.completes == 2 && !any.wired);
        // The encoder: 0 (refused) below 11 bytes, null buffer included; the state reply (17/35) is byte for byte the pinned one.
        uint8_t enc[200];
        for (size_t capacity : {size_t(0), size_t(1), size_t(10)}) assert(encodeConfiguration(enc, capacity, false, 0) == 0);
        assert(encodeConfiguration(nullptr, 0, false, 0) == 0);
        assert(encodeConfiguration(enc, 11, false, 0) == 11 && encodeConfiguration(enc, sizeof enc, false, 0) == 11);
        size_t stateBytes = encodeState(enc, sizeof enc, 4, 0, 0);
        assert(hex(enc, stateBytes) == STATE0);
        stateBytes = encodeState(enc, sizeof enc, 0, 1, 0);
        assert(hex(enc, stateBytes) == STATE1);
    }
    assert(client->clientClose() == kIOReturnSuccess && static_cast<IOUserClient *>(client)->terminated);
    assert(calls > 10);
    client->release();
    device->release();
    assert(!gAllocated && gCalls.empty());
    enabled = true;
    AppleKeyStore failed;
    failed.baseOK = false;
    assert(!failed.start(nullptr) && !failed.publications && !failed.properties);
    for (unsigned which : {1u, 2u, 3u}) {
        AppleKeyStore propertyFailure;
        propertyFailure.failProperty = which;
        assert(!propertyFailure.start(nullptr));
        assert(!propertyFailure.publications && propertyFailure.stops == 1);
    }
''').replace('EXPECTED_BLOB', '"' + expected_blob + '"').replace('EXPECTED_UUID', '"' + expected_uuid + '"')
      .replace('MAC_REPLY', '"' + mac_reply.hex() + '"').replace('STATE0', '"' + state_reply[0] + '"')
      .replace('STATE1', '"' + state_reply[1] + '"'))
    (work / "config_reader.h").write_text(CONFIG_READER)

    def check(name, flags):
        built = build(work, [work / "test.cpp"], work / name, flags)
        assert built.returncode == 0, built.stdout + built.stderr
        subprocess.run([str(work / name)], check=True)

    def survives(number, name, edits):
        package = work / f"mutant{number}" / "AppleKeyStoreState"
        package.mkdir(parents=True)
        for source in PACKAGE.glob("*.h"):
            shutil.copy(source, package)
        texts = {file: (PACKAGE / file).read_text() for file in ("NativeKeyStoreEvents.cpp", "KeyStoreDer.h", "KeyStoreCall.h")}
        for file, old, new in edits:
            assert texts[file].count(old) == 1, f"mutant {name}: text found {texts[file].count(old)} times"
            texts[file] = texts[file].replace(old, new)
        for file, text in texts.items():
            (package / file).write_text(text)
        shutil.copy(work / "test.cpp", package)
        built = build(work, [package / "test.cpp"], package / "test", ("-O0", "-Wno-unused"), package)
        assert built.returncode == 0, f"mutant {name} does not build: {built.stderr}"
        killed = subprocess.run([str(package / "test")], capture_output=True).returncode != 0
        print(f"mutant {name}: {'killed' if killed else 'SURVIVED'}", flush=True)
        return not killed

    with ThreadPoolExecutor(4) as jobs:
        for each in [jobs.submit(check, "plain", PLAIN), jobs.submit(check, "sanitized", SANITIZED)]:
            each.result()
        if "--mutants" in sys.argv[1:]:
            # Each mutant: (name, [(file, text, replacement)]). Each must build and fail.
            driver, der, io = "NativeKeyStoreEvents.cpp", "KeyStoreDer.h", "KeyStoreCall.h"
            reply = 'encodeSet(entries + 1, 1, out, capacity);'
            shape = "BadArgument;\n        uint32_t uid = 0;\n        int64_t delay = 0;"
            mutants = [
                ("lost locked state", [(driver, "screen.locked ? 1 : screen.locking", "screen.locking")]),
                ("key gq", [(driver, '{"gp", saved', '{"gq", saved')]),
                ("grace period 300 s", [(driver, "kGracePeriodImmediate = 0;", "kGracePeriodImmediate = 300;")]),
                ("screen lock off", [(driver, "kGracePeriodImmediate = 0;", "kGracePeriodImmediate = 0x7fffffff;")]),
                ("adds cf=1", [(driver, reply, "encodeSet(entries, 2, out, capacity);")]),
                ("selector 33", [(driver, "kSelConfiguration = 31;", "kSelConfiguration = 33;")]),
                ("SEQUENCE for SET", [(der, "w.put(0x31); w.len(total);\n    for", "w.put(0x30); w.len(total);\n    for")]),
                ("non-minimal INTEGER", [(der, "while (start < 7 && raw", "while (start < 6 && raw")]),
                ("the probe takes inputs", [(driver, "if (args->scalarInputCount || args->structureInputSize || args->structureInputDescriptor) return kIOReturnBadArgument;", "")]),
                ("an empty DSME key", [(driver, "wantsKey ? kIOReturnNotPrivileged : kIOReturnSuccess", "kIOReturnSuccess")]),
                ("the probe refused", [(driver, "wantsKey ? kIOReturnNotPrivileged : kIOReturnSuccess", "kIOReturnNotPrivileged")]),
                ("a large output is a probe", [(driver, "wantsKey = args->structureOutputDescriptor || ", "wantsKey = ")]),
                ("no prepare", [(io, "IOReturn wired = out->prepare(kIODirectionIn);", "IOReturn wired = kIOReturnSuccess;")]),
                ("no complete", [(io, "out->complete(kIODirectionIn);", "")]),
                ("short copy accepted", [(io, "if (written != n) return kIOReturnIOError;", "(void)written;")]),
                ("no descriptor bound", [(io, "if (n > out->getLength()) return kIOReturnNoSpace;", "")]),
                ("no in-band bound", [(io, "if (!args->structureOutput || n > args->structureOutputSize)", "if (!args->structureOutput)")]),
                ("request shape unchecked", [(driver, "if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) return kIOReturn" + shape,
                                              "if (args->scalarInputCount > 2) return kIOReturn" + shape)]),
            ]
            results = [jobs.submit(survives, number, *mutant) for number, mutant in enumerate(mutants)]
            survivors = [mutant[0] for mutant, result in zip(mutants, results) if result.result()]
            assert not survivors, f"mutants survived: {survivors}"
            print(f"PASS: {len(mutants)} of {len(mutants)} mutants killed")
print("PASS: disabled publication, software state, refusal boundaries, wrapped-key format and configuration (plain and ASan/UBSan builds)")
