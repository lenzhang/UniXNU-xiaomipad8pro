/* SPDX-License-Identifier: MIT */
/* Per-surface GPU fence (NativeAdrenoSurfaceFence.h): the table's rules, then the same rules through the real user client's
 * SubmitPins with and without a manifest over test_userclient's SMMU and CP fixture. Run by `test_userclient --surface-fence`. */
#ifndef PIANO_A830_SURFACE_FENCE_TESTS_H
#define PIANO_A830_SURFACE_FENCE_TESTS_H
#include "NativeAdrenoSurfaceFence.h"
#include <atomic>
#include <thread>

namespace surfacefence {

using Table = NativeAdrenoSurfaceFenceTable;
using Reply = NativeAdrenoSurfaceFenceReply;

static Reply ask(const Table &t, uint64_t pa, uint32_t global)
{
    Reply r{};
    r.global = global;
    t.query(pa, global, &r);
    return r;
}
static void put(Table &t, uint64_t pa, uint32_t fence, bool complete = true)
{
    t.record(&pa, 1, complete, fence);
}
/* Pages that land in the same set as `pa`. */
static std::vector<uint64_t> sameSet(uint64_t pa, size_t count)
{
    std::vector<uint64_t> out{pa};
    for (uint64_t next = pa + 4096; out.size() < count; next += 4096)
        if (Table::setFor(next) == Table::setFor(pa)) out.push_back(next);
    return out;
}

static void tableRules()
{
    static_assert(NativeAdrenoSurfaceFenceSets == 64 && NativeAdrenoSurfaceFenceWays == 4 && NativeAdrenoSurfaceFenceRings == 1);
    const uint64_t S = 0x40000000, X = 0x50000000;
    CHECK(Table::setFor(S) < 64 && Table::setFor(X) < 64);

    {   /* The exclusion property: another client's write to PA-X does not raise PA-S's target. */
        auto *t = new Table{};
        put(*t, S, 7);
        put(*t, X, 10);   /* a background client's later work */
        put(*t, X + 4096, 11);
        Reply r = ask(*t, S, 12);
        CHECK(r.matched == 1 && r.target == 7 && !r.unmanifested && r.global == 12);
        r = ask(*t, S + 123, 12);   /* any address inside the page */
        CHECK(r.matched == 1 && r.target == 7);
        /* The surface written again: its own newest fence, never an older one. */
        put(*t, S, 9);
        put(*t, S, 8);
        CHECK(ask(*t, S, 12).target == 9);
        /* An unknown page: today's rule. */
        r = ask(*t, 0x60000000, 12);
        CHECK(!r.matched && r.target == 12 && !r.unmanifested);
        r = ask(*t, 0, 12);
        CHECK(!r.matched && r.target == 12);
        delete t;
    }
    {   /* Unmanifested submits raise matched queries (and only matched ones: unmatched is global anyway). */
        auto *t = new Table{};
        put(*t, S, 5);
        t->record(nullptr, 0, false, 11);   /* no manifest */
        CHECK(t->unmanifestedHigh() == 11 && t->lastSubmitted() == 11);
        Reply r = ask(*t, S, 12);
        CHECK(r.matched == 1 && r.unmanifested == 1 && r.target == 11);
        /* A complete manifest that writes no BO is not unmanifested and changes nothing. */
        t->record(nullptr, 0, true, 12);
        CHECK(t->unmanifestedHigh() == 11 && t->lastSubmitted() == 12);
        /* An incomplete one (unresolved handle) is, even with pages listed. */
        const uint64_t pas[2] = {X, X + 4096};
        t->record(pas, 2, false, 13);
        CHECK(t->unmanifestedHigh() == 13);
        CHECK(!ask(*t, X, 13).matched);   /* its pages were not keyed */
        r = ask(*t, S, 14);
        CHECK(r.matched && r.unmanifested && r.target == 13);
        /* A target above what the ring issued is clamped to the ring. */
        r = ask(*t, S, 12);
        CHECK(r.matched && r.target == 12);
        /* More pages than the cap: incomplete. */
        std::vector<uint64_t> many(NativeAdrenoSurfaceFenceMaxWrites + 1);
        for (size_t i = 0; i < many.size(); ++i) many[i] = 0x70000000 + 4096 * i;
        t->record(many.data(), uint32_t(many.size()), true, 20);
        CHECK(t->unmanifestedHigh() == 20 && !ask(*t, many[0], 20).matched);
        t->record(many.data(), NativeAdrenoSurfaceFenceMaxWrites, true, 21);
        CHECK(t->unmanifestedHigh() == 20 && ask(*t, many[0], 21).target == 21);
        delete t;
    }
    {   /* Eviction keeps the set's high-water: a page that comes back never gets a lower fence than anything the set lost. */
        auto *t = new Table{};
        const auto pages = sameSet(S, 7);
        for (size_t i = 0; i < 4; ++i) put(*t, pages[i], uint32_t(10 * (i + 1)));
        CHECK(ask(*t, pages[0], 99).target == 10 && ask(*t, pages[3], 99).target == 40);
        put(*t, pages[4], 50);   /* evicts pages[0] (fence 10), the least recently written */
        CHECK(t->stats.evictions == 1);
        CHECK(!ask(*t, pages[0], 99).matched);
        CHECK(ask(*t, pages[1], 99).target == 20 && ask(*t, pages[4], 99).target == 50);
        put(*t, pages[0], 5);   /* back with an older fence than it was evicted with */
        CHECK(ask(*t, pages[0], 99).target >= 10);
        /* A page that never had a slot inherits the set's high-water too (pages[1] fence 20 was evicted by pages[0]'s return). */
        put(*t, pages[5], 3);
        CHECK(ask(*t, pages[5], 99).target >= 20);
        put(*t, pages[6], 60);
        CHECK(ask(*t, pages[6], 99).target == 60);
        /* The newest write of a still-resident page is unaffected by evictions elsewhere. */
        CHECK(ask(*t, pages[4], 99).target == 50);
        /* Pages of other sets are not touched. */
        put(*t, X, 77);
        CHECK(Table::setFor(X) == Table::setFor(pages[0]) || ask(*t, X, 99).target == 77);
        delete t;
    }
    {   /* Recovery: a new epoch raises the unmanifested high-water to everything issued so far, once per epoch. */
        auto *t = new Table{};
        put(*t, S, 7);
        t->record(nullptr, 0, true, 9);
        t->recordRecovery(0, 9);   /* the boot epoch: nothing happens */
        CHECK(t->unmanifestedHigh() == 0 && t->stats.recoveries == 0);
        t->recordRecovery(1, 30);
        CHECK(t->unmanifestedHigh() == 30 && t->stats.recoveries == 1);
        Reply r = ask(*t, S, 30);
        CHECK(r.matched && r.unmanifested && r.target == 30);
        t->recordRecovery(1, 50);   /* same epoch: no second raise */
        CHECK(t->unmanifestedHigh() == 30 && t->stats.recoveries == 1);
        delete t;
    }
    {   /* Wrap: fence 0 is skipped, newer is the signed distance. */
        auto *t = new Table{};
        put(*t, S, UINT32_MAX - 1);
        CHECK(ask(*t, S, UINT32_MAX).target == UINT32_MAX - 1);
        put(*t, S, UINT32_MAX);
        put(*t, S, 1);   /* after the wrap */
        CHECK(ask(*t, S, 2).target == 1);
        put(*t, S, UINT32_MAX);   /* an old fence never lowers it */
        CHECK(ask(*t, S, 2).target == 1);
        t->record(nullptr, 0, false, UINT32_MAX - 3);   /* old unmanifested */
        t->record(nullptr, 0, false, 2);
        CHECK(t->unmanifestedHigh() == 2 && ask(*t, S, 2).target == 2);
        CHECK(NativeAdrenoSurfaceFenceMax(0, 5) == 5 && NativeAdrenoSurfaceFenceMax(5, 0) == 5 && !NativeAdrenoSurfaceFenceNewer(0, 0));
        delete t;
    }
}

/* One writer churns a set (the surface's page among pages that evict each other), readers must never see a fence for the
 * surface's page that is lower than a previous answer, nor one the writer never recorded for any page of that set. */
static void concurrentReads()
{
    auto *t = new Table{};
    const auto pages = sameSet(0x40000000, 9);
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> published{0};
    std::atomic<unsigned> bad{0};
    std::thread writer([&] {
        uint32_t fence = 0;
        for (unsigned n = 0; n < 200000; ++n) {
            ++fence;
            put(*t, pages[0], fence);
            published.store(fence, std::memory_order_release);
            for (size_t i = 1; i < pages.size(); ++i) put(*t, pages[i], ++fence);
        }
        stop = true;
    });
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r)
        readers.emplace_back([&] {
            uint32_t last = 0;
            while (!stop.load(std::memory_order_acquire)) {
                const uint32_t floor = published.load(std::memory_order_acquire);
                Reply reply = ask(*t, pages[0], UINT32_MAX / 2);
                if (!reply.matched) continue;   /* evicted, or no stable read */
                if (int32_t(reply.target - last) < 0 || int32_t(reply.target - floor) < 0) ++bad;
                last = reply.target;
            }
        });
    writer.join();
    for (auto &r : readers) r.join();
    CHECK(!bad);
    delete t;
}

