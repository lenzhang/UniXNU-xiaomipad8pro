// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// The DER dictionary libaks exchanges: SET { SEQUENCE { UTF8String key, value } ... }. The writer is NativeKeyStoreEvents.cpp's;
// signed integers (a user's bag handle is -uid), octet strings and the reader follow onepluspad-2pro-macos's KeyStoreStandIn.cpp
// (UPSTREAM).
#pragma once
#include "KeyStoreCrypto.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace pianoaks {
struct DerWriter {
    uint8_t *p; size_t cap, n = 0; bool ok = true;
    void put(uint8_t b) { if (n < cap) p[n++] = b; else ok = false; }
    void put(const uint8_t *bytes, size_t count) {
        if (count > cap - n) { ok = false; return; }
        if (count) memcpy(p + n, bytes, count);
        n += count;
    }
    static size_t width(size_t l) { return l < 0x80 ? 1 : l < 0x100 ? 2 : 3; }
    void len(size_t l) {   // up to 0xffff, as derHeader reads
        if (l > 0xffff) ok = false;
        if (l >= 0x100) { put(0x82); put((uint8_t)(l >> 8)); } else if (l >= 0x80) put(0x81);
        put((uint8_t)l);
    }
    void item(uint8_t tag, const uint8_t *bytes, size_t count) { put(tag); len(count); put(bytes, count); }
};
inline size_t derSize(size_t content) { return 1 + DerWriter::width(content) + content; }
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
struct DerEntry { const char *key; int64_t value; Bytes octets = {}; };   // an INTEGER, or an OCTET STRING when octets has data
inline Bytes derEntryContent(const DerEntry &entry, uint8_t integer[8]) {
    return entry.octets.data ? entry.octets : Bytes{integer, derIntegerContent(entry.value, integer)};
}
inline size_t derEntryBody(const DerEntry &entry) {
    uint8_t c[8];
    return derSize(strlen(entry.key)) + derSize(derEntryContent(entry, c).length);
}
// Returns the length, or 0 when the buffer is too small.
inline size_t encodeSet(const DerEntry *entries, size_t count, uint8_t *out, size_t capacity) {
    size_t total = 0;
    for (size_t e = 0; e < count; ++e) total += derSize(derEntryBody(entries[e]));
    DerWriter w{out, capacity};
    w.put(0x31); w.len(total);
    for (size_t e = 0; e < count; ++e) {
        uint8_t c[8];
        const Bytes content = derEntryContent(entries[e], c);
        w.put(0x30); w.len(derEntryBody(entries[e]));
        w.item(0x0c, (const uint8_t *)entries[e].key, strlen(entries[e].key));
        w.item(entries[e].octets.data ? 0x04 : 0x02, content.data, content.length);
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

// An INTEGER's contents, in their only DER form.
inline bool derInteger(const Bytes &content, int64_t &value) {
    const uint8_t *p = content.data;
    const size_t n = content.length;
    if (!n || n > 8 || (n > 1 && ((p[0] == 0 && !(p[1] & 0x80)) || (p[0] == 0xff && (p[1] & 0x80))))) return false;
    uint64_t v = (p[0] & 0x80) ? ~(uint64_t)0 : 0;
    for (size_t i = 0; i < n; ++i) v = v << 8 | p[i];
    value = (int64_t)v;
    return true;
}
struct DerItem {
    Bytes key, content, whole;   // whole: the value with its tag and length
    uint8_t tag = 0;
    bool is(const char *name) const { return derKeyIs(key.data, key.length, name); }
};
// Steps through a dictionary from at = 0. False at its end and at the first malformed entry: it was well formed when at has then
// reached its length.
inline bool derNext(const Bytes &dictionary, size_t &at, DerItem &item) {
    const uint8_t *p = dictionary.data;
    const size_t n = dictionary.length;
    size_t next = at, length = 0;
    uint8_t tag = 0;
    if (!next && (!p || !derHeader(p, n, next, tag, length) || tag != 0x31 || next + length != n)) return false;
    if (next == n) { at = n; return false; }
    if (!derHeader(p, n, next, tag, length) || tag != 0x30) return false;
    const size_t end = next + length;
    if (!derHeader(p, end, next, tag, length) || tag != 0x0c || !length) return false;
    item.key = {p + next, length};
    const size_t value = next += length;
    if (!derHeader(p, end, next, item.tag, length) || next + length != end) return false;
    item.content = {p + next, length};
    item.whole = {p + value, end - value};
    at = end;
    return true;
}
// One key of a dictionary. False when it is malformed or has the key twice.
inline bool derFind(const Bytes &dictionary, const char *name, bool &found, DerItem &value) {
    DerItem item;
    size_t at = 0;
    found = false;
    while (derNext(dictionary, at, item)) {
        if (!item.is(name)) continue;
        if (found) return false;
        found = true;
        value = item;
    }
    return at && at == dictionary.length;
}
// A dictionary in DER's order, as SwiftASN1 and ccder's canonical readers want it. tag 0x02: the integer; 0x04: content as an OCTET
// STRING; 0: content is a whole value. Names are below 8 bytes, so an entry's first 13 bytes decide its place. 0 without room.
struct DerField { const char *key; uint8_t tag; int64_t integer; Bytes content; };
inline size_t encodeSortedSet(const DerField *fields, size_t count, uint8_t *out, size_t capacity) {
    struct { uint8_t head[13], integer[8]; size_t headLength; Bytes content; } entries[8] = {};
    size_t total = 0;
    if (count > 8) return 0;
    for (size_t i = 0; i < count; ++i) {
        auto &e = entries[i];
        e.content = fields[i].tag == 0x02 ? Bytes{e.integer, derIntegerContent(fields[i].integer, e.integer)} : fields[i].content;
        const size_t body = derSize(strlen(fields[i].key)) + (fields[i].tag ? derSize(e.content.length) : e.content.length);
        DerWriter w{e.head, sizeof e.head};
        w.put(0x30); w.len(body); w.item(0x0c, (const uint8_t *)fields[i].key, strlen(fields[i].key));
        if (!w.ok) return 0;
        e.headLength = w.n;
        total += derSize(body);
    }
    DerWriter w{out, capacity};
    w.put(0x31); w.len(total);
    uint32_t written = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t least = count;
        for (size_t j = 0; j < count; ++j)
            if (!(written & 1u << j) && (least == count || memcmp(entries[j].head, entries[least].head, sizeof entries[j].head) < 0)) least = j;
        written |= 1u << least;
        w.put(entries[least].head, entries[least].headLength);
        if (fields[least].tag) { w.put(fields[least].tag); w.len(entries[least].content.length); }
        w.put(entries[least].content.data, entries[least].content.length);
    }
    return w.ok ? w.n : 0;
}

// SEQUENCE { OCTET STRING, ... } of exactly COUNT items, over all n bytes: what libaks's aks_fv_* calls send.
inline bool derOctetSequence(const uint8_t *p, size_t n, Bytes *items, size_t count) {
    size_t at = 0, length = 0;
    uint8_t tag = 0;
    if (!p || !derHeader(p, n, at, tag, length) || tag != 0x30 || at + length != n) return false;
    for (size_t i = 0; i < count; ++i) {
        if (!derHeader(p, n, at, tag, length) || tag != 0x04) return false;
        items[i] = {p + at, length};
        at += length;
    }
    return at == n;
}

// What aks_set_configuration sends for MKBDeviceSetGracePeriod: "gp" (INTEGER) and, when the caller has one, the password "p" or a
// credential-manager context "acmh" (OCTET STRING), which nothing here can check. An empty one is none.
struct ConfigChange {
    bool hasGracePeriod = false, hasContext = false, hasOther = false;
    int64_t gracePeriod = 0;
    const uint8_t *password = nullptr;   // inside the parsed bytes
    size_t passwordLength = 0;
};
inline bool parseConfigChange(const uint8_t *p, size_t n, ConfigChange &change) {
    DerItem item;
    size_t at = 0;
    while (derNext({p, n}, at, item)) {
        if (item.is("gp")) {
            if (change.hasGracePeriod || item.tag != 0x02 || !derInteger(item.content, change.gracePeriod)) return false;
            change.hasGracePeriod = true;
        } else if (item.is("p")) {
            if (change.password || item.tag != 0x04) return false;
            if (item.content.length) { change.password = item.content.data; change.passwordLength = item.content.length; }
        } else if (item.is("acmh")) {
            if (item.tag != 0x04) return false;
            if (item.content.length) change.hasContext = true;
        } else {
            change.hasOther = true;
        }
    }
    return at && at == n;
}
}  // namespace pianoaks
