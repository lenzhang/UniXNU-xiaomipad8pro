/* SPDX-License-Identifier: MIT */
#pragma once

#include "Artifact.hpp"
#include "DirectShaderCache.hpp"

namespace piano::a830::artifact {

// Translation and pipeline queries have separate key namespaces. Their
// payloads use the same checksummed container as native binaries.
inline bool store_payload(DirectShaderCache& cache, const DirectShaderKey& key, std::span<std::byte> bytes)
{
    piano_direct_shader envelope{};
    envelope.binary = bytes.data();
    envelope.binary_bytes = uint32_t(bytes.size());
    envelope.local[0] = envelope.local[1] = envelope.local[2] = 1;
    envelope.subgroup_size = 64;
    envelope.region_offset = UINT32_MAX;
    return cache.store(key, envelope);
}

// The AIR result must survive specialization after a disk hit. Serialize the
// pointed-to arrays, never pointers, host structure padding or BO addresses.
inline void store_translation(DirectShaderCache& cache, const DirectShaderKey& key,
                              std::span<const uint32_t> spirv, const char* entry,
                              const piano_direct_air_abi& abi)
{
    std::vector<std::byte> bytes;
    append(bytes, spirv);
    append(bytes, std::span(entry, std::strlen(entry) + 1));
    const std::array fields{abi.bindings, abi.writes, abi.root_offset, abi.region_offset,
                            abi.threadgroup_mask, abi.static_threadgroup_bytes, abi.blob_binding};
    append(bytes, std::span<const uint32_t>(fields));
    append(bytes, std::span<const uint32_t>(abi.storage_bindings));
    append(bytes, std::span(abi.specs, abi.spec_count));
    append(bytes, std::span(abi.descriptors, abi.descriptor_count));
    append(bytes, std::span(abi.push_words, abi.push_word_count));
    append(bytes, std::span(abi.rt_slots, abi.rt_count));
    append(bytes, std::span(abi.blob, abi.blob_bytes));
    store_payload(cache, key, bytes);
}

inline bool restore_translation(const DirectCachedShader& record,
                                piano_direct_air_consumer consume, void* context)
{
    Reader reader(record.binary());
    auto words = reader.read<uint32_t>();
    auto entry = reader.read<char>();
    auto fields = reader.read<uint32_t>();
    auto bindings = reader.read<uint32_t>();
    auto specs = reader.read<piano_direct_spec>();
    auto descriptors = reader.read<piano_direct_descriptor>();
    auto push = reader.read<piano_direct_push_word>();
    auto slots = reader.read<piano_direct_rt_slot>();
    auto blob = reader.read<uint8_t>();
    if (words.empty() || entry.empty() || entry.back() || fields.size() != 7 ||
        bindings.size() != PIANO_DIRECT_BINDINGS || !reader.empty())
        return false;
    piano_direct_air_abi abi{fields[0], fields[1], fields[2], fields[3], fields[4], fields[5], fields[6],
                             blob.data(), blob.size(), specs.data(), specs.size(),
                             descriptors.data(), descriptors.size(), push.data(), push.size(),
                             slots.data(), slots.size(), {}};
    std::copy(bindings.begin(), bindings.end(), abi.storage_bindings);
    return consume(context, words.data(), words.size(), entry.data(), &abi) == 0;
}

} // namespace piano::a830::artifact
