// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_NVRAM_BOOT_H
#define PIANO_NVRAM_BOOT_H
#include "PianoNvramDisk.h"

typedef struct {
    pn8 *bytes;
    unsigned length;
} PnProperty;

// The caller has already walked the ADT. This lookup is confined to the
// selected /chosen property list and treats duplicates as unusable.
static inline PnProperty pn_property(pn8 *node, pnsize size, const char *name)
{
    PnProperty result = {0, 0};
    PnProperty missing = {0, 0};
    if (size < 8) return missing;
    unsigned props = pn_get32(node);
    pnsize at = 8;
    for (unsigned i = 0; i < props; ++i) {
        if (size - at < 36) return missing;
        unsigned length = pn_get32(node + at + 32), key = 0;
        pn64 padded = ((pn64)length + 3) & ~(pn64)3;
        if (padded > size - at - 36) return missing;
        while (key < 32 && node[at + key]) ++key;
        if (key < 32 && pn_str(node + at, key, name)) {
            if (result.bytes) return missing;
            result.bytes = node + at + 36;
            result.length = length;
        }
        at += 36 + (pnsize)padded;
    }
    return result;
}

typedef struct {
    const pn8 *text;
    unsigned size;
    int present;
} PnArgument;

static inline int pn_arg_space(pn8 c) { return c == ' ' || c == '\t'; }

static inline PnArgument pn_argument(const pn8 *line, pnsize bytes, const char *name)
{
    PnArgument result = {0, 0, 0};
    for (pnsize at = 0; at < bytes && line[at];) {
        if (pn_arg_space(line[at])) {
            ++at;
            continue;
        }
        pnsize start = at;
        while (at < bytes && line[at] && !pn_arg_space(line[at]) && line[at] != '=') ++at;
        int match = pn_str(line + start, at - start, name);
        pnsize end = at;
        while (end < bytes && line[end] && !pn_arg_space(line[end])) ++end;
        if (match) {
            result.present = 1;
            // PE_parse_boot_arg_str treats a bare selector as "1".
            result.text = at < end ? line + at + 1 : (const pn8 *)"1";
            result.size = at < end ? (unsigned)(end - at - 1) : 1;
        }
        at = end;
    }
    return result;
}

static inline PnArgument pn_effective(PnProperty line, PnProperty tail, const char *name)
{
    PnArgument arg = pn_argument(tail.bytes, tail.length, name);
    return arg.present ? arg : pn_argument(line.bytes, line.length, name);
}

static inline pn64 pn_decimal(PnArgument arg)
{
    pn64 value = 0;
    if (!arg.size) return ~(pn64)0;
    for (unsigned i = 0; i < arg.size; ++i) {
        unsigned digit = (unsigned)arg.text[i] - '0';
        if (digit > 9 || value > (0xffffffffu - digit) / 10) return ~(pn64)0;
        value = value * 10 + digit;
    }
    return value;
}

static inline PnProperty pn_tail(pn8 *chosen, pnsize size, PnProperty line)
{
    PnProperty empty = {0, 0};
    PnArgument selector = pn_argument(line.bytes, line.length, "piano-boot-args");
    char name[32] = "piano-boot-args";
    unsigned n = sizeof("piano-boot-args") - 1;
    if (selector.present) {
        if (!selector.size || selector.size > 15 || pn_str(selector.text, selector.size, "0")) return empty;
        name[n++] = '-';
        for (unsigned i = 0; i < selector.size; ++i) {
            pn8 c = selector.text[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-')) return empty;
            name[n++] = (char)c;
        }
        name[n] = 0;
    }
    // k27 0066 appends an entire printable tail or none of it. Never
    // manufacture a writable root from arguments XNU will ignore.
    PnProperty tail = pn_property(chosen, size, name);
    unsigned head = 0, start = 0, end = 0;
    while (head < line.length && line.bytes[head]) ++head;
    while (end < tail.length && tail.bytes[end]) {
        if (tail.bytes[end] < 0x20 || tail.bytes[end] > 0x7e) return empty;
        ++end;
    }
    while (start < end && tail.bytes[start] == ' ') ++start;
    while (end > start && tail.bytes[end - 1] == ' ') --end;
    if (end == start || (pn64)head + !!head + end - start > 4095) return empty;
    tail.bytes += start;
    tail.length = end - start;
    return tail;
}

static inline int pn_read_only(PnProperty words)
{
    for (unsigned at = 0; at < words.length && words.bytes[at];) {
        if (pn_arg_space(words.bytes[at])) { ++at; continue; }
        unsigned start = at;
        while (at < words.length && words.bytes[at] && !pn_arg_space(words.bytes[at])) ++at;
        PnArgument arg = pn_argument(words.bytes + start, at - start, "data-persist");
        if (arg.present && pn_decimal(arg) != 2) return 1;
    }
    return 0;
}

static inline int pn_boot_writable(PnProperty line, PnProperty tail)
{
    // A read-only token on the loader line always wins this admission check,
    // including on kernels that do not implement an ADT argument tail.
    PnArgument raw = pn_argument(line.bytes, line.length, "data-persist");
    if (pn_decimal(raw) != 2 || pn_read_only(line) || pn_read_only(tail) ||
        pn_decimal(pn_effective(line, tail, "native-ufs-root")) != 1) return 0;
    const char *const transitions[] = {"sheng-data-reset", "data-store-replace", "native-ufs-probe"};
    for (unsigned i = 0; i < sizeof(transitions) / sizeof(*transitions); ++i) {
        PnArgument arg = pn_effective(line, tail, transitions[i]);
        if (arg.present && pn_decimal(arg) != 0) return 0;
    }
    return 1;
}

static inline int pn_boot_extent(PnProperty line, PnProperty tail, const pn8 *bind, const PnExtent *part)
{
    PnArgument name = pn_effective(line, tail, "data-store-part");
    PnArgument lba = pn_effective(line, tail, "data-store-lba");
    PnArgument reserve = pn_effective(line, tail, "log-reserve");
    PnArgument root = pn_effective(line, tail, "native-ufs-root-part");
    PnArgument pool = pn_effective(line, tail, "native-ufs-pool-only");
    if (pn_decimal(pool) == 1 && root.present) return 0;
    const char *label = part->role == 1 ? "linux_data" : "macos_data";
    if (name.present && !pn_str(name.text, name.size, label)) return 0;
    if (root.present && pn_str(root.text, root.size, label)) return 0;
    if (!name.present) {
        if (part->role != 2 || (pn_decimal(pool) != 1 &&
            !pn_str(root.text, root.size, "macos_root"))) return 0;
    }
    return (!lba.present || !pn_decimal(lba) || pn_decimal(lba) == pn_get64(bind + 72)) &&
           (reserve.present ? pn_decimal(reserve) : 1024) == pn_reserve(bind, part) / 256 &&
           pn_reserve(bind, part) % 256 == 0;
}
#endif
