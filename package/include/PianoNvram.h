// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_NVRAM_H
#define PIANO_NVRAM_H

// Disk format and CHRP codec shared by DarwinBoot, NativeUfs and the host tests.
#ifdef PN_FIRMWARE
typedef UINT8 pn8;
typedef UINT32 pn32;
typedef UINT64 pn64;
typedef UINTN pnsize;
#define PN_COPY(d, s, n) CopyMem(d, s, n)
#define PN_ZERO(p, n) ZeroMem(p, n)
#define PN_EQUAL(a, b, n) (CompareMem(a, b, n) == 0)
#else
#include <stdint.h>
#include <string.h>
typedef uint8_t pn8;
typedef uint32_t pn32;
typedef uint64_t pn64;
typedef size_t pnsize;
#define PN_COPY(d, s, n) memcpy(d, s, n)
#define PN_ZERO(p, n) memset(p, 0, n)
#define PN_EQUAL(a, b, n) (memcmp(a, b, n) == 0)
#endif

enum {
    PN_BLOCK = 4096, PN_BANK = 8192, PN_SLOT = 16384, PN_REGION = 32768,
    PN_BIND = 96, PN_HANDOFF = 120, PN_SLOTS = 2, PN_BLOCKS = 8,
    PN_NEED_FLATTENED = 119, // preboot input. Replaced by the loader handoff.
    PN_ATTEMPTS_BOOT = 64, PN_ATTEMPTS_LIFE = 100000, PN_ATTEMPT_CHARGE = 4, PN_INTERVAL_SEC = 900,
    // These blocks end where the existing 256 MiB export and 32 MiB log start.
    PN_TAIL_GUARD = (256 + 32) * 256
};
#define PN_MAP_PROPERTY "piano-nvram-path-b"
#define PN_MAP_MAGIC "PNVRMAP1"
#define PN_QUAL_KEY "piano-nvram-qual"
#define PN_QUAL_PROPERTY "PianoNvramQualification"
enum { PN_QUAL_MAX = 64 };

static inline pn32 pn_get32(const pn8 *p)
{
    return (pn32)p[0] | (pn32)p[1] << 8 | (pn32)p[2] << 16 | (pn32)p[3] << 24;
}
static inline pn64 pn_get64(const pn8 *p)
{
    return pn_get32(p) | (pn64)pn_get32(p + 4) << 32;
}
static inline void pn_put32(pn8 *p, pn32 v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (pn8)(v >> (8 * i));
}
static inline void pn_put64(pn8 *p, pn64 v)
{
    pn_put32(p, (pn32)v);
    pn_put32(p + 4, (pn32)(v >> 32));
}

static inline pn32 pn_crc(const pn8 *p, pnsize size, pn32 prior, pn32 polynomial)
{
    pn32 crc = ~prior;
    for (pnsize i = 0; i < size; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (polynomial & (0u - (crc & 1u)));
    }
    return ~crc;
}
static inline pn32 pn_crc32c(const pn8 *p, pnsize size)
{
    return pn_crc(p, size, 0, 0x82f63b78u);
}
static inline pn32 pn_ieee(const pn8 *p, pnsize size, pn32 prior)
{
    return pn_crc(p, size, prior, 0xedb88320u);
}

static inline int pn_str(const pn8 *p, pnsize size, const char *literal)
{
    pnsize i = 0;
    while (i < size && literal[i] && p[i] == (pn8)literal[i]) ++i;
    return i == size && !literal[i];
}
static inline int pn_zero(const pn8 *p, pnsize size)
{
    for (pnsize i = 0; i < size; ++i)
        if (p[i]) return 0;
    return 1;
}

