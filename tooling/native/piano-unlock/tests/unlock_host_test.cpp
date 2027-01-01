// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
//
// Real-source Mac host unit tests for Xiaomi Pad 8 Pro (piano) PianoUnlockCore.h (ASan + UBSan).
// Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release tests/unlock_host_test.cpp (see NOTICE).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "PianoUnlockCore.h"

using namespace piano_unlock;

static const char *kStockConsolePlist =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "\t<key>class</key>\n"
    "\t<string>evaluate-mechanisms</string>\n"
    "\t<key>mechanisms</key>\n"
    "\t<array>\n"
    "\t\t<string>builtin:prelogin</string>\n"
    "\t\t<string>builtin:policy-banner</string>\n"
    "\t\t<string>loginwindow:login</string>\n"
    "\t\t<string>builtin:login-begin</string>\n"
    "\t\t<string>builtin:reset-password,privileged</string>\n"
    "\t\t<string>loginwindow:FDESupport,privileged</string>\n"
    "\t\t<string>builtin:forward-login,privileged</string>\n"
    "\t\t<string>builtin:auto-login,privileged</string>\n"
    "\t\t<string>builtin:authenticate,privileged</string>\n"
    "\t\t<string>builtin:login-success</string>\n"
    "\t\t<string>loginwindow:success</string>\n"
    "\t\t<string>HomeDirMechanism:login,privileged</string>\n"
    "\t\t<string>HomeDirMechanism:status</string>\n"
    "\t\t<string>MCXMechanism:login</string>\n"
    "\t\t<string>CryptoTokenKit:login</string>\n"
    "\t\t<string>loginwindow:done</string>\n"
    "\t</array>\n"
    "</dict>\n"
    "</plist>\n";

static const char *kStockMechanism = "loginwindow:login";
static const char *kPluginMechanism = "PianoUnlock:pin";

static int gPassed = 0;
static int gFailed = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++gFailed;                                                        \
            return;                                                           \
        }                                                                     \
    } while (0)

static std::vector<uint8_t> hexBytes(const char *hex) {
    std::vector<uint8_t> out;
    if (!fromHex(hex, out)) std::abort();
    return out;
}

// -----------------------------------------------------------------------------
// Suite 1: SHA-256 / HMAC-SHA256 / PBKDF2-HMAC-SHA256 official RFC/FIPS vectors
// -----------------------------------------------------------------------------
static void testCryptoHashAndPbkdf2() {
    uint8_t d[32];
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3, d);
    CHECK(toHex(d, 32) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "SHA-256('abc') mismatch");

    sha256(nullptr, 0, d);
    CHECK(toHex(d, 32) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
          "SHA-256('') mismatch");

    // Multi-block SHA-256 (FIPS 180-4 448-bit vector)
    const char *m448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    sha256(reinterpret_cast<const uint8_t *>(m448), std::strlen(m448), d);
    CHECK(toHex(d, 32) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
          "SHA-256 448-bit multi-block mismatch");

    // RFC 4231 Test Case 2: key="Jefe", data="what do ya want for nothing?"
    const char *k2 = "Jefe";
    const char *m2 = "what do ya want for nothing?";
    hmacSha256(reinterpret_cast<const uint8_t *>(k2), std::strlen(k2),
               reinterpret_cast<const uint8_t *>(m2), std::strlen(m2), d);
    CHECK(toHex(d, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
          "HMAC-SHA256 RFC4231 TC2 mismatch");

    // PBKDF2-HMAC-SHA256 official vectors (RFC 6070 / draft-josefsson-pbkdf2-test-vectors)
    const char *rfcWord = "password";
    const char *rfcSalt = "salt";
    uint8_t dk[32];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(rfcWord), 8,
                     reinterpret_cast<const uint8_t *>(rfcSalt), 4, 1, dk, 32);
    CHECK(toHex(dk, 32) == "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b",
          "PBKDF2-HMAC-SHA256 c=1 mismatch");

    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(rfcWord), 8,
                     reinterpret_cast<const uint8_t *>(rfcSalt), 4, 2, dk, 32);
    CHECK(toHex(dk, 32) == "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43",
          "PBKDF2-HMAC-SHA256 c=2 mismatch");

    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(rfcWord), 8,
                     reinterpret_cast<const uint8_t *>(rfcSalt), 4, 4096, dk, 32);
    CHECK(toHex(dk, 32) == "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a",
          "PBKDF2-HMAC-SHA256 c=4096 mismatch");

    // Enrollment iteration floor (>= 150,000 enforced)
    CHECK(kDefaultPbkdf2Iters >= 150000u && kMinEnrollPbkdf2Iters == 150000u,
          "default PBKDF2 iterations must be >= 150000");
    CHECK(!validateEnrollIterations(10000u), "10000 iterations rejected for enrollment");
    CHECK(!validateEnrollIterations(149999u), "149999 iterations rejected for enrollment");
    CHECK(validateEnrollIterations(150000u), "150000 iterations accepted for enrollment");
    CHECK(validateEnrollIterations(300000u), "300000 iterations accepted for enrollment");
    CHECK(!validateEnrollIterations(1000001u), "a count that outlasts the plugin's verify timeout is rejected");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 2: NIST SP 800-38D AES-256-GCM official test vectors + tamper checks
