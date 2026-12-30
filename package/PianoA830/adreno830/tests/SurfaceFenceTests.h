/* SPDX-License-Identifier: MIT */
/* Per-surface GPU fence (NativeAdrenoSurfaceFence.h): the table's rules, then the same rules through the real user client's
 * SubmitJob with and without a manifest over test_userclient's SMMU and CP fixture. Run by `test_userclient --surface-fence`. */
#ifndef PIANO_A830_SURFACE_FENCE_TESTS_H
#define PIANO_A830_SURFACE_FENCE_TESTS_H
#include "NativeAdrenoSurfaceFence.h"
#include <atomic>
#include <thread>

namespace surfacefence {

using Table = NativeAdrenoSurfaceFenceTable;
using Reply = NativeAdrenoSurfaceFenceReply;

static Reply ask(const Table &t, uint64_t pa, uint64_t global)
{
    Reply r{};
    r.global = global;
    t.query(pa, global, &r);
    return r;
}
static void put(Table &t, uint64_t pa, uint64_t fence, bool complete = true)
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
    static_assert(NativeAdrenoSurfaceFenceSets == 256 && NativeAdrenoSurfaceFenceWays == 8 && NativeAdrenoSurfaceFenceRings == 1);
    const uint64_t S = 0x40000000, X = 0x50000000;
    CHECK(Table::setFor(S) < NativeAdrenoSurfaceFenceSets && Table::setFor(X) < NativeAdrenoSurfaceFenceSets);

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
        /* A writer may publish after the query sampled the issued sequence. */
        r = ask(*t, S, 12);
        CHECK(r.matched && r.target == 13);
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
        constexpr uint32_t W = NativeAdrenoSurfaceFenceWays;
        const auto pages = sameSet(S, W + 3);
        const uint64_t newest = 10 * (W + 1), global = newest + 100;
        for (uint32_t i = 0; i < W; ++i) put(*t, pages[i], 10 * (i + 1));
        CHECK(!t->stats.evictions);
        for (uint32_t i = 0; i < W; ++i) CHECK(ask(*t, pages[i], global).target == 10 * (i + 1));
        put(*t, pages[W], newest);   /* evicts pages[0] (fence 10), the least recently written */
        CHECK(t->stats.evictions == 1);
        CHECK(!ask(*t, pages[0], global).matched);
        CHECK(ask(*t, pages[1], global).target == 20 && ask(*t, pages[W], global).target == newest);
        put(*t, pages[0], 5);   /* back with an older fence than it was evicted with */
        CHECK(ask(*t, pages[0], global).target >= 10);
        /* A page that never had a slot inherits the set's high-water too (pages[1] fence 20 was evicted by pages[0]'s return). */
        put(*t, pages[W + 1], 3);
        CHECK(ask(*t, pages[W + 1], global).target >= 20);
        /* Fences are issued in order, so a real record is never raised by what the set lost: an eviction costs a miss, not a wait
         * for a stranger's fence. */
        put(*t, pages[W + 2], newest + 10);
        CHECK(ask(*t, pages[W + 2], global).target == newest + 10);
        /* The newest write of a still-resident page is unaffected by evictions elsewhere. */
        CHECK(ask(*t, pages[W], global).target == newest);
        /* Pages of other sets are not touched. */
        put(*t, X, 77);
        CHECK(Table::setFor(X) == Table::setFor(pages[0]) || ask(*t, X, global).target == 77);
        delete t;
    }
    {   /* A scanout page outlives a busy background: six records of 128 other pages, as many as the old 256 slots held three times. */
        auto *t = new Table{};
        put(*t, S, 1);
        uint64_t fence = 1, next = 0x80000000;
        for (unsigned job = 0; job < 6; ++job) {
            std::vector<uint64_t> pas(NativeAdrenoSurfaceFenceMaxWrites);
            for (auto &pa : pas) {pa = next; next += 4096;}
            t->record(pas.data(), uint32_t(pas.size()), true, ++fence);
        }
        const Reply r = ask(*t, S, fence);
        CHECK(r.matched && r.target == 1 && !t->stats.evictions);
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
    {   /* Wrap: fence 0 is skipped, and the issued sequence carries the high word. */
        auto *t = new Table{};
        put(*t, S, UINT32_MAX - 1);
        CHECK(ask(*t, S, UINT32_MAX).target == UINT32_MAX - 1);
        put(*t, S, UINT32_MAX);
        put(*t, S, 0x100000001ull);   /* after the wrap */
        CHECK(ask(*t, S, 0x100000002ull).target == 0x100000001ull);
        put(*t, S, UINT32_MAX);   /* an old fence never lowers it */
        CHECK(ask(*t, S, 0x100000002ull).target == 0x100000001ull);
        t->record(nullptr, 0, false, UINT32_MAX - 3);   /* old unmanifested */
        t->record(nullptr, 0, false, 0x100000002ull);
        CHECK(t->unmanifestedHigh() == 0x100000002ull && ask(*t, S, 0x100000002ull).target == 0x100000002ull);
        CHECK(NativeAdrenoSurfaceFenceMax(0, 5) == 5 && NativeAdrenoSurfaceFenceMax(5, 0) == 5);
        delete t;
    }
}

