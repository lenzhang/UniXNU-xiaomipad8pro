// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include "PianoNvramBoot.h"

static unsigned checks;
#define CHECK(condition) do { assert(condition); ++checks; } while (0)

static pn8 binding[PN_BIND], prior[PN_BANK], fresh[PN_BANK], staged[PN_SLOT], check[PN_SLOT];
static pn8 baseline[PN_REGION];

typedef struct {
    pn8 bytes[PN_REGION];
    unsigned instruction, stop, tear, writes, inactive;
} Medium;

static int model_read(void *ctx, unsigned at, unsigned count, void *into)
{
    Medium *m = ctx;
    assert(at + count <= PN_BLOCKS);
    if (++m->instruction == m->stop) return 0;
    memcpy(into, m->bytes + at * PN_BLOCK, count * PN_BLOCK);
    return 1;
}
static int model_write(void *ctx, unsigned at, unsigned count, const void *from)
{
    Medium *m = ctx;
    // The active slot is never touched by any step of this transaction.
    assert(at >= m->inactive * 4 && at + count <= (m->inactive + 1) * 4);
    ++m->writes;
    if (++m->instruction == m->stop) {
        unsigned bytes = count * PN_BLOCK;
        if (m->tear < bytes) bytes = m->tear;
        memcpy(m->bytes + at * PN_BLOCK, from, bytes);
        return 0;
    }
    memcpy(m->bytes + at * PN_BLOCK, from, count * PN_BLOCK);
    return 1;
}
static int model_sync(void *ctx)
{
    Medium *m = ctx;
    return ++m->instruction != m->stop;
}

static void prepare_pair(pn8 *pair, const pn8 *bind, const pn8 *bank)
{
    for (unsigned i = 0; i < PN_SLOTS; ++i) {
        pn_prepare(pair + i * PN_SLOT, bank, bind, i + 1, i * PN_ATTEMPT_CHARGE);
        pn_seal(pair + i * PN_SLOT);
    }
}

static void record(pn8 *bank, unsigned *at, const char *key, const void *value, unsigned bytes)
{
    PnChrp p;
    assert(pn_chrp(bank, &p));
    assert(pn_append(bank + p.common, p.commonBytes, at, key, (unsigned)strlen(key), value, bytes));
    pn_put32(bank + 16, pn_adler(bank));
}
static void text(pn8 *bank, unsigned *at, const char *key, const char *value)
{
    record(bank, at, key, value, (unsigned)strlen(value));
}
static int has(const pn8 *bank, const char *key, const char *value)
{
    PnChrp p;
    unsigned at = 0;
    PnRecord r;
    assert(pn_chrp(bank, &p));
    while (pn_record(bank + p.common, p.commonBytes, &at, &r) > 0)
        if (pn_str(r.name, r.nameBytes, key)) return !value || pn_str(r.value, r.valueBytes, value);
    return 0;
}