// -----------------------------------------------------------------------------
static void testAes256GcmVectors() {
    // GCM Test Case 13: 256-bit key=0, IV=0, P=empty, A=empty
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        std::vector<uint8_t> ct;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, nullptr, 0, ct, tag), "GCM TC13 encrypt");
        CHECK(ct.empty(), "GCM TC13 ct empty");
        CHECK(toHex(tag, 16) == "530f8afbc74536b9a963b4f1c4cb738b", "GCM TC13 tag mismatch");
    }

    // GCM Test Case 14: 256-bit key=0, IV=0, P=16 zero bytes, A=empty
    {
        uint8_t key[32] = {};
        uint8_t iv[12] = {};
        uint8_t pt[16] = {};
        std::vector<uint8_t> ct, outPt;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key, iv, nullptr, 0, pt, 16, ct, tag), "GCM TC14 encrypt");
        CHECK(toHex(ct.data(), ct.size()) == "cea7403d4d606b6e074ec5d3baf39d18", "GCM TC14 ct mismatch");
        CHECK(toHex(tag, 16) == "d0d1c8a799996bf0265b98b5d48ab919", "GCM TC14 tag mismatch");
        CHECK(aes256GcmDecrypt(key, iv, nullptr, 0, ct.data(), ct.size(), tag, outPt), "GCM TC14 decrypt");
        CHECK(outPt.size() == 16 && std::memcmp(outPt.data(), pt, 16) == 0, "GCM TC14 pt match");
    }

    // GCM Test Case 16: 256-bit key, 96-bit IV, 60-byte PT, 20-byte AAD
    {
        auto key = hexBytes("feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308");
        auto iv  = hexBytes("cafebabefacedbaddecaf888");
        auto aad = hexBytes("feedfacedeadbeeffeedfacedeadbeefabaddad2");
        auto pt  = hexBytes("d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a72"
                            "1c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39");
        std::vector<uint8_t> ct, dec;
        uint8_t tag[16];
        CHECK(aes256GcmEncrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               pt.data(), pt.size(), ct, tag), "GCM TC16 encrypt");
        CHECK(toHex(ct.data(), ct.size()) ==
              "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa"
              "8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
              "GCM TC16 ct mismatch");
        CHECK(toHex(tag, 16) == "76fc6ece0f4e1768cddf8853bb2d551b", "GCM TC16 tag mismatch");
        CHECK(aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                               ct.data(), ct.size(), tag, dec), "GCM TC16 decrypt");
        CHECK(dec == pt, "GCM TC16 pt mismatch");

        ct[7] ^= 0x01u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered CT must fail");
        ct[7] ^= 0x01u;

        aad[3] ^= 0x80u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered AAD must fail");
        aad[3] ^= 0x80u;

        tag[15] ^= 0x04u;
        CHECK(!aes256GcmDecrypt(key.data(), iv.data(), aad.data(), aad.size(),
                                ct.data(), ct.size(), tag, dec), "GCM tampered Tag must fail");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 3: PIN Normalization Boundaries (4..8 digits, 4 & 6 primary)