/* One writer churns a set (the surface's page among pages that evict each other), readers must never see a fence for the
 * surface's page that is lower than a previous answer, nor one the writer never recorded for any page of that set. */
static void concurrentReads()
{
    auto *t = new Table{};
    const auto pages = sameSet(0x40000000, 2 * NativeAdrenoSurfaceFenceWays + 1);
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
    static_assert(NativeAdrenoMethodSubmitJob == 23);
    Path p;
    CHECK(!exposed(p));
    CHECK(!p.client.setScope(NativeAdrenoAbiMaxQueues, Base, ArenaBytes / 2));
    const NativeAdrenoAbiDeviceInfo device{0x43050a01, 2u << 20, 0x100000, 0x200000, Base, ArenaBytes, 15, 3, 1, 6, 1, 0};
    CHECK(!p.client.attachDeviceInfo(&device));
    p.execbuf.enableSurfaceGeneration();
    /* Several jobs in flight at once (machdep.piano_gpu_ext_inflight), as WindowServer's and an app's jobs are. */
    __atomic_store_n(&adreno830_ext_inflight, 6u, __ATOMIC_RELAXED);
    /* As before the publish: a query without a table answers today's rule. */
    CHECK(!native_adreno_surface_fence_table);
    Reply none{};
    NativeAdrenoSurfaceFenceQuery(nullptr, 0x40000000, 12, &none);
    CHECK(!none.matched && !none.unmanifested && !none.writer && none.target == 12);
    static Table fences;
    native_adreno_surface_fence_table = &fences;
    Table &table = fences;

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
        const NativeAdrenoFenceLine &line;
        const Table &table;
        uint32_t before = 0;
        unsigned observed = 0;
    } publication{p.execbuf.line(),table};
    const NativeAdrenoSubmitLocks locks{&publication,
        [](void *cookie,NativeAdrenoSubmitLock which) {
            auto &s = *static_cast<Publication *>(cookie);
            if(which==NativeAdrenoSubmitLockRing)s.before=s.line.lastSubmitted();
        },
        [](void *cookie,NativeAdrenoSubmitLock which) {
            auto &s = *static_cast<Publication *>(cookie);
            if(which==NativeAdrenoSubmitLockRing && s.before!=s.line.lastSubmitted()) {
                CHECK(s.table.lastSubmitted()==s.line.lastSubmitted());
                ++s.observed;
            }
        }};
    CHECK(!p.execbuf.attachLocks(&locks));

    struct Access {uint64_t handle; uint32_t offset_pages, pages_and_flags;};
    auto submitManifest = [&](uint32_t flags, std::initializer_list<Access> accesses, uint64_t wait = 0) {
        NativeAdrenoSubmitCommands manifest{};
        manifest.buffer_count = 1;
        manifest.wait_fence = wait;
        manifest.buffers[0] = {ib, Base, 4};
        manifest.manifest_flags = flags;
        for (const auto &access : accesses)
            manifest.accesses[manifest.access_count++] = {access.handle, access.offset_pages, access.pages_and_flags, 0};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(!jobCall(p.client, p.execbuf, jobRecord(manifest), &reply, sizeof(reply)));
        return uint32_t(reply.fence);
    };
    const uint32_t full = NativeAdrenoManifestFlagHasManifest | NativeAdrenoManifestFlagComplete;
    const auto retire = [&](uint32_t fence) {
        const NativeAdrenoAbiWaitFence wait{fence, 0};
        complete(fence);
        CHECK(!abiCall(p.client, 6, &wait, sizeof(wait)));
    };
    const auto retired = [&] {return p.execbuf.line().lowWater();};

    /* 1. A background client's manifested write to its own BO: the surface is unknown, the answer is today's rule. */
    const uint32_t f1 = submitManifest(full, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}});
    CHECK(f1 && table.lastSubmitted() == f1 && table.unmanifestedHigh() == 0);
    CHECK(pagesWithFence(table, f1).size() == 1);
    Reply r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(!r.matched && r.target == f1);

    /* 2. The surface's own write, then more background work behind it: the surface's target stays at its own fence. */
    const uint32_t f2 = submitManifest(full, {{imported.handle, 0, 2 | NativeAdrenoAccessFlagWrite},
                                              {background, 0, 1 | NativeAdrenoAccessFlagRead}}, f1);
    const uint32_t f3 = submitManifest(full, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}}, f2);
    CHECK(f2 == f1 + 1 && f3 == f2 + 1 && p.execbuf.lastSubmitted() == f3);
    r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(r.matched && !r.unmanifested && r.target == f2 && r.global == f3);
    /* The surface's page 0 is the BO base. A write that starts at page 1 keys that page as well. */
    CHECK(!ask(table, surfacePage1, f3).matched);
    /* With the CP past f2 only, the surface is retired while the newest job (the background's f3) is not: the flip proceeds. */
    complete(f2);
    CHECK(int32_t(retired() - r.target) >= 0 && int32_t(retired() - r.global) < 0);

    /* 3. A write at offset page 1 keys both the BO base and that page. */
    const uint32_t f4 = submitManifest(full, {{imported.handle, 1, 1 | NativeAdrenoAccessFlagWrite}});
    r = ask(table, surfacePage1, p.execbuf.lastSubmitted());
    CHECK(r.matched && r.target == f4);
    r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(r.matched && r.target == f4);   /* the BO's identity moves with its newest write */

    /* 4. A complete manifest with only reads writes nothing: nothing recorded as unmanifested, nothing keyed. */
    const uint32_t f5 = submitManifest(full, {{imported.handle, 0, 2 | NativeAdrenoAccessFlagRead}});
    CHECK(table.unmanifestedHigh() == 0 && table.lastSubmitted() == f5);
    r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(r.matched && r.target == f4);

    /* 5. A manifest without the Complete flag, and a submit with no manifest: unmanifested, every matched target is raised. */
    const uint32_t f6 = submitManifest(NativeAdrenoManifestFlagHasManifest, {{background, 0, 1 | NativeAdrenoAccessFlagWrite}});
    CHECK(table.unmanifestedHigh() == f6);
    r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(r.matched && r.unmanifested && r.target == f6);
    NativeAdrenoSubmitCommands plain{};
    plain.buffer_count = 1;
    plain.buffers[0] = {ib, Base, 4};
    NativeAdrenoAbiSubmitReply plainReply{};
    CHECK(!jobCall(p.client, p.execbuf, jobRecord(plain), &plainReply, sizeof(plainReply)));
    const uint32_t f7 = uint32_t(plainReply.fence);
    CHECK(f7 == f6 + 1 && table.unmanifestedHigh() == f7);
    r = ask(table, surfacePage0, p.execbuf.lastSubmitted());
    CHECK(r.matched && r.unmanifested && r.target >= f7 && r.target == f7);
    CHECK(!ask(table, 0x7ff000, p.execbuf.lastSubmitted()).matched);

    /* 6. An access the table cannot resolve to a page (no handle) is refused by the manifest check, so nothing is recorded. */
    {
        const uint64_t before = table.stats.records;
        NativeAdrenoSubmitCommands manifest{};
        manifest.buffer_count = 1;
        manifest.buffers[0] = {ib, Base, 4};
        manifest.manifest_flags = full;
        manifest.access_count = 1;
        manifest.accesses[0] = {0x7777, 0, 1 | NativeAdrenoAccessFlagWrite, 0};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(jobCall(p.client, p.execbuf, jobRecord(manifest), &reply, sizeof(reply)) == kIOReturnBadArgument);
        CHECK(table.stats.records == before && p.execbuf.lastSubmitted() == f7);
    }

    /* 7. A device recovery epoch raises the unmanifested high-water to everything issued. */
    table.recordRecovery(1, p.execbuf.lastSubmitted());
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