static void security(void)
{
    pn8 base[PN_BANK], disk[PN_BANK], out[PN_BANK], diskCopy[PN_BANK];
    pn64 excluded, projectedExcluded;
    pn32 room, used;
    pn_empty_bank(base);
    pn_empty_bank(disk);
    unsigned a = 0, d = 0;
    text(base, &a, "boot-args", "signed-entry");
    text(base, &a, "csr-active-config", "signed-sip");
    text(base, &a, "boot-nonce", "signed-nonce");
    text(base, &a, "ie-advertising", "configured-other");
    text(base, &a, "backlight-level", "default");
    text(base, &a, "prev-lang:kbd", "configured-language");
    text(disk, &d, "boot-args", "disk-tampered");
    text(disk, &d, "csr-active-config", "disk-csr");
    text(disk, &d, "boot-nonce", "disk-nonce");
    text(disk, &d, "amfi-policy", "disk-amfi");
    text(disk, &d, "com.apple.System.boot-nonce", "disk-image4");
    text(disk, &d, "sep-policy", "disk-sep");
    text(disk, &d, "efi-boot-next", "disk-path");
    text(disk, &d, "efi-boot-device", "disk-path");
    text(disk, &d, "efi-boot-device-data", "disk-path");
    text(disk, &d, "preferred-networks", "private");
    text(disk, &d, "csr-data", "disk-csr");
    text(disk, &d, "7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args", "bad");
    text(disk, &d, "random-unknown", "disk-unknown");
    text(disk, &d, "00000000-0000-0000-0000-000000000123:SystemAudioVolume", "foreign");
    text(disk, &d, "40A0DDD2-77F8-4392-B4A3-1E7304206516:battery-health", "{\"ts\":123}");
    text(disk, &d, "backlight-level", "42");
    text(disk, &d, "SystemAudioVolume", "52");
    text(disk, &d, "SystemAudioVolumeDB", "db");
    text(disk, &d, "UANVRAM", "accessibility");
    text(disk, &d, "Mute", "1");
    text(disk, &d, "LocationServicesEnabled", "1");
    text(disk, &d, "bluetoothActiveControllerInfo", "active");
    text(disk, &d, "bluetoothInternalControllerInfo", "internal");
    text(disk, &d, "time-zone", "UTC");
    text(disk, &d, "rtc-offset", "0");
    text(disk, &d, "piano-next-boot-target", "macos");
    text(disk, &d, PN_QUAL_KEY, "20261210T160000Z-0123456789abcdef");
    memcpy(diskCopy, disk, PN_BANK);
    CHECK(pn_merge(base, disk, 1, out, &excluded, &room));
    CHECK(!memcmp(disk, diskCopy, PN_BANK));
    CHECK(has(out, "prev-lang:kbd", "configured-language"));
    CHECK(pn_merge(base, disk, 0, out, &excluded, &room));
    CHECK(!has(out, "prev-lang:kbd", NULL));
    CHECK(has(out, "boot-args", "signed-entry"));
    CHECK(has(out, "csr-active-config", "signed-sip"));
    CHECK(has(out, "boot-nonce", "signed-nonce"));
    CHECK(has(out, "ie-advertising", "configured-other"));
    CHECK(!has(out, "com.apple.System.boot-nonce", NULL));
    CHECK(!has(out, "amfi-policy", NULL));
    CHECK(!has(out, "sep-policy", NULL));
    CHECK(!has(out, "efi-boot-next", NULL));
    CHECK(!has(out, "efi-boot-device", NULL) && !has(out, "efi-boot-device-data", NULL));
    CHECK(!has(out, "preferred-networks", NULL) && !has(out, "csr-data", NULL));
    CHECK(!has(out, "7C436110-AB2A-4BBB-A880-FE41995C9F82:boot-args", NULL));
    CHECK(!has(out, "random-unknown", NULL));
    CHECK(!has(out, "00000000-0000-0000-0000-000000000123:SystemAudioVolume", NULL));
    CHECK(has(out, "battery-health", "{\"ts\":123}"));
    CHECK(!has(out, "40A0DDD2-77F8-4392-B4A3-1E7304206516:battery-health", NULL));
    CHECK(has(out, "backlight-level", "42"));
    CHECK(has(out, "UANVRAM", "accessibility"));
    CHECK(has(out, "SystemAudioVolume", "52"));
    CHECK(has(out, "SystemAudioVolumeDB", "db"));
    CHECK(has(out, "Mute", "1"));
    CHECK(has(out, "LocationServicesEnabled", "1"));
    CHECK(has(out, "bluetoothActiveControllerInfo", "active"));
    CHECK(has(out, "bluetoothInternalControllerInfo", "internal"));
    CHECK(has(out, "time-zone", "UTC"));
    CHECK(has(out, "rtc-offset", "0"));
    CHECK(has(out, "piano-next-boot-target", "macos"));
    CHECK(has(out, PN_QUAL_KEY, "20261210T160000Z-0123456789abcdef"));
    CHECK(pn_project(out, diskCopy, &projectedExcluded, &used) && projectedExcluded == excluded && used <= room);
    CHECK(!has(diskCopy, "boot-args", NULL));
    CHECK(!has(diskCopy, "csr-active-config", NULL));
    CHECK(!has(diskCopy, "boot-nonce", NULL));
    CHECK(pn_project(disk, out, &projectedExcluded, &used) && projectedExcluded != excluded);
    CHECK(!memcmp(diskCopy, out, PN_BANK));
    pn8 receipt[8 + PN_QUAL_MAX];
    const char *nonce = "20261210T160000Z-0123456789abcdef";
    CHECK(pn_qualification(diskCopy, 23, receipt) == 8 + strlen(nonce));
    CHECK(pn_get64(receipt) == 23 && !memcmp(receipt + 8, nonce, strlen(nonce)));

    // An unknown hint value does not prevent other reviewed keys from working.
    pn_empty_bank(disk);
    d = 0;
    text(disk, &d, "piano-next-boot-target", "\\EFI\\anything.efi");
    text(disk, &d, PN_QUAL_KEY, "invalid marker");
    text(disk, &d, "Mute", "1");
    CHECK(pn_merge(base, disk, 0, out, &excluded, &room));
    CHECK(!has(out, "piano-next-boot-target", NULL) && has(out, "Mute", "1"));
    CHECK(!has(out, PN_QUAL_KEY, NULL));
    CHECK(pn_project(out, diskCopy, &projectedExcluded, &used));
    CHECK(pn_qualification(diskCopy, 24, receipt) == 8 && pn_get64(receipt) == 24);
    pn_empty_bank(disk);
    d = 0;
    const pn8 truncated[] = {0xff};
    record(disk, &d, "UANVRAM", truncated, sizeof(truncated));
    CHECK(!pn_merge(base, disk, 0, out, &excluded, &room));
    CHECK(!pn_project(disk, out, &excluded, &used));

    pn_empty_bank(disk);
    d = 0;
    text(disk, &d, "battery-health", "common");
    text(disk, &d, "40a0ddd2-77f8-4392-b4a3-1e7304206516:battery-health", "second");
    CHECK(!pn_merge(base, disk, 0, out, &excluded, &room));
    d = 0;
    pn_empty_bank(disk);
    text(disk, &d, "boot-args", "disk");
    disk[1000] ^= 1;
    CHECK(!pn_merge(base, disk, 0, out, &excluded, &room));
    disk[1000] ^= 1;
    disk[33] ^= 1;
    pn_put32(disk + 16, pn_adler(disk));
    CHECK(!pn_merge(base, disk, 0, out, &excluded, &room));
    disk[33] ^= 1;
    pn_put32(disk + 16, pn_adler(disk));
    CHECK(pn_merge(base, disk, 0, out, &excluded, &room));
    // Overwide partition, valid checksum and Adler: refusal is bounds-based.
    disk[34] = disk[35] = 0xff;
    disk[33] = pn_chrp_sum(disk + 32);
    pn_put32(disk + 16, pn_adler(disk));
    CHECK(!pn_merge(base, disk, 0, out, &excluded, &room));
}

