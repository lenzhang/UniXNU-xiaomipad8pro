/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Shipped Direct defaults: what a plain launch gets with no environment and
 * no boot arg. Every value below is the measured profile the benchmark runner
 * used to inject per process (every lane GB Metal compute score ran with it).
 * Each PIANO_* variable and boot arg stays as an override; there is no
 * master switch for this table. To change a default, change one line here.
 *
 * Row 1 (Direct compute) lives in NativeAdrenoDirectShared.h as
 * PIANO_DIRECT_DEFAULT_COMPUTE because that header is copied alone into the
 * Mesa and stage trees: ON for every process except WindowServer
 * (PIANO_METAL_DIRECT_COMPUTE=0 or boot arg =0 turns it off, =1 turns it on
 * also for WindowServer).
 *
 * Rows 2 and 3 (12-15, owner: Direct-first) also live in
 * NativeAdrenoDirectShared.h (PIANO_DIRECT_DEFAULT_RENDER/_RT) and ship ON for
 * every process except WindowServer, which keeps the Vulkan path of the
 * hybrid bundle until Direct render covers the compositor: row 2 is the
 * Direct device itself (PIANO_METAL_DIRECT_RENDER; an unsupported encoder
 * operation is a Metal command-buffer error, tooling/metal/c179/README.md),
 * row 3 is RT ray queries (PIANO_METAL_DIRECT_RT, still gated by the device's
 * ray-tracing fuse). Measured: GB7.1 Metal 9249 on the Direct device vs 4712
 * for a plain launch on the hybrid Vulkan device. Same override order as
 * row 1: environment, then the last boot-arg token, then this default;
 * PIANO_METAL_DIRECT=0 turns everything off, =1 also selects the Direct device.
 * The pure bundle (-DPIANO_NO_VULKAN_ICD) opens the Direct device in every
 * process, WindowServer included; there rows 2/3 only decide RT.
 */

/* Row 4. UCHE barrier mode in engine.cpp: 1 = turnip, 0 = full. Measured
 * lane profile used turnip. A clean pad A/B full vs turnip is queued: if
 * turnip loses, flip this one constant. PIANO_DIRECT_UCHE_BARRIER=full|turnip. */
#define PIANO_DIRECT_DEFAULT_UCHE_TURNIP 1

/* Row 5. Pipelined dispatches (engine.cpp). Measured profile: on.
 * PIANO_DIRECT_PIPELINE_DISPATCHES=0|1; PIANO_DIRECT_ISOLATE_KERNELS forces off. */
#define PIANO_DIRECT_DEFAULT_PIPELINE_DISPATCHES 1

/* Row 6. Pipelined passes (DirectCommands.inc). Measured profile: on. Still
 * needs pipelined dispatches and merged passes. PIANO_DIRECT_PIPELINE_PASSES=0|1. */
#define PIANO_DIRECT_DEFAULT_PIPELINE_PASSES 1

/* Row 7. Compute window depth. Measured profile: 4 (was 2).
 * PIANO_DIRECT_COMPUTE_DEPTH=1..6; kernel isolation forces 1. */
#define PIANO_DIRECT_DEFAULT_COMPUTE_DEPTH 4

/* Row 8. Dispatches per chunk. Measured profile: 64 (was 16).
 * PIANO_DIRECT_MAX_DISPATCHES=1..256. */
#define PIANO_DIRECT_DEFAULT_MAX_DISPATCHES 64

/* Row 9. Dispatches per single-encoder chunk when neither
 * PIANO_DIRECT_MAX_ENCODER_DISPATCHES nor PIANO_DIRECT_MAX_DISPATCHES is set.
 * Measured profile: 64 (was the 320 capacity). Capacity stays 320
 * (piano_a830_direct.hpp encoder_dispatch_limit); this is only the default. */
#define PIANO_DIRECT_DEFAULT_MAX_ENCODER_DISPATCHES 64