static inline pn8 pn_chrp_sum(const pn8 *p)
{
    unsigned sum = p[0];
    for (unsigned i = 2; i < 16; ++i) sum += p[i];
    while (sum > 255) sum = (sum & 255) + (sum >> 8);
    return (pn8)sum;
}
static inline pn32 pn_adler(const pn8 *bank)
{
    pn32 low = 1, high = 0;
    for (unsigned i = 20; i < PN_BANK; ++i) {
        low = (low + bank[i]) % 65521;
        high = (high + low) % 65521;
    }
    return high << 16 | low;
}
static inline unsigned pn_partition_bytes(const pn8 *p)
{
    return 16u * ((unsigned)p[2] | (unsigned)p[3] << 8);
}

typedef struct {
    unsigned common, commonBytes, system, systemBytes;
} PnChrp;

static inline int pn_partition_name(const pn8 *p, const char *name, unsigned size)
{
    return PN_EQUAL(p, name, size) && pn_zero(p + size, 12 - size);
}
static inline int pn_chrp(const pn8 *bank, PnChrp *out)
{
    PN_ZERO(out, sizeof(*out));
    // XNU compares only the prefix of the Apple header name. Subsequent
    // partition names use the complete padded field.
    if ((!PN_EQUAL(bank + 4, "nvram", 5) && !PN_EQUAL(bank + 4, "2nvram", 6)) ||
        pn_partition_bytes(bank) != 32 || pn_get32(bank + 16) != pn_adler(bank)) return 0;
    for (unsigned offset = 0; offset < PN_BANK;) {
        const pn8 *p = bank + offset;
        unsigned length = pn_partition_bytes(p);
        if (!length && offset && pn_zero(p, PN_BANK - offset)) break;
        if (length < 16 || length > PN_BANK - offset || p[1] != pn_chrp_sum(p)) return 0;
        if (!offset) {
            offset += length;
            continue;
        }
        if (pn_partition_name(p + 4, "common", 6) || pn_partition_name(p + 4, "2common", 7)) {
            if (out->common || length == 16) return 0;
            out->common = offset + 16;
            out->commonBytes = length - 16;
        } else if (pn_partition_name(p + 4, "system", 6) || pn_partition_name(p + 4, "2system", 7)) {
            if (out->system) return 0;
            out->system = offset + 16;
            out->systemBytes = length - 16;
        }
        offset += length;
    }
    return out->common != 0;
}

typedef struct {
    const pn8 *name, *value;
    unsigned nameBytes, valueBytes;
} PnRecord;

// Return 1 for a record, 0 at the end, -1 for a truncated/malformed record.
// A partition filled exactly to its last NUL is legal in XNU.
static inline int pn_record(const pn8 *part, unsigned size, unsigned *at, PnRecord *record)
{
    unsigned start = *at, end = start, eq = start;
    if (start >= size || !part[start]) return 0;
    for (; end < size && part[end]; ++end)
        if (part[end] == '=' && eq == start) {
            if (end == start) return -1;
            eq = end;
        }
    if (end == size || eq == start) return -1;
    record->name = part + start;
    record->nameBytes = eq - start;
    record->value = part + eq + 1;
    record->valueBytes = end - eq - 1;
    *at = end + 1;
    return 1;
}

// CHRP serializes the name without its originating GUID. In particular,
// preferred-networks can contain entitlement-protected Wi-Fi secrets.
// Startup Disk may save the advisory target, never an EFI path or Boot####.
static const char *const pn_keys[] = {
    "SystemAudioVolume", "SystemAudioVolumeDB", "Mute", "backlight-level",
    "backlight-nits", "UANVRAM", "prev-lang:kbd", "LocationServicesEnabled",
    "battery-health", "bluetoothActiveControllerInfo", "bluetoothInternalControllerInfo",
    "time-zone", "rtc-offset", "piano-next-boot-target", PN_QUAL_KEY
};
enum { PN_BATTERY = 8, PN_TARGET = 13, PN_QUAL = 14, PN_KEYS = sizeof(pn_keys) / sizeof(*pn_keys) };

