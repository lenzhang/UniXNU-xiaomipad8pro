// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Who may say "this finger matched": only the sensor's trusted application (gfpia). The driver sees every call to QTEE, so it notes
// which object is that application and reads the application's own answer, from memory no program can write. A match is good once, for
// its account, for the process that ran the sensor, and for ten seconds. No I/O and no locks: the host tests run this file.
//
// Where the facts come from: the loader is service 122; its methods 0 (load) and 2 (look up) name the application and give its object.
// Method 0 of the application carries a 128-byte request, gives two status words as the second output, and has the shared buffer as the
// first object. Command 1016
// reads the sensor's event. The application writes the token (version, challenge, sid, authenticator, type, time, hmac) only after a
// match with operation 1 or 2 (gfpia of HyperOS 3, 0x3f8e0..0x3f9e4); a retry (1064) or a stranger's finger (1006, 1119) leaves it alone.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianofp {

enum : uint32_t {
    kLoaderService = 122, kRoute = 1, kCmdAuthenticate = 1010, kCmdEvent = 1016,
    kImageResult = 1u << 7, kNoMatch = 1006, kNoMatchToo = 1119,
    kAtGroup = 0x6c, kAtMask = 0x6c, kAtOperation = 0x70, kAtMistaken = 0x79, kAtMatchGroup = 0x80, kAtTemplate = 0x84,
    kAtToken = 0x2ac, kTokenBytes = 69, kEventBytes = kAtToken + kTokenBytes,
    kTokenSid = kAtToken + 9, kTokenType = kAtToken + 25, kTokenTime = kAtToken + 29,
    kFingerprintBe = 0x02000000,   // the token's type, big-endian 2
    kAccountPrefix = 0x40000000,   // the accounts' groups, apart from Android's own
};
constexpr uint64_t kMatchGoodForUs = 10ull * 1000 * 1000;

inline uint32_t word(const uint8_t *p, size_t at) { uint32_t v; memcpy(&v, p + at, 4); return v; }
inline bool empty(const uint8_t *p, size_t at, size_t n)
{
    uint8_t any = 0;
    for (size_t i = 0; i < n; ++i) any |= p[at + i];
    return any == 0;
}

// One call, as the driver sends it. buffer: the shared buffer as the application has it, or null when a program can write it.
struct Call {
    uint32_t object, method;
    const uint8_t *in; uint32_t inBytes;           // the first input
    const uint8_t *status; uint32_t statusBytes;   // the second output, after the call
    uint32_t given;                                // the first object given back, after the call
    const uint8_t *buffer; uint32_t bufferBytes;
    int pid;
};
enum class Said { nothing, missed, matched };

class Evidence {
public:
    // Before the call, with the buffer as the application will find it.
    void before(const Call &c)
    {
        command_ = 0;
        tokenWasEmpty_ = false;
        if (!app_ || c.object != app_ || c.method != 0 || !c.in || c.inBytes != 128 || word(c.in, 12) != kRoute) return;
        command_ = word(c.in, 32);
        const uint32_t size = word(c.in, 36);
        if (command_ == kCmdAuthenticate) {
            // A new try: what was said before is over.
            matched_ = false;
            group_ = c.buffer && c.bufferBytes >= kAtGroup + 4 && size >= kAtGroup + 4 ? word(c.buffer, kAtGroup) : 0;
        } else if (command_ == kCmdEvent && c.buffer && c.bufferBytes >= kEventBytes && size >= kEventBytes) {
            tokenWasEmpty_ = empty(c.buffer, kTokenSid, 8) && empty(c.buffer, kTokenTime, 8);
        }
    }

    // After it, with QTEE's RESULT.
    Said after(const Call &c, int32_t result, uint64_t nowUs)
    {
        const uint32_t command = command_;
        command_ = 0;
        if (result != 0) return Said::nothing;
        if (c.object == 1 && (c.method == 2 || c.method == 5)) {
            environments_[next_++ % kEnvironments] = c.given;   // the storage's and the sensor's are open together
            return Said::nothing;
        }
        if (isEnvironment(c.object) && c.method == 0) {
            if (c.in && c.inBytes == 4 && word(c.in, 0) == kLoaderService) loader_ = c.given;
            return Said::nothing;
        }
        if (loader_ && c.object == loader_) {
            if (!c.in || c.inBytes != 5 || memcmp(c.in, "gfpia", 5) || !c.given) return Said::nothing;
            // Commands go to the object that loading gave. A look-up may give the same number again: then two releases end it.
            if (c.method == 0) { app_ = c.given; appHeld_ = 1; matched_ = false; group_ = 0; }
            else if (c.method == 2 && c.given == app_) ++appHeld_;
            return Said::nothing;
        }
        if (command != kCmdEvent || c.object != app_ || !c.status || c.statusBytes < 8 || word(c.status, 4) != 0 ||
            !c.buffer || c.bufferBytes < kEventBytes || group_ >> 28 != kAccountPrefix >> 28) return Said::nothing;
        const uint32_t status = word(c.status, 0), operation = word(c.buffer, kAtOperation);
        if (!(word(c.buffer, kAtMask) & kImageResult) || (operation != 1 && operation != 2)) return Said::nothing;
        if (status == kNoMatch || status == kNoMatchToo) return c.buffer[kAtMistaken] ? Said::nothing : Said::missed;
        if (status != 0 || !tokenWasEmpty_ || word(c.buffer, kAtMatchGroup) != group_ || !word(c.buffer, kAtTemplate) ||
            c.buffer[kAtToken] != 0 || word(c.buffer, kTokenType) != kFingerprintBe || empty(c.buffer, kTokenSid, 8) ||
            empty(c.buffer, kTokenTime, 8)) return Said::nothing;
        matched_ = true;
        matchedAccount_ = account();
        pid_ = c.pid;
        untilUs_ = nowUs + kMatchGoodForUs;
        return Said::matched;
    }

    void released(uint32_t object)
    {
        if (!object) return;
        if (object == app_ && --appHeld_ == 0) { app_ = 0; group_ = 0; }
        if (object == loader_) loader_ = 0;
        for (uint32_t &e : environments_) if (e == object) e = 0;
    }

    // The account of the try that runs, or ran last.
    uint32_t account() const { return group_ & 0x0fffffff; }
    // Once: a match of ACCOUNT's finger for process PID.
    bool take(uint32_t account, int pid, uint64_t nowUs)
    {
        const bool good = matched_ && nowUs < untilUs_ && pid == pid_ && matchedAccount_ == account;
        matched_ = false;
        return good;
    }

private:
    static constexpr unsigned kEnvironments = 4;
    bool isEnvironment(uint32_t object) const
    {
        for (uint32_t e : environments_) if (object && e == object) return true;
        return false;
    }
    uint32_t environments_[kEnvironments] = {}, next_ = 0, loader_ = 0, app_ = 0, appHeld_ = 0, group_ = 0, command_ = 0, matchedAccount_ = 0;
    uint64_t untilUs_ = 0;
    int pid_ = 0;
    bool tokenWasEmpty_ = false, matched_ = false;
};

}  // namespace pianofp
