// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// The DER dictionary libaks exchanges: SET { SEQUENCE { UTF8String key, value } ... }. The writer is NativeKeyStoreEvents.cpp's;
// signed integers (a user's bag handle is -uid) and the reader follow onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianoaks {
struct DerWriter {
    uint8_t *p; size_t cap, n = 0; bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void len(size_t l) { if (l < 0x80) put((uint8_t)l); else { put(0x81); put((uint8_t)l); } }   // entries stay below 256 bytes
};
// Smallest two's-complement big-endian INTEGER content.
inline size_t derIntegerContent(int64_t v, uint8_t out[8]) {
    uint8_t raw[8];
    for (int i = 0; i < 8; ++i) raw[i] = (uint8_t)((uint64_t)v >> (56 - 8 * i));
    const uint8_t fill = v < 0 ? 0xff : 0;
    size_t start = 0;
    while (start < 7 && raw[start] == fill && (raw[start + 1] & 0x80) == (fill & 0x80)) ++start;
    size_t n = 0;
    while (start < 8) out[n++] = raw[start++];
    return n;
}
struct DerEntry { const char *key; int64_t value; };
inline size_t derEntryBody(const DerEntry &entry) {
    uint8_t c[8];
    return (2 + strlen(entry.key)) + (2 + derIntegerContent(entry.value, c));
}
// Returns the length, or 0 when the buffer is too small.
inline size_t encodeSet(const DerEntry *entries, size_t count, uint8_t *out, size_t capacity) {
    size_t total = 0;
    for (size_t e = 0; e < count; ++e) total += 2 + derEntryBody(entries[e]);
    DerWriter w{out, capacity};
    w.put(0x31); w.len(total);
    for (size_t e = 0; e < count; ++e) {
        uint8_t c[8];
        const size_t kl = strlen(entries[e].key), il = derIntegerContent(entries[e].value, c);
        w.put(0x30); w.len(derEntryBody(entries[e]));
        w.put(0x0c); w.put((uint8_t)kl); for (size_t i = 0; i < kl; ++i) w.put((uint8_t)entries[e].key[i]);
        w.put(0x02); w.put((uint8_t)il); for (size_t i = 0; i < il; ++i) w.put(c[i]);
    }
    return w.ok ? w.n : 0;
}

// One DER tag and minimal definite length at p[at], up to two length bytes; at moves to the contents, which end within [0, end).
inline bool derHeader(const uint8_t *p, size_t end, size_t &at, uint8_t &tag, size_t &length) {
    if (end - at < 2) return false;
    tag = p[at++];
    const uint8_t first = p[at++];
    if (first < 0x80) {
        length = first;
    } else if (first == 0x81 && end - at >= 1) {
        length = p[at++];
        if (length < 0x80) return false;
    } else if (first == 0x82 && end - at >= 2) {
        length = (size_t)p[at] << 8 | p[at + 1];
        at += 2;
        if (length < 0x100) return false;
    } else {
        return false;
    }
    return length <= end - at;
}
inline bool derKeyIs(const uint8_t *key, size_t length, const char *name) {
    return length == strlen(name) && !memcmp(key, name, length);
}

// What aks_set_configuration sends for MKBDeviceSetGracePeriod: "gp" (INTEGER) and, when the caller has one, the password "p" or a
// credential-manager context "acmh" (OCTET STRING), which nothing here can check. An empty "p" is no password.
struct ConfigChange {
    bool hasGracePeriod = false, hasOther = false;
    int64_t gracePeriod = 0;
    const uint8_t *password = nullptr;   // inside the parsed bytes
    size_t passwordLength = 0;
};
inline bool parseConfigChange(const uint8_t *p, size_t n, ConfigChange &change) {
    size_t at = 0, length = 0;
    uint8_t tag = 0;
    if (!derHeader(p, n, at, tag, length) || tag != 0x31 || at + length != n) return false;
    while (at < n) {
        if (!derHeader(p, n, at, tag, length) || tag != 0x30) return false;
        const size_t end = at + length;
        size_t keyLength = 0, valueLength = 0;
        uint8_t valueTag = 0;
        if (!derHeader(p, end, at, tag, keyLength) || tag != 0x0c) return false;
        const uint8_t *key = p + at;
        at += keyLength;
        if (!derHeader(p, end, at, valueTag, valueLength) || at + valueLength != end) return false;
        const uint8_t *value = p + at;
        at = end;
        if (derKeyIs(key, keyLength, "gp")) {
            if (change.hasGracePeriod || valueTag != 0x02 || !valueLength || valueLength > 8) return false;
            uint64_t v = (value[0] & 0x80) ? ~(uint64_t)0 : 0;
            for (size_t i = 0; i < valueLength; ++i) v = v << 8 | value[i];
            change.gracePeriod = (int64_t)v;
            change.hasGracePeriod = true;
        } else if (derKeyIs(key, keyLength, "p")) {
            if (change.password || valueTag != 0x04) return false;
            if (valueLength) { change.password = value; change.passwordLength = valueLength; }
        } else if (derKeyIs(key, keyLength, "acmh")) {
            if (valueTag != 0x04) return false;
        } else {
            change.hasOther = true;
        }
    }
    return true;
}
}  // namespace pianoaks