static inline int pn_key(const PnRecord *r)
{
    static const char battery[] = "40a0ddd2-77f8-4392-b4a3-1e7304206516:battery-health";
    for (unsigned i = 0; i < PN_KEYS; ++i)
        if (pn_str(r->name, r->nameBytes, pn_keys[i])) return (int)i;
    if (r->nameBytes == sizeof(battery) - 1) {
        unsigned i = 0;
        for (; i < 36; ++i) {
            pn8 c = r->name[i];
            if (c >= 'A' && c <= 'F') c = (pn8)(c - 'A' + 'a');
            if (c != (pn8)battery[i]) return -1;
        }
        if (PN_EQUAL(r->name + i, battery + i, sizeof(battery) - 1 - i)) return PN_BATTERY;
    }
    return -1;
}

static inline int pn_value(int key, const PnRecord *r)
{
    if (key == PN_QUAL) {
        if (!r->valueBytes || r->valueBytes > PN_QUAL_MAX) return 0;
        for (unsigned i = 0; i < r->valueBytes; ++i)
            if (r->value[i] < 0x21 || r->value[i] > 0x7e) return 0;
        return 1;
    }
    // These keys are OSData in CHRP. Bound decompression and require a
    // complete, nonzero escape run before XNU's unescaper sees disk bytes.
    unsigned decoded = 0;
    for (unsigned i = 0; i < r->valueBytes; ++i) {
        unsigned count = 1;
        if (r->value[i] == 255) {
            if (++i == r->valueBytes) return 0;
            count = r->value[i] & 127;
            if (!count) return 0;
        }
        decoded += count;
        if (decoded > PN_BANK) return 0;
    }
    if (key != PN_TARGET) return 1;
    // UI-only identifiers. No path, UUID, command or policy is accepted.
    return pn_str(r->value, r->valueBytes, "macos") || pn_str(r->value, r->valueBytes, "linux") ||
           pn_str(r->value, r->valueBytes, "android") || pn_str(r->value, r->valueBytes, "windows");
}

static inline int pn_reviewed(int key, const PnRecord *r)
{
    return key >= 0 && ((key != PN_TARGET && key != PN_QUAL) || pn_value(key, r));
}

typedef struct {
    PnRecord record[PN_KEYS];
    pn64 excluded;
} PnVariables;

// Keep only reviewed names and normalize the battery namespace to the XNU
// common-partition spelling. Unknown records are ignored on restore.
static inline int pn_variables(const pn8 *bank, const PnChrp *chrp, PnVariables *vars)
{
    PN_ZERO(vars, sizeof(*vars));
    for (unsigned region = 0; region < 2; ++region) {
        const pn8 *part = bank + (region ? chrp->system : chrp->common);
        unsigned size = region ? chrp->systemBytes : chrp->commonBytes, at = 0;
        PnRecord r;
        int status;
        while ((status = pn_record(part, size, &at, &r)) > 0) {
            int key = region ? -1 : pn_key(&r);
            if (pn_reviewed(key, &r)) {
                if (vars->record[key].name || !pn_value(key, &r)) return 0;
                vars->record[key] = r;
            } else if (region || r.valueBytes || !pn_str(r.name, r.nameBytes, "boot-args")) {
                // Detect out-of-scope runtime changes independently of
                // dictionary enumeration order. No values leave this bank.
                unsigned bytes = r.nameBytes + 1 + r.valueBytes;
                vars->excluded += ((pn64)pn_crc32c(r.name, bytes) << 32) |
                                  pn_ieee(r.name, bytes, region + 1);
            }
        }
        if (status < 0) return 0;
    }
    return 1;
}

// Publish the sequence and exact marker in one property. An empty value
// following the sequence proves the committed snapshot has no marker.
static inline unsigned pn_qualification(const pn8 *bank, pn64 sequence, pn8 *out)
{
    PnChrp chrp;
    PnVariables vars;
    if (!pn_chrp(bank, &chrp) || !pn_variables(bank, &chrp, &vars)) return 0;
    const PnRecord *record = &vars.record[PN_QUAL];
    pn_put64(out, sequence);
    if (record->name) PN_COPY(out + 8, record->value, record->valueBytes);
    return 8 + record->valueBytes;
}