static void faults(void)
{
    unsigned at = 0;
    pn_empty_bank(prior);
    text(prior, &at, "battery-health", "first");
    at = 0;
    pn_empty_bank(fresh);
    text(fresh, &at, "UANVRAM", "new-ui");
    text(fresh, &at, "battery-health", "new");
    prepare_pair(baseline, binding, prior);
    PnRecovery r = pn_recover(baseline, binding);
    CHECK(r.active == 1 && r.sequence == 2 && r.budget == PN_ATTEMPT_CHARGE);

    // Each write, barrier and read-back may be interrupted. Include tears on
    // both sides of the reservation and commit CRCs, and inside each bank page.
    const unsigned torn[] = {0, 1, 7, 8, 16, 20, 116, 119, 120, 121, 128,
                             136, 139, 140, 141, 2047, 4095, 4096, 4120, 8191, 8192, 12287, 12288};
    for (unsigned step = 1; step <= 9; ++step) {
        for (unsigned i = 0; i < sizeof(torn) / sizeof(*torn); ++i) {
            Medium m = {.stop = step, .tear = torn[i]};
            memcpy(m.bytes, baseline, PN_REGION);
            PnIo io = {&m, model_read, model_write, model_sync};
            CHECK(!pn_commit(io, &r, fresh, binding, staged, check));
            CHECK(!memcmp(m.bytes + PN_SLOT, baseline + PN_SLOT, PN_SLOT));
            PnRecovery recovered = pn_recover(m.bytes, binding);
            int fullyWritten = step > 7 || (step == 7 && torn[i] >= 140);
            // A tear ending inside the checksum can land the full seal if the
            // untouched suffix already equals its zeros. Validate the bytes.
            if (step == 7 && pn_committed(m.bytes, binding)) fullyWritten = 1;
            CHECK(recovered.active == (fullyWritten ? 0 : 1));
            CHECK(recovered.sequence == (fullyWritten ? 3u : 2u));
            CHECK(has(m.bytes + recovered.active * PN_SLOT + PN_BLOCK, "battery-health",
                      fullyWritten ? "new" : "first"));
            if (step > 1 || torn[i] >= 120) CHECK(recovered.budget == 2 * PN_ATTEMPT_CHARGE);
            if (step == 1 && torn[i] == 8) CHECK(recovered.safeBudget); // old prefix untouched
        }
    }

    Medium m = {0};
    memcpy(m.bytes, baseline, PN_REGION);
    PnIo io = {&m, model_read, model_write, model_sync};
    CHECK(pn_commit(io, &r, fresh, binding, staged, check) && m.writes == 3 && m.instruction == 9);
    r = pn_recover(m.bytes, binding);
    CHECK(r.active == 0 && r.sequence == 3);
    m.inactive = 1;
    pn8 tainted[PN_BANK];
    memcpy(tainted, fresh, PN_BANK);
    PnChrp chrp;
    CHECK(pn_chrp(tainted, &chrp));
    at = 0;
    PnRecord old;
    while (pn_record(tainted + chrp.common, chrp.commonBytes, &at, &old) > 0) {}
    text(tainted, &at, "boot-args", "invalid-for-storage");
    unsigned priorWrites = m.writes;
    CHECK(!pn_commit(io, &r, tainted, binding, staged, check) && m.writes == priorWrites);
    pn_empty_bank(tainted);
    at = 0;
    text(tainted, &at, "boot-args", "");
    CHECK(!pn_commit(io, &r, tainted, binding, staged, check) && m.writes == priorWrites);
    pn_empty_bank(tainted);
    tainted[PN_BANK - 1] = 1;
    pn_put32(tainted + 16, pn_adler(tainted));
    CHECK(!pn_commit(io, &r, tainted, binding, staged, check) && m.writes == priorWrites);
    CHECK(pn_commit(io, &r, prior, binding, staged, check));
    r = pn_recover(m.bytes, binding);
    CHECK(r.active == 1 && r.sequence == 4);
    m.bytes[PN_SLOT + PN_BLOCK + 33] ^= 1;
    CHECK(pn_recover(m.bytes, binding).sequence == 3); // newest bank corrupted
    m.bytes[PN_BLOCK + 33] ^= 1;
    CHECK(pn_recover(m.bytes, binding).active < 0); // both slots corrupted
    CHECK(!pn_commit(io, &((PnRecovery){0, 0, 0, -1, 0}), prior, binding, staged, check));

    memcpy(m.bytes, baseline, PN_REGION);
    m.bytes[3 * PN_BLOCK + 116] ^= 1; // ambiguous durable reservation
    r = pn_recover(m.bytes, binding);
    CHECK(r.sequence == 2 && !r.safeBudget && !pn_budget_allows(&r, 0));
    memcpy(m.bytes, baseline, PN_REGION);
    binding[8] ^= 1;
    CHECK(pn_recover(m.bytes, binding).active < 0);
    binding[8] ^= 1;
    memcpy(m.bytes, baseline + PN_SLOT, PN_SLOT);
    CHECK(pn_recover(m.bytes, binding).active < 0); // ambiguous sequence
}