// -----------------------------------------------------------------------------
static void testPinNormalization() {
    std::string out;
    CHECK(normalizePin("1234", out) && out == "1234", "4-digit PIN valid");
    CHECK(normalizePin("000000", out) && out == "000000", "6-digit PIN valid");
    CHECK(normalizePin("98765432", out) && out == "98765432", "8-digit PIN valid");
    CHECK(!normalizePin("", out), "empty PIN rejected");
    CHECK(!normalizePin("123", out), "3-digit PIN rejected");
    CHECK(!normalizePin("123456789", out), "9-digit PIN rejected");
    CHECK(!normalizePin("12a4", out), "non-digit PIN rejected");
    CHECK(!normalizePin("12 4", out), "space in PIN rejected");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 4: 3x3 Pattern Normalization (All 8 Collinear Pairs, Both Directions)
// -----------------------------------------------------------------------------
static void testPatternNormalization() {
    struct Pair { uint8_t a, b, mid; };
    static constexpr Pair kAll8[8] = {
        {0, 2, 1}, {3, 5, 4}, {6, 8, 7}, // horizontal
        {0, 6, 3}, {1, 7, 4}, {2, 8, 5}, // vertical
        {0, 8, 4}, {2, 6, 4},            // diagonal
    };
    for (const auto &p : kAll8) {
        CHECK(patternMidpoint(p.a, p.b) == p.mid, "midpoint forward");
        CHECK(patternMidpoint(p.b, p.a) == p.mid, "midpoint reverse");
        uint8_t extra = 0;
        for (uint8_t c = 0; c <= 8; ++c) {
            if (c != p.a && c != p.b && c != p.mid) { extra = c; break; }
        }
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({p.a, p.b, extra}, norm), "jump auto-inserts midpoint to reach >=4 nodes");
        CHECK(norm.size() >= 4u && norm[0] == p.a && norm[1] == p.mid && norm[2] == p.b,
              "midpoint inserted in exact order");
    }

    // Already-visited midpoint is NOT duplicated
    {
        std::vector<uint8_t> norm;
        CHECK(normalizePattern({4, 0, 8, 7}, norm), "visited midpoint skip");
        std::vector<uint8_t> exp = {4, 0, 8, 7};
        CHECK(norm == exp, "visited midpoint not duplicated");
    }

    // Duplicates deduplicated; <4 unique nodes rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 0, 1, 2}, norm), "only 3 unique nodes must fail");
        CHECK(normalizePattern({0, 0, 1, 2, 2, 5}, norm), "dedup to 4 nodes valid");
        CHECK(patternToCanonicalString(norm) == "0-1-2-5", "canonical string format");
    }

    // Invalid node > 8 rejected
    {
        std::vector<uint8_t> norm;
        CHECK(!normalizePattern({0, 1, 2, 9}, norm), "node 9 rejected");
    }

    // String parsing (hyphen, comma, space)
    {
        std::vector<uint8_t> raw, norm;
        CHECK(parsePatternString("0-2-8-6", raw), "parse hyphen pattern");
        CHECK(normalizePattern(raw, norm), "normalize 0-2-8-6");
        CHECK(patternToCanonicalString(norm) == "0-1-2-5-8-7-6", "perimeter jump chain");
        CHECK(parsePatternString("0, 1, 2, 5", raw) && normalizePattern(raw, norm) &&
              patternToCanonicalString(norm) == "0-1-2-5", "comma/space pattern parse");
        CHECK(!parsePatternString("0-9-1-2", raw), "parse rejects '9'");
        CHECK(!parsePatternString("0-a-1-2", raw), "parse rejects 'a'");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 5: Vault v1 Encrypt / Decrypt / JSON Round-trip / Tamper & 150k PBKDF2
// -----------------------------------------------------------------------------
static void testVaultRoundTripAndTamper() {
    const std::string user = "macos";
    const std::string uuid = "00000000-1111-2222-3333-444444444444";
    const std::string sampleAccountCred = "exampleVaultLoginPhrase2026";
    const uint8_t salt1[kSaltLen] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint8_t iv1[kIvLen]     = {10,11,12,13,14,15,16,17,18,19,20,21};
    const uint8_t salt2[kSaltLen] = {21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36};
    const uint8_t iv2[kIvLen]     = {31,32,33,34,35,36,37,38,39,40,41,42};

    VaultEnvelope env;
    env.username = user;
    env.defaultMode = "pin";
    env.handedness = "right";
    env.hidePattern = true;

    CHECK(encryptSlot("258046", sampleAccountCred, user, uuid, "pin", salt1, iv1, kMinPbkdf2Iters, env.pinSlot),
          "encrypt 6-digit pin slot");
    env.pinSlot.pinLength = 6u;

    std::vector<uint8_t> normPat;
    CHECK(normalizePattern({0, 2, 6, 8}, normPat), "normalize pat");
    std::string patStr = patternToCanonicalString(normPat);
    CHECK(encryptSlot(patStr, sampleAccountCred, user, uuid, "pattern", salt2, iv2, kMinPbkdf2Iters, env.patternSlot),
          "encrypt pattern slot");

    CHECK(!newPatternShowsFirst(env), "a changed pattern keeps what the user shows first");
    env.patternSlot.enabled = false;
    CHECK(newPatternShowsFirst(env), "a new pattern beside a PIN is shown first");
    env.patternSlot.enabled = true;
    env.pinSlot.enabled = false;
    CHECK(newPatternShowsFirst(env), "a pattern without a PIN is shown first");
    env.pinSlot.enabled = true;

    std::string json = serializeVaultJson(env);
    CHECK(json.find(sampleAccountCred) == std::string::npos, "vault json must not contain plaintext credential");
    CHECK(json.find("258046") == std::string::npos, "vault json must not contain plaintext PIN");

    VaultEnvelope parsed;
    CHECK(parseVaultJson(json, parsed), "parse serialized vault json");
    CHECK(parsed.username == user && parsed.handedness == "right" && parsed.hidePattern == true,
          "vault metadata preserved");
    CHECK(parsed.pinSlot.enabled && parsed.pinSlot.pinLength == 6u && parsed.patternSlot.enabled,
          "vault slots preserved");

    std::string outCred;
    CHECK(decryptSlot(parsed.pinSlot, "258046", user, uuid, parsed.version, "pin", outCred),
          "decrypt pin slot OK");
    CHECK(outCred == sampleAccountCred, "pin decrypted credential exact match");

    CHECK(decryptSlot(parsed.patternSlot, patStr, user, uuid, parsed.version, "pattern", outCred),
          "decrypt pattern slot OK");
    CHECK(outCred == sampleAccountCred, "pattern decrypted credential exact match");

    // Wrong PIN must fail & wipe outCred
    CHECK(!decryptSlot(parsed.pinSlot, "258047", user, uuid, parsed.version, "pin", outCred),
          "wrong PIN rejected");
    CHECK(outCred.empty(), "outCred cleared on wrong PIN");

    // Wrong HW UUID (AAD mismatch) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "258046", user, "99999999-9999-9999-9999-999999999999",
                       parsed.version, "pin", outCred),
          "wrong hw_uuid AAD rejected");

    // Wrong slot name (cross-slot replay attack) must fail
    CHECK(!decryptSlot(parsed.pinSlot, "258046", user, uuid, parsed.version, "pattern", outCred),
          "cross-slot replay rejected");

    // Tampered ciphertext must fail
    parsed.pinSlot.ciphertext[0] ^= 0xffu;
    CHECK(!decryptSlot(parsed.pinSlot, "258046", user, uuid, parsed.version, "pin", outCred),
          "tampered vault ciphertext rejected");

    // Corrupt / truncated JSON must fail gracefully
    VaultEnvelope bad;
    CHECK(!parseVaultJson("", bad), "empty json rejected");
    CHECK(!parseVaultJson("{corrupt", bad), "truncated json rejected");
    CHECK(!parseVaultJson("{\"version\": 99, \"username\": \"macos\"}", bad), "bad version rejected");
    CHECK(!parseVaultJson(json.substr(0, json.size() / 2), bad), "half-truncated json rejected");

    // Full production >= 150,000-iteration PBKDF2-HMAC-SHA256 round-trip
    VaultSlot prodSlot;
    CHECK(encryptSlot("1357", sampleAccountCred, user, uuid, "pin", salt1, iv1, kDefaultPbkdf2Iters, prodSlot),
          "150k PBKDF2 encrypt");
    CHECK(prodSlot.iterations == 150000u, "production slot records 150000 iterations");
    CHECK(decryptSlot(prodSlot, "1357", user, uuid, kVaultVersion, "pin", outCred) && outCred == sampleAccountCred,
          "150k PBKDF2 decrypt");

    secureZeroString(outCred);
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 6: Exponential Backoff Lockout State Machine + Clock Rollback Guard
// -----------------------------------------------------------------------------
static void testExponentialLockoutStateMachine() {
    CHECK(computeExponentialCooldownSec(1u) == 0u, "fail 1 -> 0s");
    CHECK(computeExponentialCooldownSec(4u) == 0u, "fail 4 -> 0s");
    CHECK(computeExponentialCooldownSec(5u) == 30u, "fail 5 -> 30s");
    CHECK(computeExponentialCooldownSec(6u) == 60u, "fail 6 -> 60s");
    CHECK(computeExponentialCooldownSec(7u) == 120u, "fail 7 -> 120s");
    CHECK(computeExponentialCooldownSec(8u) == 240u, "fail 8 -> 240s");
    CHECK(computeExponentialCooldownSec(9u) == 480u, "fail 9 -> 480s");
    CHECK(computeExponentialCooldownSec(10u) == 0u, "fail 10 -> forceNativePassword");

    LockoutState st;
    int64_t t = 1797336000;

    // 1..4 failures: no cooldown yet
    for (uint32_t i = 1; i <= 4; ++i) {
        auto d = recordFailedAttempt(st, t + static_cast<int64_t>(i));
        CHECK(d.allowed && !d.forceNativePassword && d.cooldownRemaining == 0u,
              "fails 1..4 should not lock out");
        CHECK(d.failCount == i && d.triesUntilNextLock == (5u - i), "remaining tries accurate");
    }

    // 5th failure -> 30s cooldown
    t += 10;
    auto d5 = recordFailedAttempt(st, t);
    CHECK(!d5.allowed && !d5.forceNativePassword && d5.cooldownRemaining == 30u,
          "5th fail triggers 30s cooldown");

    // 15s later -> 15s remaining
    auto mid = evaluateLockout(st, t + 15);
    CHECK(!mid.allowed && mid.cooldownRemaining == 15u, "mid-cooldown 15s remaining");

    // Clock rollback attack (system clock rolled back 1 hour!) -> MUST NOT bypass cooldown!
    auto rb = evaluateLockout(st, t - 3600);
    CHECK(!rb.allowed && rb.cooldownRemaining == 30u, "clock rollback must not bypass cooldown");

    // 30s elapsed -> allowed again
    auto after30 = evaluateLockout(st, t + 30);
    CHECK(after30.allowed && after30.cooldownRemaining == 0u, "allowed after 30s cooldown");

    // Exponential schedule: 6->60s, 7->120s, 8->240s, 9->480s
    static constexpr uint32_t kExpectedCd[] = {60u, 120u, 240u, 480u};
    for (int idx = 0; idx < 4; ++idx) {
        t += 600;
        auto di = recordFailedAttempt(st, t);
        CHECK(!di.allowed && !di.forceNativePassword && di.cooldownRemaining == kExpectedCd[idx],
              "exponential backoff tier mismatch");
    }

    // 10th failure -> forceNativePassword = true!
    t += 600;
    auto d10 = recordFailedAttempt(st, t);
    CHECK(!d10.allowed && d10.forceNativePassword, "10th fail forces native macOS password");

    // JSON persistence round-trip
    std::string ljson = serializeLockoutJson(st);
    LockoutState parsed;
    CHECK(parseLockoutJson(ljson, parsed), "parse lockout json");
    CHECK(parsed.failCount == 10u && parsed.forceNativePassword, "lockout persisted accurately");

    // Successful native auth resets everything
    recordSuccessfulAuth(parsed, t + 900);
    auto clean = evaluateLockout(parsed, t + 901);
    CHECK(clean.allowed && !clean.forceNativePassword && clean.failCount == 0u && clean.triesUntilNextLock == 5u,
          "successful auth clears lockout");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 7: Cold-Boot Dev AutoLogin (/etc/kcpassword decode + boot-args + policy)
// -----------------------------------------------------------------------------
static void testColdBootDevAutoLogin() {
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    auto encodeKc = [](const std::string &plainStr, bool randomTail) {
        std::vector<uint8_t> plain(plainStr.begin(), plainStr.end());
        plain.push_back(0u);
        while ((plain.size() % 12u) != 0u) {
            plain.push_back(randomTail ? static_cast<uint8_t>(0x5Au + plain.size()) : 0u);
        }
        std::vector<uint8_t> out(plain.size());
        for (size_t i = 0; i < plain.size(); ++i) {
            out[i] = static_cast<uint8_t>(plain[i] ^ kKey[i % 11u]);
        }
        return out;
    };

    {
        auto raw = encodeKc("macos", false);
        CHECK(raw.size() == 12u, "kcpassword 12B block padding");
        CHECK(raw[0] == (static_cast<uint8_t>('m') ^ 0x7Du), "kcpassword byte 0");
        CHECK(raw[5] == 0xBCu, "kcpassword NUL terminator byte");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec) && dec == "macos",
              "short kcpassword exact match");
    }

    {
        const std::string longCred = "exampleLongBootPhraseForTest2026";
        auto raw = encodeKc(longCred, true);
        CHECK(raw.size() == 36u, "long kcpassword 36B padded");
        std::string dec;
        CHECK(decodeKcPassword(raw.data(), raw.size(), dec) && dec == longCred,
              "long kcpassword exact match across key wrap + random tail");
    }

    {
        std::string dec = "stale";
        CHECK(!decodeKcPassword(nullptr, 0, dec) && dec.empty(), "null kcpassword rejected");
        auto emptyRaw = encodeKc("", false);
        CHECK(!decodeKcPassword(emptyRaw.data(), emptyRaw.size(), dec) && dec.empty(),
              "empty kcpassword rejected");
    }

    CHECK(bootArgsHasFlag("cpus=8 autologin=1 bt=1", "autologin", "1"), "middle autologin=1");
    CHECK(bootArgsHasFlag("autologin=1", "autologin", "1"), "solo autologin=1");
    CHECK(bootArgsHasFlag("cpus=8\tautologin=1\n", "autologin", "1"), "whitespace-delimited autologin=1");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=0 bt=1", "autologin", "1"), "autologin=0 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 autologin=10 bt=1", "autologin", "1"), "autologin=10 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 no-autologin=1 bt=1", "autologin", "1"), "no-autologin=1 rejected");
    CHECK(!bootArgsHasFlag("cpus=8 bt=1", "autologin", "1"), "absent autologin rejected");

    CHECK(shouldAllowColdBootAutoLogin(true, true, false, true), "all 4 guards pass");
    CHECK(!shouldAllowColdBootAutoLogin(false, true, false, true), "boot-arg OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, false, false, true), "tablet autologin OFF blocks autologin");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, true, true), "already used this boot blocks lockscreen bypass");
    CHECK(!shouldAllowColdBootAutoLogin(true, true, false, false), "non-SecurityAgentHelper peer rejected");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 8: Xiaomi Pad 8 Pro (3200x2136) Display Alignment & HiDPI Selection
// -----------------------------------------------------------------------------
static void testPianoDisplayAlignment() {
    CHECK(kPianoNativeLongPx == 3200u && kPianoNativeShortPx == 2136u,
          "Xiaomi Pad 8 Pro native 3200x2136 Retina constants");

    CHECK(normalizeDisplayRotationDeg(0) == 0u, "norm 0");
    CHECK(normalizeDisplayRotationDeg(90) == 90u, "norm 90");
    CHECK(normalizeDisplayRotationDeg(180) == 180u, "norm 180");
    CHECK(normalizeDisplayRotationDeg(270) == 270u, "norm 270");
    CHECK(normalizeDisplayRotationDeg(360) == 0u, "norm 360");
    CHECK(normalizeDisplayRotationDeg(-90) == 270u, "norm -90");

    CHECK(clampDisplayScaleMilli(0u) == 0u, "scale 0 stays unspecified");
    CHECK(clampDisplayScaleMilli(500u) == 1000u, "scale clamps min 1.0x");
    CHECK(clampDisplayScaleMilli(2000u) == 2000u, "scale 2.0x preserved");
    CHECK(clampDisplayScaleMilli(9999u) == 4000u, "scale clamps max 4.0x");

    DisplayAlignState saved;
    saved.hasSaved = true;
    saved.rotationDeg = 90u;
    saved.scaleMilli = 2000u;
    saved.autoRotateEnable = true;
    saved.rotationLocked = true;

    CHECK(computeLockscreenTargetRotation(saved, 0) == 90u, "lockscreen aligns to saved 90deg");
    CHECK(computeLockscreenTargetScaleMilli(saved, 1777u) == 2000u, "lockscreen aligns to saved 2.0x");
    CHECK(shouldReconcileDesktopOnResume(saved, 0), "locked 90deg reconciles from 0deg");
    CHECK(!shouldReconcileDesktopOnResume(saved, 90), "locked 90deg already aligned");

    // All 5 Xiaomi Pad 8 Pro DisplayProductID-8750 exact-eighth HiDPI modes + 1x native fallback:
    //   0: 1800x1202 Scale=2 (eff 2136/1202 = 1777 milli)
    //   1: 1600x1068 Scale=2 (eff 2136/1068 = 2000 milli, default)
    //   2: 1400x935  Scale=2 (eff 2136/935  = 2284 milli)
    //   3: 1200x801  Scale=2 (eff 2136/801  = 2667 milli)
    //   4: 1000x668  Scale=2 (eff 2136/668  = 3198 milli)
    //   5: 3200x2136 Scale=1 (eff 1000 milli, trailing multi-display unscaled)
    std::vector<DisplayConfigCandidate> pianoModes = {
        {1800u, 1202u, 2u, 1u, 0u},
        {1600u, 1068u, 2u, 1u, 1u},
        {1400u, 935u,  2u, 1u, 2u},
        {1200u, 801u,  2u, 1u, 3u},
        {1000u, 668u,  2u, 1u, 4u},
        {3200u, 2136u, 1u, 2u, 5u},
    };
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 1777u) == 0, "1800x1202 HiDPI selected");
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 2000u) == 1, "1600x1068 2.0x HiDPI selected");
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 2284u) == 2, "1400x935 HiDPI selected");
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 2667u) == 3, "1200x801 HiDPI selected");
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 3198u) == 4, "1000x668 HiDPI selected");
    CHECK(selectPreferredDisplayCandidateIndex(pianoModes, 1000u) == 5, "explicit 1.0x native selected");

    // External USB-C DP monitor UUID protection
    const std::string kBuiltinUuid = "11111111-2222-3333-4444-555555555555";
    const std::string kExtDpUuid   = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    CHECK(shouldPatchWindowServerDisplayEntry(kBuiltinUuid, kBuiltinUuid, 2u),
          "builtin UUID allowed in multi-display config");
    CHECK(!shouldPatchWindowServerDisplayEntry(kExtDpUuid, kBuiltinUuid, 2u),
          "external USB-C DP monitor UUID protected");
    CHECK(!shouldPatchWindowServerDisplayEntry(kExtDpUuid, "", 2u),
          "unknown builtin UUID refuses multi-display patch");

    saved.builtinDisplayUuid = kBuiltinUuid;
    const std::string js = serializeDisplayStateJson(saved);
    DisplayAlignState parsed;
    CHECK(parseDisplayStateJson(js, parsed) && displayAlignStatesEqual(saved, parsed),
          "display_state.json round-trip exact match");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 9: AuthorizationDB Pristine-Backup Planning