static inline int pn_append(pn8 *part, unsigned max, unsigned *at, const char *name,
                            unsigned nameBytes, const pn8 *value, unsigned valueBytes)
{
    if (*at > max || max - *at < 2 || nameBytes > max - *at - 2 ||
        valueBytes > max - *at - 2 - nameBytes) return 0;
    PN_COPY(part + *at, name, nameBytes);
    *at += nameBytes;
    part[(*at)++] = '=';
    PN_COPY(part + *at, value, valueBytes);
    *at += valueBytes;
    part[(*at)++] = 0;
    return 1;
}

static inline int pn_append_key(pn8 *part, unsigned max, unsigned *at, unsigned key, const PnRecord *r)
{
    unsigned bytes = 0;
    while (pn_keys[key][bytes]) ++bytes;
    return pn_append(part, max, at, pn_keys[key], bytes, r->value, r->valueBytes);
}

static inline void pn_partition(pn8 *p, unsigned bytes, const char *name, unsigned nameBytes)
{
    p[0] = 0x70;
    p[2] = (pn8)(bytes / 16);
    p[3] = (pn8)(bytes / 4096);
    PN_COPY(p + 4, name, nameBytes);
    p[1] = pn_chrp_sum(p);
}

static inline void pn_empty_bank(pn8 *bank)
{
    PN_ZERO(bank, PN_BANK);
    pn_partition(bank, 32, "nvram", 5);
    pn_partition(bank + 32, PN_BANK - 32, "common", 6);
    pn_put32(bank + 16, pn_adler(bank));
}

// Rebuild the disk bank from the reviewed subset. Disk never receives a
// copy of the authoritative boot config or arbitrary runtime variables.
static inline int pn_project(const pn8 *input, pn8 *out, pn64 *excluded, pn32 *used)
{
    PnChrp chrp;
    PnVariables vars;
    unsigned at = 0;
    if (!pn_chrp(input, &chrp) || !pn_variables(input, &chrp, &vars)) return 0;
    pn_empty_bank(out);
    for (unsigned key = 0; key < PN_KEYS; ++key)
        if (vars.record[key].name && !pn_append_key(out + 48, PN_BANK - 48, &at, key, &vars.record[key]))
            return 0;
    pn_put32(out + 16, pn_adler(out));
    *excluded = vars.excluded;
    *used = at;
    return 1;
}

// Build the new proxy in separate scratch storage. On error the original
// proxy is untouched. Keep the configured layout and other partitions.
static inline int pn_merge(const pn8 *base, const pn8 *disk, int defaults, pn8 *out,
                           pn64 *excluded, pn32 *mutableBytes)
{
    PnChrp target, saved;
    PnVariables vars, boot;
    if (!pn_chrp(base, &target) || !pn_chrp(disk, &saved) ||
        !pn_variables(base, &target, &boot) || !pn_variables(disk, &saved, &vars)) return 0;
    PN_COPY(out, base, PN_BANK);
    pn8 *dest = out + target.common;
    PN_ZERO(dest, target.commonBytes);
    unsigned read = 0, written = 0;
    int bootArgs = 0;
    PnRecord r;
    while (pn_record(base + target.common, target.commonBytes, &read, &r) > 0) {
        int key = pn_key(&r);
        if (pn_reviewed(key, &r)) continue;
        if (pn_str(r.name, r.nameBytes, "boot-args")) bootArgs = 1;
        if (!pn_append(dest, target.commonBytes, &written, (const char *)r.name, r.nameBytes, r.value, r.valueBytes)) return 0;
    }
    // CHRP always creates an empty boot-args variable when the configured
    // bank has none. Leave room for its serialization.
    unsigned spare = bootArgs ? 0 : sizeof("boot-args=");
    if (target.commonBytes - written < spare) return 0;
    unsigned limit = target.commonBytes - spare;
    *mutableBytes = limit - written;
    for (unsigned key = 0; key < PN_KEYS; ++key) {
        const PnRecord *value = &vars.record[key];
        if (!value->name && defaults) value = &boot.record[key];
        if (value->name && !pn_append_key(dest, limit, &written, key, value)) return 0;
    }
    pn_put32(out + 16, pn_adler(out));
    *excluded = boot.excluded;
    return 1;
}