/* Row 10 is unchanged and not listed: pass merging (on), coalesce (off), grid
 * partition (off), PIANO_DIRECT_PACK_TILE_PAYLOAD (off), shader cache (on),
 * PIANO_METAL_DIRECT_STATS (diagnostic), TU_DARWIN_VIRTGPU (board probe).
 * PIANO_IOKIT_COHERENCY has no reader in the tree. */

#ifdef __cplusplus
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstring>

namespace piano::a830::direct_defaults {

inline constexpr bool uche_turnip = PIANO_DIRECT_DEFAULT_UCHE_TURNIP != 0;
inline constexpr bool pipeline_dispatches = PIANO_DIRECT_DEFAULT_PIPELINE_DISPATCHES != 0;
inline constexpr bool pipeline_passes = PIANO_DIRECT_DEFAULT_PIPELINE_PASSES != 0;
inline constexpr unsigned compute_depth = PIANO_DIRECT_DEFAULT_COMPUTE_DEPTH;
inline constexpr unsigned max_dispatches = PIANO_DIRECT_DEFAULT_MAX_DISPATCHES;
inline constexpr unsigned max_encoder_dispatches = PIANO_DIRECT_DEFAULT_MAX_ENCODER_DISPATCHES;
inline constexpr unsigned max_compute_depth = 6;
inline constexpr unsigned max_dispatches_limit = 256;
inline constexpr unsigned encoder_capacity = 320;

// Pure resolvers: each takes the raw environment strings (null = unset), so
// the readers cache the result once and the tests exercise every case.

// "1" on, "0" off, anything else (unset, empty, typo) the shipped default.
inline bool resolve_flag(const char* value, bool shipped)
{
    if (value && std::strcmp(value, "1") == 0)
        return true;
    if (value && std::strcmp(value, "0") == 0)
        return false;
    return shipped;
}

inline bool resolve_uche_turnip(const char* value)
{
    if (value && std::strcmp(value, "turnip") == 0)
        return true;
    if (value && std::strcmp(value, "full") == 0)
        return false;
    return uche_turnip;
}

inline bool resolve_pipeline_dispatches(const char* value, const char* isolation)
{
    return resolve_flag(value, pipeline_dispatches) && (!isolation || !*isolation);
}

inline bool resolve_pipeline_passes(const char* passes, const char* launches, bool merged)
{
    return resolve_flag(passes, pipeline_passes) && resolve_flag(launches, pipeline_dispatches) && merged;
}

// Unset: shipped depth. Set but not a whole number: 1. Otherwise clamp to 1..max.
inline unsigned resolve_compute_depth(const char* value)
{
    if (!value)
        return compute_depth;
    unsigned parsed = 0;
    const char* end = value + std::strlen(value);
    const auto result = std::from_chars(value, end, parsed);
    return result.ec == std::errc{} && result.ptr == end ? std::clamp(parsed, 1u, max_compute_depth) : 1u;
}

// 1..256 overrides; unset or invalid keeps the shipped value.
inline size_t resolve_max_dispatches(const char* value)
{
    if (value) {
        unsigned parsed = 0;
        const char* end = value + std::strlen(value);
        const auto result = std::from_chars(value, end, parsed);
        if (result.ec == std::errc{} && result.ptr == end && parsed >= 1 && parsed <= max_dispatches_limit)
            return parsed;
    }
    return max_dispatches;
}

// MAX_ENCODER_DISPATCHES 1..320 overrides; invalid falls back to the ordinary
// limit. Unset: an explicit MAX_DISPATCHES keeps controlling every batch,
// otherwise the shipped encoder default applies.
inline size_t resolve_encoder_dispatches(const char* encoder, bool max_dispatches_set, size_t ordinary)
{
    if (!encoder)
        return max_dispatches_set ? ordinary : max_encoder_dispatches;
    unsigned parsed = 0;
    const char* end = encoder + std::strlen(encoder);
    const auto result = std::from_chars(encoder, end, parsed);
    return result.ec == std::errc{} && result.ptr == end && parsed && parsed <= encoder_capacity ? parsed : ordinary;
}

} // namespace piano::a830::direct_defaults
#endif