// Every byte boundary of each of the three writes, in both slot directions.
// Include a sector mosaic (arbitrary subsets of the body and trailer) below.
static void all_tears(void)
{
    static Medium m;
    static pn8 expected[PN_SLOT];
    PnIo io = {&m, model_read, model_write, model_sync};
    pn_prepare(expected, fresh, binding, 3, 2 * PN_ATTEMPT_CHARGE);
    pn_seal(expected);
    for (unsigned inactive = 0; inactive < PN_SLOTS; ++inactive) {
        m.inactive = inactive;
        for (unsigned i = 0; i < PN_SLOTS; ++i) {
            unsigned which = i == inactive ? 0 : 1;
            memcpy(m.bytes + i * PN_SLOT, baseline + which * PN_SLOT, PN_SLOT);
        }
        PnRecovery r = pn_recover(m.bytes, binding);
        pn8 *candidate = m.bytes + inactive * PN_SLOT;
        CHECK(r.active == (int)(1 - inactive));
        for (unsigned step = 1; step <= 7; step += 3) {
            unsigned bytes = step == 4 ? 3 * PN_BLOCK : PN_BLOCK;
            for (unsigned tear = 0; tear <= bytes; ++tear) {
                memcpy(candidate, baseline, PN_SLOT);
                m.instruction = 0;
                m.stop = step;
                m.tear = tear;
                CHECK(!pn_commit(io, &r, fresh, binding, staged, check));
                CHECK(!memcmp(m.bytes + r.active * PN_SLOT, baseline + PN_SLOT, PN_SLOT));
                PnRecovery cold = pn_recover(m.bytes, binding);
                int landed = !memcmp(candidate, expected, PN_SLOT);
                CHECK(cold.active == (landed ? (int)inactive : r.active));
                CHECK(cold.sequence == (landed ? 3u : 2u));
                if (step > 1 || tear >= 120) CHECK(cold.budget == 2 * PN_ATTEMPT_CHARGE);
            }
        }
    }
}