typedef struct {
    pn64 sequence;
    pn32 budget;
    pn32 digest;
    int active;
    int safeBudget;
} PnRecovery;

// Trailer prefix is the invalidation record and the durable wear reservation.
// The final trailer leaves that exact prefix intact and adds a commit seal.
static inline int pn_reserved(const pn8 *trailer, const pn8 *bind)
{
    return PN_EQUAL(trailer, "PNVRTRY1", 8) && PN_EQUAL(trailer + 20, bind, PN_BIND) &&
           pn_get32(trailer + 116) == pn_crc32c(trailer, 116) && pn_get64(trailer + 8) &&
           pn_get32(trailer + 16) <= PN_ATTEMPTS_LIFE;
}
static inline int pn_committed(const pn8 *slot, const pn8 *bind)
{
    const pn8 *t = slot + 3 * PN_BLOCK;
    PnChrp chrp;
    PnVariables vars;
    return pn_reserved(t, bind) && PN_EQUAL(t + 120, "PNVRCMT1", 8) &&
           pn_get32(t + 136) == pn_crc32c(t, 136) &&
           PN_EQUAL(slot, "PNVRSLT1", 8) && pn_get32(slot + 8) == 1 &&
           pn_get32(slot + 12) == PN_BANK && PN_EQUAL(slot + 16, t + 8, 12) &&
           PN_EQUAL(slot + 28, bind, PN_BIND) &&
           pn_get32(slot + 124) == pn_crc32c(slot + PN_BLOCK, PN_BANK) &&
           pn_get32(t + 128) == pn_crc32c(slot, PN_BLOCK) &&
           pn_get32(t + 132) == pn_get32(slot + 124) &&
           pn_chrp(slot + PN_BLOCK, &chrp) && pn_variables(slot + PN_BLOCK, &chrp, &vars);
}

static inline PnRecovery pn_recover(const pn8 *region, const pn8 *bind)
{
    PnRecovery r = {0, 0, 0, -1, 1};
    for (int i = 0; i < PN_SLOTS; ++i) {
        const pn8 *slot = region + i * PN_SLOT;
        const pn8 *t = slot + 3 * PN_BLOCK;
        if (!pn_reserved(t, bind)) {
            r.safeBudget = 0;
            continue;
        }
        const pn32 count = pn_get32(t + 16);
        const pn64 seq = pn_get64(t + 8);
        if (count > r.budget) r.budget = count;
        if (!pn_committed(slot, bind)) continue;
        if (seq == r.sequence) {
            r.active = -1;
            r.safeBudget = 0;
        } else if (seq > r.sequence) {
            r.sequence = seq;
            r.digest = pn_get32(slot + 124);
            r.active = i;
        }
    }
    return r;
}

static inline void pn_prepare(pn8 *slot, const pn8 *bank, const pn8 *bind, pn64 seq, pn32 attempts)
{
    PN_ZERO(slot, PN_SLOT);
    PN_COPY(slot, "PNVRSLT1", 8);
    pn_put32(slot + 8, 1);
    pn_put32(slot + 12, PN_BANK);
    pn_put64(slot + 16, seq);
    pn_put32(slot + 24, attempts);
    PN_COPY(slot + 28, bind, PN_BIND);
    PN_COPY(slot + PN_BLOCK, bank, PN_BANK);
    pn_put32(slot + 124, pn_crc32c(bank, PN_BANK));
    pn8 *t = slot + 3 * PN_BLOCK;
    PN_COPY(t, "PNVRTRY1", 8);
    PN_COPY(t + 8, slot + 16, 12);
    PN_COPY(t + 20, bind, PN_BIND);
    pn_put32(t + 116, pn_crc32c(t, 116));
}
static inline void pn_seal(pn8 *slot)
{
    pn8 *t = slot + 3 * PN_BLOCK;
    PN_COPY(t + 120, "PNVRCMT1", 8);
    pn_put32(t + 128, pn_crc32c(slot, PN_BLOCK));
    pn_put32(t + 132, pn_get32(slot + 124));
    pn_put32(t + 136, pn_crc32c(t, 136));
}

