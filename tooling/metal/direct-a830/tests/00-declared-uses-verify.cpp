/* SPDX-License-Identifier: MIT */
// Independent VERIFY test for dm-08-compute-table, written from brief 08 and DESIGN
// section 12 before reading the implementation tests. It pins the bridge contract:
// every Dispatch carries a native vector of declared memory uses (stable backing
// root, half-open byte interval, read/write usage bits and a stage mask), the vector
// is per-dispatch, zero-initialised, deep-copied with its Batch, and a potential
// writer carries both usage bits on the compute stage.

#include "piano_a830_direct.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

using namespace piano::a830;

namespace {

void test_defaults()
{
    Engine::Batch::Dispatch dispatch;
    assert(dispatch.declared_uses.empty());
    const DeclaredMemoryUse use;
    assert(use.root == 0 && use.begin == 0 && use.end == 0 && use.usage == 0 && use.stages == 0);
    static_assert(sizeof(DeclaredMemoryUse) == 32,
                  "bridge layout: root, begin, end as u64 plus usage and stages as u32");
    static_assert(alignof(DeclaredMemoryUse) == 8, "the export mirror is copied by value");
    static_assert(std::is_trivially_copyable<DeclaredMemoryUse>::value,
                  "the snapshot crosses the bridge as a POD value");
}

void test_exact_fields()
{
    Engine::Batch::Dispatch dispatch;
    // A potential write: both usage bits on the compute stage (bit 0 of the mask).
    dispatch.declared_uses.push_back({UINT64_C(0xffff000000000000), 0x1000, 0x2000, 3, 1});
    const auto& use = dispatch.declared_uses.back();
    assert(use.root == UINT64_C(0xffff000000000000));
    assert(use.begin == 0x1000 && use.end == 0x2000);
    assert((use.usage & 1u) && (use.usage & 2u));
    assert(use.stages == 1u);
    // A half-open interval may be empty while the root keeps its identity.
    dispatch.declared_uses.push_back({UINT64_C(0xdeadbeefcafe), 7, 7, 1, 1});
    assert(dispatch.declared_uses.size() == 2);
    // The root is the full 64-bit allocation identity.
    dispatch.declared_uses.push_back({UINT64_MAX, 0, 0, 2, 1});
    assert(dispatch.declared_uses.back().root == UINT64_MAX);
}

void test_per_dispatch_and_batch_copy()
{
    Engine::Batch batch;
    batch.dispatches.resize(2);
    batch.dispatches[0].declared_uses.push_back({1, 0, 64, 3, 1});
    batch.dispatches[1].declared_uses.push_back({2, 64, 128, 1, 1});
    Engine::Batch copy = batch;
    copy.dispatches[0].declared_uses.push_back({3, 0, 8, 2, 1});
    copy.dispatches[1].declared_uses.clear();
    assert(batch.dispatches[0].declared_uses.size() == 1);
    assert(batch.dispatches[1].declared_uses.size() == 1 && batch.dispatches[1].declared_uses[0].begin == 64);
    assert(copy.dispatches[0].declared_uses.size() == 2);
    assert(copy.dispatches[1].declared_uses.empty());
    // Separate vectors: one dispatch's declaration never leaks into another.
    assert(batch.dispatches[0].declared_uses[0].root != batch.dispatches[1].declared_uses[0].root);
    // A dispatch without a declaration is not coerced into a writer.
    Engine::Batch::Dispatch plain;
    assert(plain.declared_uses.empty());
}

} // namespace

int main()
{
    test_defaults();
    test_exact_fields();
    test_per_dispatch_and_batch_copy();
    std::puts("dm-08 declared-use bridge: defaults, exact fields, per-dispatch batch copy");
    return 0;
}