// -----------------------------------------------------------------------------
static void testAuthDbBackupPlanning() {
    const std::string stock = kStockConsolePlist;
    CHECK(authDbPlistContainsMechanism(stock, kStockMechanism), "stock plist contains loginwindow:login");
    CHECK(!authDbPlistContainsMechanism(stock, kPluginMechanism), "stock plist lacks PianoUnlock:pin");
    CHECK(!authDbPlistContainsMechanism("<string>loginwindow:login,privileged</string>", kStockMechanism),
          "prefix collision guard");

    CHECK(planConsoleBackup(false, stock, kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::CreateFromCurrent,
          "missing backup + stock current -> CreateFromCurrent");

    std::string modified = stock;
    const std::string stockElem = authDbMechanismElement(kStockMechanism);
    const std::string pluginElem = authDbMechanismElement(kPluginMechanism);
    modified.replace(modified.find(stockElem), stockElem.size(), pluginElem);
    CHECK(planConsoleBackup(false, modified, kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::RefuseAlreadyModified,
          "already modified without backup -> RefuseAlreadyModified");

    std::string both = stock;
    both.insert(both.find("</array>"), "\t\t<string>PianoUnlock:pin</string>\n");
    CHECK(planConsoleBackup(false, both, kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::RefuseAlreadyModified,
          "contaminated both-mechanisms DB -> RefuseAlreadyModified");

    CHECK(planConsoleBackup(true, stock, kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::RefreshFromCurrent,
          "a stock database is snapshotted again over an older backup");
    CHECK(planConsoleBackup(true, modified, kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::UseExistingBackup,
          "a modified database never replaces the backup");
    CHECK(planConsoleBackup(true, "", kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::UseExistingBackup,
          "unreadable database keeps the existing backup");
    CHECK(planConsoleBackup(false, "", kStockMechanism, kPluginMechanism).action ==
              AuthDbBackupAction::InvalidCurrent,
          "empty current plist -> InvalidCurrent");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 10: Socket Peer Rights (LOCAL_PEERCRED + LOCAL_PEERTOKEN)
// -----------------------------------------------------------------------------
static void testPeerRights() {
    const std::string helper =
        "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/XPCServices/"
        "SecurityAgentHelper-arm64.xpc/Contents/MacOS/SecurityAgentHelper-arm64";
    const std::string monitor = "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor";

    PeerRights r = peerRights(92u, helper);
    CHECK(r.lockScreen && !r.root && !r.pianoMonitor,
          "_securityagent SecurityAgentHelper-arm64 rights");
    CHECK(mayTrySecret(r) && !mayDisableAuthDb(r, true) && !mayConfigureVault(r, true),
          "SecurityAgentHelper can verify secrets but cannot mutate vault or AuthDB");
    CHECK(peerRights(0u, helper).lockScreen, "privileged root helper recognized");

    // Look-alike paths and unprivileged callers rejected
    CHECK(!peerRights(501u, "/var/tmp/SecurityAgent.bundle/SecurityAgentHelper-arm64").lockScreen,
          "look-alike in /var/tmp rejected");
    CHECK(!peerRights(92u, "/tmp/System/Library/SecurityAgent.bundle/SecurityAgentHelper-arm64").lockScreen,
          "prefix spoof rejected");
    CHECK(!peerRights(92u, "/System/Volumes/Data/tmp/SecurityAgentHelper-arm64").lockScreen,
          "the writable Data volume under /System is not the system");
    CHECK(!peerRights(501u, helper).lockScreen, "person UID running helper rejected");
    CHECK(!mayTrySecret(peerRights(501u, monitor)), "PianoMonitor cannot brute-force secrets");
    CHECK(!mayTrySecret(peerRights(501u, "")), "unidentified person process cannot verify secrets");

    // PianoMonitor enrollment / disable requires verified macOS account password
    PeerRights mon = peerRights(501u, monitor);
    CHECK(mon.pianoMonitor && !mon.root && !mon.lockScreen, "PianoMonitor recognized");
    CHECK(!mayConfigureVault(mon, false) && mayConfigureVault(mon, true),
          "PianoMonitor vault enrollment gated by OD password verification");
    CHECK(!mayDisableAuthDb(mon, false) && mayDisableAuthDb(mon, true),
          "PianoMonitor AuthDB disable gated by OD password verification");
    CHECK(!peerRights(501u, "/tmp/PianoMonitor.app/Contents/MacOS/PianoMonitor").pianoMonitor,
          "look-alike PianoMonitor rejected");
    CHECK(!mayConfigureVault(peerRights(501u, "/usr/local/bin/piano-unlock-ctl"), true),
          "non-root CLI cannot enroll without sudo");
    CHECK(mayDisableAuthDb(peerRights(0u, "/usr/local/bin/piano-unlock-ctl"), false),
          "root CLI can disable AuthDB for emergency recovery");

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 11: macOS Lock Screen Password Grace-Period Policy
// -----------------------------------------------------------------------------
// Suite 11b: the cover above Apple's lock screen (W-553)
static void testLockCover() {
    LockGraceInput in;
    in.authdbEnabled = in.sessionScreenLocked = in.displayAsleep = true;
    in.keybagState = KeybagLockState::Locking;
    in.gracePeriodSec = 300ULL;
    const auto at = [&](uint64_t sec, bool dark, bool sleeps, LockCover now) {
        in.lockedElapsedSec = sec;
        in.displayAsleep = dark;
        return lockCover(in, sleeps, now);
    };
    CHECK(at(5, true, false, LockCover::None) == LockCover::None, "dark inside the window, awake: nothing to hide");
    CHECK(at(15, true, true, LockCover::None) == LockCover::Black, "the sleep may outlast the window");
    CHECK(at(20, false, false, LockCover::Black) == LockCover::None, "a wake inside the window: the desktop");
    CHECK(at(299, false, false, LockCover::Black) == LockCover::None, "the window's last second");
    CHECK(at(300, false, false, LockCover::Black) == LockCover::Page, "a wake after the window: our page");
    CHECK(at(300, true, false, LockCover::None) == LockCover::Page, "the window ends while the display is dark");
    CHECK(at(300, false, false, LockCover::None) == LockCover::None, "never over a lit display");

    // Everything else: while the display is dark our page stands exactly where the wake will switch, and a lit display never gets a cover.
    int cases = 0;
    for (int bits = 0; bits < 64; ++bits)
        for (const int state : {-1, 0, 1, 2, 3})
            for (const uint64_t grace : {0ULL, 300ULL})
                for (const uint64_t elapsed : {0ULL, 299ULL, 300ULL, 379ULL})
                    for (const LockCover now : {LockCover::None, LockCover::Black, LockCover::Page}) {
                        LockGraceInput c;
                        c.authdbEnabled = bits & 1;
                        c.preferNativeAqua = bits & 2;
                        c.onConsole = bits & 4;
                        c.sessionScreenLocked = bits & 8;
                        c.screensaverAskForPassword = bits & 16;
                        const bool sleeps = bits & 32;
                        c.keybagState = classifyKeybagState(state);
                        c.gracePeriodSec = grace;
                        c.lockedElapsedSec = elapsed;
                        c.displayAsleep = false;
                        const LockGraceAction lit = evaluateLockGrace(c).action;
                        const LockCover litCover = lockCover(c, sleeps, now);
                        CHECK(now != LockCover::None || litCover == LockCover::None, "a cover came up over a lit display");
                        CHECK(litCover != LockCover::Black, "a black cover over a lit display");
                        CHECK(litCover == LockCover::None || lit == LockGraceAction::SwitchToLoginWindow, "a cover and no switch");
                        c.displayAsleep = true;
                        const LockCover dark = lockCover(c, sleeps, now);
                        CHECK((dark == LockCover::Page) == (lit == LockGraceAction::SwitchToLoginWindow), "our page while dark: where the wake switches");
                        CHECK(dark != LockCover::Black || sleeps, "a black cover without a sleep");
                        CHECK(lit != LockGraceAction::Noop || (dark == LockCover::None && litCover == LockCover::None), "a cover that nobody asked for");
                        ++cases;
                    }
    CHECK(cases == 7680, "every case");
    CHECK(kLockCoverLimitMs >= 2ULL * 1700ULL && kLockCoverGuardMs > kLockCoverLimitMs, "the switch has twice its measured time");
    ++gPassed;
}

static void testLockScreenGracePeriodPolicy() {
    CHECK(classifyKeybagState(0) == KeybagLockState::Unlocked, "MKB 0 -> Unlocked");
    CHECK(classifyKeybagState(1) == KeybagLockState::Locked, "MKB 1 -> Locked");
    CHECK(classifyKeybagState(2) == KeybagLockState::Locking, "MKB 2 -> Locking");
    CHECK(classifyKeybagState(3) == KeybagLockState::Disabled, "MKB 3 -> Disabled");
    CHECK(classifyKeybagState(-1) == KeybagLockState::Unknown, "MKB -1 -> Unknown");

    // 1. Zero disruption when unconfigured (authdbEnabled == false)
    {
        LockGraceInput in;
        in.authdbEnabled = false;
        in.sessionScreenLocked = true;
        in.keybagState = KeybagLockState::Locked;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::Noop,
              "unconfigured system must never switch to loginwindow");
    }

    // 2. Native Aqua preference or password requirement disabled ("Never") -> Noop
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.preferNativeAqua = true;
        in.keybagState = KeybagLockState::Locked;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::Noop,
              "preferNativeAqua=true stays on native Aqua lock screen");

        in.preferNativeAqua = false;
        in.keybagState = KeybagLockState::Disabled;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::Noop,
              "MobileKeyBag Disabled ('Require password: Never') must not switch");

        in.keybagState = KeybagLockState::Locked;
        in.screensaverAskForPassword = false;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::Noop,
              "screensaver askForPassword=false must not switch");
    }

    // 3. Active 300s (5-minute) grace period -> waits remaining seconds without interrupting user wake!
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.keybagState = KeybagLockState::Unlocked;
        in.gracePeriodSec = 300ULL;
        in.lockedElapsedSec = 45ULL;
        auto d = evaluateLockGrace(in);
        CHECK(d.action == LockGraceAction::WaitGraceTimer && d.remainingSec == 255ULL,
              "inside 300s grace window waits remaining 255s");
    }

    // 3b. The display went off and on again inside the window: the keybag says Locking, and no PIN page comes up over the desktop
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.keybagState = KeybagLockState::Locking;
        in.gracePeriodSec = 300ULL;
        in.lockedElapsedSec = 5ULL;
        const auto d = evaluateLockGrace(in);
        CHECK(d.action == LockGraceAction::WaitGraceTimer && d.remainingSec == 295ULL, "a wake inside the window shows no PIN page");
        in.lockedElapsedSec = 300ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::SwitchToLoginWindow, "Locking after the window: the PIN page");
        in.displayAsleep = true;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::DeferUntilDisplayWake, "Locking after the window, dark: at the wake");
        in.displayAsleep = false;
        in.gracePeriodSec = in.lockedElapsedSec = 0ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::SwitchToLoginWindow, "Require password immediately: the PIN page");
    }

    // 4. Grace period expired while display is asleep -> DeferUntilDisplayWake (never aborts system sleep)
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.displayAsleep = true;
        in.keybagState = KeybagLockState::Locked;
        in.gracePeriodSec = 60ULL;
        in.lockedElapsedSec = 65ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::DeferUntilDisplayWake,
              "expired grace while display dark defers switch until display wakes");

        // Display wakes up -> SwitchToLoginWindow!
        in.displayAsleep = false;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::SwitchToLoginWindow,
              "expired grace + awake display switches immediately to PianoUnlock");
    }

    // 4b. Keybag still unlocked after the grace period: no one-second polling in the dark
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.keybagState = KeybagLockState::Unlocked;
        in.gracePeriodSec = 60ULL;
        in.lockedElapsedSec = 65ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::WaitGraceTimer, "awake panel keeps the 1 s look");
        in.displayAsleep = true;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::DeferUntilDisplayWake, "dark panel waits for the wake");
    }

    // 5. Immediate password setting (gracePeriodSec == 0) + awake display -> immediate switch
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.displayAsleep = false;
        in.keybagState = KeybagLockState::Unlocked;
        in.gracePeriodSec = 0ULL;
        in.lockedElapsedSec = 0ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::SwitchToLoginWindow,
              "Require password: Immediately switches at once when display is awake");
    }

    // 6. Unknown MobileKeyBag fallback honors configured screensaver gracePeriodSec
    {
        LockGraceInput in;
        in.authdbEnabled = true;
        in.sessionScreenLocked = true;
        in.keybagState = KeybagLockState::Unknown;
        in.gracePeriodSec = 15ULL;
        in.lockedElapsedSec = 5ULL;
        auto w = evaluateLockGrace(in);
        CHECK(w.action == LockGraceAction::WaitGraceTimer && w.remainingSec == 10ULL,
              "Unknown MKB fallback waits remaining 10s");

        in.lockedElapsedSec = 15ULL;
        CHECK(evaluateLockGrace(in).action == LockGraceAction::SwitchToLoginWindow,
              "Unknown MKB fallback switches once gracePeriodSec elapsed");
    }

    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 12: JSON members, escapes and values that look like names