typedef struct {
    void *context;
    int (*read)(void *, unsigned, unsigned, void *);
    int (*write)(void *, unsigned, unsigned, const void *);
    int (*sync)(void *);
} PnIo;

static inline int pn_budget_allows(const PnRecovery *r, unsigned bootAttempts)
{
    return r->active >= 0 && r->active < PN_SLOTS && r->safeBudget && r->sequence < ~(pn64)0 &&
           r->budget <= PN_ATTEMPTS_LIFE - PN_ATTEMPT_CHARGE && bootAttempts < PN_ATTEMPTS_BOOT;
}
static inline int pn_start_due(pn64 now, pn64 last, pn64 interval)
{
    return now >= last && now - last >= interval;
}

// CHRP can submit another snapshot while the worker is in flight. The
// caller serializes these RAM operations, separate from the media lease.
typedef struct {
    int pending, busy, uncertain;
} PnQueue;
enum { PN_UNCHANGED, PN_QUEUED, PN_LIMITED };

static inline int pn_submit(PnQueue *queue, const pn8 *committed, const pn8 *incoming, pn8 *pending, int budget)
{
    if (!queue->busy && !queue->uncertain && PN_EQUAL(incoming, committed, PN_BANK)) {
        queue->pending = 0;
        return PN_UNCHANGED;
    }
    if (!budget) return PN_LIMITED;
    PN_COPY(pending, incoming, PN_BANK);
    queue->pending = 1;
    return PN_QUEUED;
}

static inline void pn_complete(PnQueue *queue, pn8 *committed, const pn8 *pending, const pn8 *work,
                               int attempted, int verified)
{
    queue->busy = 0;
    if (verified) {
        queue->uncertain = 0;
        PN_COPY(committed, work, PN_BANK);
        queue->pending = !PN_EQUAL(pending, committed, PN_BANK);
    } else if (attempted) {
        queue->uncertain = 1;
    }
}

static inline int pn_commit(PnIo io, const PnRecovery *r, const pn8 *bank,
                            const pn8 *bind, pn8 *staged, pn8 *check)
{
    // Only the controller's compact projection may cross the media boundary.
    // The excluded fingerprint ignores empty boot-args and unused bytes, so
    // equality of that diagnostic alone cannot establish this invariant.
    pn64 excluded;
    pn32 used;
    if (!pn_budget_allows(r, 0) || !pn_project(bank, check, &excluded, &used) ||
        !PN_EQUAL(bank, check, PN_BANK)) return 0;
    unsigned block = (unsigned)(1 - r->active) * 4;
    pn8 *t = staged + 3 * PN_BLOCK;
    pn_prepare(staged, bank, bind, r->sequence + 1, r->budget + PN_ATTEMPT_CHARGE);
    if (!io.write(io.context, block + 3, 1, t) || !io.sync(io.context) ||
        !io.read(io.context, block + 3, 1, check) || !PN_EQUAL(t, check, PN_BLOCK)) return 0;
    if (!io.write(io.context, block, 3, staged) || !io.sync(io.context) ||
        !io.read(io.context, block, 3, check) || !PN_EQUAL(staged, check, 3 * PN_BLOCK)) return 0;
    pn_seal(staged);
    return io.write(io.context, block + 3, 1, t) && io.sync(io.context) &&
           io.read(io.context, block, 4, check) &&
           PN_EQUAL(staged, check, PN_SLOT) && pn_committed(check, bind);
}
#endif