/* The physical pages (page-aligned addresses) that carry `fence` in the table. */
static std::vector<uint64_t> pagesWithFence(const Table &t, uint32_t fence)
{
    std::vector<uint64_t> out;
    for (const auto &set : t.set)
        for (const auto &slot : set.slot)
            if (slot.pa && slot.fence[0] == fence) out.push_back(slot.pa);
    return out;
}

static int wireThrough()
{
    static_assert(NativeAdrenoMethodSubmitPins == 22);
    Path p;
    CHECK(!exposed(p));
    CHECK(!p.client.setScope(NativeAdrenoAbiMaxQueues, Base, ArenaBytes / 2));
    const NativeAdrenoAbiDeviceInfo device{0x43050a01, 2u << 20, 0x100000, 0x200000, Base, ArenaBytes, 15, 3, 1, 6, 1, 0};
    CHECK(!p.client.attachDeviceInfo(&device));
    p.execbuf.enableSurfaceGeneration();
    /* Several jobs in flight at once (machdep.piano_gpu_ext_inflight), as WindowServer's and an app's jobs are. */
    __atomic_store_n(&adreno830_ext_inflight, 6u, __ATOMIC_RELAXED);
    std::memset(&native_adreno_surface_fence_table, 0, sizeof(native_adreno_surface_fence_table));
    Table &table = native_adreno_surface_fence_table;

    const uint64_t ib = allocMapped(p.client, 4096, Base);
    const uint64_t background = allocMapped(p.client, 4096, Base + 0x1000);
    /* The surface: an imported two-page BO (the fixture's pages are base+2*offset). */
    const uint64_t surfaceBase = fixture.next_physical;
    const NativeAdrenoAbiBoImport import{0x10000000, 8192,0};
    NativeAdrenoAbiBoAllocReply imported{};
    CHECK(!p.client.importBo(&import, reinterpret_cast<void *>(0x77), &imported));
    NativeAdrenoAbiBoMap map{imported.handle, Base + 0x4000, 3, 0, 2, 0};
    NativeAdrenoAbiBoMapReply mapped{};
    CHECK(!p.client.mapBo(&map, &mapped));
    const uint64_t surfacePage0 = surfaceBase, surfacePage1 = surfaceBase + 2 * 4096;
    struct Publication {
        const NativeAdrenoRing &ring;
        const Table &table;
        uint32_t before = 0;
        unsigned observed = 0;
    } publication{p.ring,table};
    const NativeAdrenoSubmitLocks locks{&publication,
        [](void *cookie,NativeAdrenoSubmitLock which) {
            auto &s = *static_cast<Publication *>(cookie);
            if(which==NativeAdrenoSubmitLockRing)s.before=s.ring.lastSubmitted();
        },
        [](void *cookie,NativeAdrenoSubmitLock which) {
            auto &s = *static_cast<Publication *>(cookie);
            if(which==NativeAdrenoSubmitLockRing && s.before!=s.ring.lastSubmitted()) {
                CHECK(s.table.lastSubmitted()==s.ring.lastSubmitted());
                ++s.observed;
            }
        }};
    CHECK(!p.execbuf.attachLocks(&locks));

    auto submitManifest = [&](uint32_t flags, std::initializer_list<NativeAdrenoAbiSubmitAccessLegacy> accesses, uint64_t wait = 0) {
        NativeAdrenoAbiSubmitPins request{};
        auto &manifest=request.commands;
        manifest.base.buffer_count = 1;
        manifest.base.wait_fence = wait;
        manifest.base.buffers[0] = {ib, Base, 4};
        manifest.manifest_flags = flags;
        manifest.access_count = uint32_t(accesses.size());
        auto *payload = reinterpret_cast<uint8_t *>(manifest.accesses);
        size_t at = 0;
        for (const auto &access : accesses) {memcpy(payload + at, &access, sizeof(access)); at += sizeof(access);}
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!pinCall(p.client, p.execbuf, &request, sizeof(request), &reply, sizeof(reply)));
        return uint32_t(reply.fence);
    };
    const uint32_t full = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete;
    const auto retire = [&](uint32_t fence) {
        const NativeAdrenoAbiWaitFence wait{fence, 0};
        complete(fence);
        CHECK(!abiCall(p.client, 6, &wait, sizeof(wait)));
    };
    const auto retired = [&] {return uint32_t(fencemem[1]);};

    /* 1. A background client's manifested write to its own BO: the surface is unknown, the answer is today's rule. */
    const uint32_t f1 = submitManifest(full, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}});
    CHECK(f1 && table.lastSubmitted() == f1 && table.unmanifestedHigh() == 0);
    CHECK(pagesWithFence(table, f1).size() == 1);
    Reply r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(!r.matched && r.target == f1);

    /* 2. The surface's own write, then more background work behind it: the surface's target stays at its own fence. */
    const uint32_t f2 = submitManifest(full, {{imported.handle, 0, 2 | NativeAdrenoAccessFlagWrite},
                                              {background, 0, 1 | NativeAdrenoAccessFlagRead}}, f1);
    const uint32_t f3 = submitManifest(full, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}}, f2);
    CHECK(f2 == f1 + 1 && f3 == f2 + 1 && p.ring.lastSubmitted() == f3);
    r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(r.matched && !r.unmanifested && r.target == f2 && r.global == f3);
    /* The surface's page 0 is the BO base. A write that starts at page 1 keys that page as well. */
    CHECK(!ask(table, surfacePage1, f3).matched);
    /* With the CP past f2 only, the surface is retired while the ring's newest (the background's f3) is not: the flip proceeds. */
    complete(f2);
    CHECK(int32_t(retired() - r.target) >= 0 && int32_t(retired() - r.global) < 0);

    /* 3. A write at offset page 1 keys both the BO base and that page. */
    const uint32_t f4 = submitManifest(full, {{imported.handle, 1, 1 | NativeAdrenoAccessFlagWrite}});
    r = ask(table, surfacePage1, p.ring.lastSubmitted());
    CHECK(r.matched && r.target == f4);
    r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(r.matched && r.target == f4);   /* the BO's identity moves with its newest write */

    /* 4. A complete manifest with only reads writes nothing: nothing recorded as unmanifested, nothing keyed. */
    const uint32_t f5 = submitManifest(full, {{imported.handle, 0, 2 | NativeAdrenoAccessFlagRead}});
    CHECK(table.unmanifestedHigh() == 0 && table.lastSubmitted() == f5);
    r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(r.matched && r.target == f4);

    /* 5. A manifest without the Complete flag, and a submit with no manifest: unmanifested, every matched target is raised. */
    const uint32_t f6 = submitManifest(NativeAdrenoManifestFlagHasManifest, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}});
    CHECK(table.unmanifestedHigh() == f6);
    r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(r.matched && r.unmanifested && r.target == f6);
    NativeAdrenoAbiSubmitPins plain{};
    plain.commands.base.buffer_count = 1;
    plain.commands.base.buffers[0] = {ib, Base, 4};
    NativeAdrenoAbiSubmitReply plainReply{};
    CHECK(!pinCall(p.client, p.execbuf, &plain, sizeof(plain), &plainReply, sizeof(plainReply)));
    const uint32_t f7 = uint32_t(plainReply.fence);
    CHECK(f7 == f6 + 1 && table.unmanifestedHigh() == f7);
    r = ask(table, surfacePage0, p.ring.lastSubmitted());
    CHECK(r.matched && r.unmanifested && r.target >= f7 && r.target == f7);
    CHECK(!ask(table, 0x7ff000, p.ring.lastSubmitted()).matched);

    /* 6. An access the table cannot resolve to a page (no handle) is refused by the manifest check, so nothing is recorded. */
    {
        const uint64_t before = table.stats.records;
        NativeAdrenoAbiSubmitPins request{};
        auto &manifest=request.commands;
        manifest.base.buffer_count = 1;
        manifest.base.buffers[0] = {ib, Base, 4};
        manifest.manifest_flags = full;
        manifest.access_count = 1;
        const NativeAdrenoAbiSubmitAccessLegacy ghost{0x7777, 0, 1 | NativeAdrenoAccessFlagWrite};
        memcpy(manifest.accesses, &ghost, sizeof(ghost));
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(pinCall(p.client, p.execbuf, &request, sizeof(request), &reply, sizeof(reply)) == kIOReturnBadArgument);
        CHECK(table.stats.records == before && p.ring.lastSubmitted() == f7);
    }

    /* 7. A device recovery epoch raises the unmanifested high-water to everything issued. */
    table.recordRecovery(1, p.ring.lastSubmitted());
    CHECK(table.unmanifestedHigh() == f7);

    for(uint32_t fence=f1;fence!=f7+1;++fence)retire(fence);
    CHECK(!p.execbuf.outstanding());
    CHECK(publication.observed==7 && !p.execbuf.attachLocks(nullptr));
    __atomic_store_n(&adreno830_ext_inflight, 0u, __ATOMIC_RELAXED);
    const NativeAdrenoAbiBoFree freeImport{imported.handle};
    CHECK(!p.client.freeBo(&freeImport));
    CHECK(!p.client.releaseAll(&ringclock, 0));
    CHECK(!p.vm.objectCount() && !p.tables.retireAfterQuiescence() && !p.tables.release() && fixture.live.empty());
    return 0;
}

}   // namespace surfacefence

static int surfaceFenceTests()
{
    surfacefence::tableRules();
    surfacefence::concurrentReads();
    CHECK(!surfacefence::wireThrough());
    std::puts("PASS: surface fence table: exclusion of another client's writes, unmanifested/incomplete/no-manifest raise, unmatched page = "
              "the ring's newest, set eviction high-water, recovery epoch, wrap, write cap, 3 lock-free readers against a churning writer; "
              "write accesses (BO base and first page) and empty manifests recorded through the real client, a refused manifest records nothing");
    return 0;
}
#endif