// -----------------------------------------------------------------------------
static void testJsonMembers() {
    std::string out;
    // Every byte a password can hold makes the round trip
    std::string all;
    for (int c = 1; c < 256; ++c) all.push_back(static_cast<char>(c));
    CHECK(json_detail::findJsonString("{\"password\":\"" + json_detail::escape(all) + "\"}", "password", out) && out == all,
          "bytes 1..255 round-trip");
    // What other encoders write: NSJSONSerialization's \/ and Python's \uXXXX
    CHECK(json_detail::findJsonString("{\"p\":\"a\\/b\\n\\u00e9\\u4e2d\\ud83d\\ude00\"}", "p", out) &&
              out == "a/b\n\xc3\xa9\xe4\xb8\xad\xf0\x9f\x98\x80",
          "escapes of other encoders");
    out = "kept";
    for (const char *bad : {"{\"p\":\"\\u0000\"}", "{\"p\":\"\\ud83d\"}", "{\"p\":\"\\ude00\"}", "{\"p\":\"\\x\"}", "{\"p\":\"\\u12\"}",
                            "{\"p\":\"open", "{\"p\":\"open\\", "{\"p\":", "{\"p\"", "{", "", "\"p\":\"x\"", "{\"p\":1}"}) {
        CHECK(!json_detail::findJsonString(bad, "p", out) && out == "kept", bad);
    }
    // A value equal to a member's name is not that member
    const std::string req = "{\"cmd\":\"setup_pin\",\"username\":\"secret\",\"password\":\"pin\",\"secret\":\"1234\"}";
    CHECK(json_detail::findJsonString(req, "secret", out) && out == "1234", "username \"secret\" does not hide the PIN");
    CHECK(json_detail::findJsonString(req, "password", out) && out == "pin", "password member");
    // Nested members are not the outer object's
    uint64_t n = 0;
    CHECK(!json_detail::findJsonU64("{\"a\":{\"n\":1},\"b\":[{\"n\":2}]}", "n", n), "nested member not found at the top");
    CHECK(json_detail::findJsonU64("{\"a\":{\"n\":1},\"b\":[1,\"n\"],\"n\":3}", "n", n) && n == 3u, "top member after nested ones");
    ++gPassed;
}