static pn32 random_word(void)
{
    static pn32 state = 0xfec126b1;
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

static void fuzz(void)
{
    pn8 input[PN_BANK], projected[PN_BANK], out[PN_BANK], pair[PN_REGION];
    pn64 excluded;
    pn32 used, room;
    memcpy(pair, baseline, PN_REGION);
    for (unsigned i = 0; i < 4096; ++i) {
        memcpy(input, fresh, PN_BANK);
        for (unsigned j = 0; j < 1 + i % 8; ++j) {
            unsigned pos = random_word() % (i % 3 ? 96 : PN_BANK);
            input[pos] ^= (pn8)(1u << (random_word() % 8));
        }
        // Reach the partition walker and record/escape parser past checksums.
        input[1] = pn_chrp_sum(input);
        input[33] = pn_chrp_sum(input + 32);
        pn_put32(input + 16, pn_adler(input));
        if (pn_project(input, projected, &excluded, &used)) {
            CHECK(pn_project(projected, out, &excluded, &room));
            CHECK(room == used && !excluded && !memcmp(out, projected, PN_BANK));
        }
        // Randomly retain old 512-byte sectors, including on the last page.
        pn_prepare(pair, fresh, binding, 3, 2 * PN_ATTEMPT_CHARGE);
        pn_seal(pair);
        pn32 mask = random_word();
        for (unsigned j = 0; j < PN_SLOT / 512; ++j)
            if ((mask >> j) & 1) memcpy(pair + j * 512, baseline + j * 512, 512);
        PnRecovery r = pn_recover(pair, binding);
        CHECK((r.active == 1 && r.sequence == 2) || (r.active == 0 && r.sequence == 3));
        CHECK(!memcmp(pair + r.active * PN_SLOT + PN_BLOCK, r.active ? prior : fresh, PN_BANK));
    }
}

static void capacity(void)
{
    pn8 base[PN_BANK], disk[PN_BANK], merged[PN_BANK], compact[PN_BANK], value[2048];
    pn64 excluded;
    pn32 room, used;
    // Step 3.6.22 has an 8 KiB bank but only 2048 bytes in common.
    pn_empty_bank(base);
    memset(base + 32, 0, PN_BANK - 32);
    pn_partition(base + 32, 2064, "common", 6);
    pn_partition(base + 2096, PN_BANK - 2096, "free", 4);
    pn_put32(base + 16, pn_adler(base));
    pn_empty_bank(disk);
    CHECK(pn_merge(base, disk, 0, merged, &excluded, &room));
    CHECK(room == sizeof(value) - sizeof("boot-args="));
    memset(value, 'V', sizeof(value));
    const unsigned full = room - sizeof("UANVRAM=");
    for (unsigned cycle = 0; cycle < 256; ++cycle) {
        unsigned at = 0, bytes = cycle % 3 == 0 ? full : cycle % 3 == 1 ? full + 1 : 0;
        pn_empty_bank(disk);
        if (bytes) record(disk, &at, "UANVRAM", value, bytes);
        else text(disk, &at, "prev-lang:kbd", "en-US:0");
        CHECK(pn_merge(base, disk, 0, merged, &excluded, &room) == (bytes <= full));
        if (bytes > full) continue;
        CHECK(!memcmp(base + 2096, merged + 2096, PN_BANK - 2096));
        CHECK(pn_project(merged, compact, &excluded, &used) && used == at && !memcmp(compact, disk, PN_BANK));
        if (!bytes) CHECK(!has(merged, "UANVRAM", NULL) && pn_zero(merged + 48 + at, 2048 - at));
    }
    unsigned at = 2049;
    CHECK(!pn_append(value, 2048, &at, "x", 1, value, 1));
    at = 0;
    CHECK(!pn_append(value, 2048, &at, "x", 1, value, UINT32_MAX));
    pn_empty_bank(disk);
    CHECK(pn_append(disk + 48, 16, &at, "UANVRAM", 7, value, 7) && at == 16);
    at = 0;
    PnRecord last;
    CHECK(pn_record(disk + 48, 16, &at, &last) == 1 && pn_record(disk + 48, 16, &at, &last) == 0);
}

static void wear(void)
{
    CHECK(pn_crc32c((const pn8 *)"123456789", 9) == 0xe3069283u);
    CHECK(!pn_start_due(899, 0, 900));
    CHECK(pn_start_due(900, 0, 900));
    CHECK(!pn_start_due(899, 900, 900));

    // Feed one changed snapshot per second. The first attempt and all later
    // attempts obey the same settle interval, independent of sync pressure.
    PnRecovery r = {2, 0, 0, 1, 1};
    unsigned attempts = 0;
    pn64 last = 0;
    for (pn64 seconds = 0; seconds <= 100000; ++seconds) {
        if (!pn_start_due(seconds, last, PN_INTERVAL_SEC) || !pn_budget_allows(&r, attempts)) continue;
        CHECK(seconds - last == PN_INTERVAL_SEC);
        last = seconds;
        ++attempts;
        r.budget += PN_ATTEMPT_CHARGE;
    }
    CHECK(attempts == PN_ATTEMPTS_BOOT);
    CHECK(!pn_budget_allows(&r, attempts));
    r.budget = PN_ATTEMPTS_LIFE - PN_ATTEMPT_CHARGE;
    CHECK(pn_budget_allows(&r, 0));
    r.budget += PN_ATTEMPT_CHARGE;
    CHECK(!pn_budget_allows(&r, 0));
    r.budget = 0;
    r.sequence = UINT64_MAX;
    CHECK(!pn_budget_allows(&r, 0));

    pn8 a[PN_BANK], b[PN_BANK], aa[PN_BANK], bb[PN_BANK];
    pn64 x, y;
    pn32 used;
    pn_empty_bank(a);
    pn_empty_bank(b);
    unsigned at = 0;
    text(a, &at, "UANVRAM", "osk");
    text(a, &at, "Mute", "1");
    at = 0;
    text(b, &at, "Mute", "1");
    text(b, &at, "UANVRAM", "osk");
    pn_put32(b + 20, 99999); // generation changes on every CHRP sync
    pn_put32(b + 16, pn_adler(b));
    CHECK(pn_project(a, aa, &x, &used) && pn_project(b, bb, &y, &used) && x == y);
    CHECK(!memcmp(aa, bb, PN_BANK)); // no physical write for equality
}

static void coalescing(void)
{
    pn8 committed[PN_BANK], pending[PN_BANK], work[PN_BANK];
    PnQueue queue = {0};
    memcpy(committed, prior, PN_BANK);
    CHECK(pn_submit(&queue, committed, committed, pending, 1) == PN_UNCHANGED && !queue.pending);
    CHECK(pn_submit(&queue, committed, fresh, pending, 1) == PN_QUEUED && queue.pending);
    CHECK(pn_submit(&queue, committed, prior, pending, 1) == PN_UNCHANGED && !queue.pending);
    CHECK(pn_submit(&queue, committed, fresh, pending, 1) == PN_QUEUED);

    queue.busy = 1;
    memcpy(work, pending, PN_BANK);
    CHECK(pn_submit(&queue, committed, prior, pending, 1) == PN_QUEUED); // newer reversion
    pn_complete(&queue, committed, pending, work, 1, 1);
    CHECK(!queue.busy && queue.pending && !memcmp(committed, fresh, PN_BANK) && !memcmp(pending, prior, PN_BANK));
    queue.busy = 1;
    memcpy(work, pending, PN_BANK);
    pn_complete(&queue, committed, pending, work, 1, 0);
    CHECK(queue.pending && queue.uncertain);
    // A failed final barrier leaves the actual disk uncertain. A submission
    // equal to the last acknowledged bank must still reconcile with media.
    CHECK(pn_submit(&queue, committed, fresh, pending, 1) == PN_QUEUED && queue.pending);
    CHECK(pn_submit(&queue, committed, prior, pending, 0) == PN_LIMITED && !memcmp(pending, fresh, PN_BANK));
    pn_complete(&queue, committed, pending, fresh, 0, 1);
    CHECK(!queue.busy && !queue.pending && !queue.uncertain);
}

#define PROP(s) ((PnProperty){(pn8 *)(s), sizeof(s)})
static void boot(void)
{
    PnProperty empty = {0, 0};
    CHECK(pn_boot_writable(PROP("native-ufs-root=1 data-persist=2"), empty));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=0 piano-boot-args=ram"), PROP("native-ufs-root=1 data-persist=2")));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=1"), empty));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2 data-persist=1"), empty));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=1 data-persist=2"), empty));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2"), PROP("data-persist=0 data-persist=2")));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2"), PROP("other=1 data-persist=0")));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2"), PROP("native-ufs-root=1 data-persist=1")));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2 sheng-data-reset=1"), empty));
    CHECK(!pn_boot_writable(PROP("native-ufs-root=1 data-persist=2"), PROP("data-store-replace=0x1234")));
    CHECK(pn_boot_writable(PROP("native-ufs-root=1 data-persist=2 data-store-flatten=1"), empty));

    pn8 chosen[172] = {0};
    pn_put32(chosen, 2);
    memcpy(chosen + 8, "piano-boot-args", 15);
    pn_put32(chosen + 40, 15);
    memcpy(chosen + 44, "data-persist=2", 15);
    memcpy(chosen + 60, "piano-boot-args-ram", 19);
    pn_put32(chosen + 92, 15);
    memcpy(chosen + 96, "data-persist=0", 15);
    PnProperty line = PROP("native-ufs-root=1 data-persist=2 piano-boot-args=ram");
    CHECK(!pn_boot_writable(line, pn_tail(chosen, sizeof(chosen), line)));
    line = PROP("native-ufs-root=1 data-persist=2 piano-boot-args=0");
    CHECK(pn_boot_writable(line, pn_tail(chosen, sizeof(chosen), line)));
    CHECK(pn_property(chosen, 60, "piano-boot-args-ram").bytes == NULL);
    chosen[44] = 1;
    CHECK(!pn_tail(chosen, sizeof(chosen), PROP("data-persist=2")).bytes);
    chosen[44] = 'd';
    pn8 longTail[4200] = {0};
    pn_put32(longTail, 1);
    memcpy(longTail + 8, "piano-boot-args-1", sizeof("piano-boot-args-1"));
    memcpy(longTail + 44, "  native-ufs-root=1  ", 21);
    pn_put32(longTail + 40, 21);
    line = PROP("piano-boot-args data-persist=2");
    CHECK(pn_boot_writable(line, pn_tail(longTail, sizeof(longTail), line)));
    memset(longTail + 65, 'x', 4075);
    pn_put32(longTail + 40, 4096);
    CHECK(!pn_boot_writable(line, pn_tail(longTail, sizeof(longTail), line)));

    pn_put64(binding + 72, 10000);
    pn_put64(binding + 80, 2000);
    PnExtent extent = {8000, 10000 + pn_window_blocks(2000) + 1024 * 256 - 1, 0, 2};
    CHECK(pn_boot_extent(PROP("native-ufs-root=1 data-persist=2 native-ufs-pool-only=1"), empty, binding, &extent));
    CHECK(pn_boot_extent(PROP("native-ufs-root=1 data-persist=2 data-store-part=macos_data data-store-lba=10000"), empty, binding, &extent));
    CHECK(!pn_boot_extent(PROP("data-store-part=linux_data"), empty, binding, &extent));
    CHECK(!pn_boot_extent(PROP("native-ufs-pool-only=1 native-ufs-root-part=linux_rootfs"), empty, binding, &extent));
    CHECK(!pn_boot_extent(PROP("data-store-part=macos_data native-ufs-root-part=macos_data"), empty, binding, &extent));
    CHECK(!pn_boot_extent(PROP("data-store-part=macos_data log-reserve=288"), empty, binding, &extent));
    CHECK(!pn_boot_extent(PROP("data-store-part=macos_data data-store-lba=9999"), empty, binding, &extent));
}

int main(void)
{
    memcpy(binding, PN_MAP_MAGIC, 8);
    binding[8] = 1;
    binding[24] = 2;
    binding[40] = 3;
    security();
    faults();
    all_tears();
    fuzz();
    capacity();
    wear();
    coalescing();
    boot();
    printf("Path B C tests: %u checks passed\n", checks);
    return 0;
}