// -----------------------------------------------------------------------------
// Suite 13: No way to lock the owner out
// -----------------------------------------------------------------------------
static void testNoLockout() {
    CHECK(nativePasswordRejected(true, false, "wrong_password"), "a password the daemon knows to be wrong is refused");
    CHECK(!nativePasswordRejected(true, true, ""), "a right one passes");
    CHECK(!nativePasswordRejected(false, false, ""), "no daemon: builtin:authenticate decides");
    for (const char *err : {"unauthorized", "verify_unavailable", "bad_request", "unknown_cmd", ""}) {
        CHECK(!nativePasswordRejected(true, false, err), err);
    }

    CHECK(!uiGuardTripped(0u) && !uiGuardTripped(1u) && uiGuardTripped(2u) && uiGuardTripped(50u),
          "the third start after two that never came up gets the plain prompt");

    // Another account's enrollment drops slots that are bound to the first name and could never open again
    VaultEnvelope v;
    v.username = "alice";
    v.pinSlot.enabled = v.patternSlot.enabled = true;
    setVaultUser(v, "alice");
    CHECK(v.pinSlot.enabled && v.patternSlot.enabled, "the same account keeps both slots");
    setVaultUser(v, "bob");
    CHECK(v.username == "bob" && !v.pinSlot.enabled && !v.patternSlot.enabled, "another account starts clean");
    ++gPassed;
}

int main() {
    testCryptoHashAndPbkdf2();
    testAes256GcmVectors();
    testPinNormalization();
    testPatternNormalization();
    testVaultRoundTripAndTamper();
    testExponentialLockoutStateMachine();
    testColdBootDevAutoLogin();
    testPianoDisplayAlignment();
    testAuthDbBackupPlanning();
    testPeerRights();
    testLockScreenGracePeriodPolicy();
    testLockCover();
    testJsonMembers();
    testNoLockout();

    if (gFailed > 0) {
        std::fprintf(stderr, "PIANO UNLOCK HOST TEST FAILED: %d passed, %d failed\n", gPassed, gFailed);
        return 1;
    }
    std::printf("PASS: piano-unlock unlock_host_test (%d/14 suites: SHA256/PBKDF2-150k + AES-256-GCM + PIN + Pattern + Vault + ExpLockout + DevAutoLogin + Piano3200x2136Display + AuthDbBackup + PeerRights + LockGrace + LockCover + JSON + NoLockout + ASan/UBSan)\n",
                gPassed);
    return 0;
}
