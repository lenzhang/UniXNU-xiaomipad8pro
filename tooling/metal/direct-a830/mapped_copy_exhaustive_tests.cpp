/* SPDX-License-Identifier: MIT */
// Every alignment offset (0..15) and every length (0..256) through the Device-mapping-safe copies, with
// GuardedDeviceMemory: an unaligned access faults on the Device mapping (SIGBUS) and an over-wide access past the
// end faults on the guard page. Sentinels check that no byte outside the requested range is written. Under ASan the
// bytes around each source and destination are poisoned, so a read or write outside the range is reported. Also a
// throughput floor: the safe copies at 1 MiB may not fall below a stated fraction of libc memcpy / memset.
#include "MappedCopy.hpp"
#include "device_memory_fixture.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <sanitizer/asan_interface.h>

using namespace piano::a830;

static void require(bool condition, const char* what, size_t a = 0, size_t b = 0)
{
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s (offset %zu, length %zu)\n", what, a, b);
    std::exit(1);
}

static std::byte pattern(size_t i) { return std::byte((i * 131 + (i >> 8) + 7) & 0xff); }

static void put_bytes(std::byte* to, size_t count, std::byte value)
{
    for (size_t i = 0; i < count; ++i)
        reinterpret_cast<volatile uint8_t*>(to)[i] = uint8_t(value);
}

static void put_pattern(std::byte* to, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        reinterpret_cast<volatile uint8_t*>(to)[i] = uint8_t(pattern(i));
}

static void check_pattern(const std::byte* from, size_t count, const char* what, size_t offset, size_t length)
{
    for (size_t i = 0; i < count; ++i)
        require(std::byte(reinterpret_cast<const volatile uint8_t*>(from)[i]) == pattern(i), what, offset, length);
}

static void check_value(const std::byte* from, size_t count, std::byte value, const char* what,
                        size_t offset, size_t length)
{
    for (size_t i = 0; i < count; ++i)
        require(std::byte(reinterpret_cast<const volatile uint8_t*>(from)[i]) == value, what, offset, length);
}

// Every (alignment offset on each side, length 0..256): unaligned Device accesses are caught by the mapping itself
// (any misaligned load or store faults), writes outside the range by sentinels on both sides.
static void alignment_and_length()
{
    constexpr size_t max_length = 256, offsets = 16, margin = 16;
    GuardedDeviceMemory first(1), second(1);
    std::vector<std::byte> ordinary_destination(2 * margin + offsets + max_length);
    std::vector<std::byte> ordinary_source(2 * margin + offsets + max_length);
    auto* mapped_source = first.begin() + margin;
    auto* mapped_destination = second.begin() + margin;
    auto* plain_destination = ordinary_destination.data() + margin;
    auto* plain_source = ordinary_source.data() + margin;
    size_t cases = 0;
    for (size_t length = 0; length <= max_length; ++length) {
        for (size_t from = 0; from < offsets; ++from) {
            put_pattern(mapped_source + from, length);
            put_pattern(plain_source + from, length);
            for (size_t to = 0; to < offsets; ++to) {
                // Both sides Device memory, and both sides ordinary.
                put_bytes(mapped_destination + to - margin, margin + length + margin, std::byte{0xee});
                copy_mapped(mapped_destination + to, mapped_source + from, length);
                check_value(mapped_destination + to - margin, margin, std::byte{0xee}, "copy_mapped before", to, length);
                check_pattern(mapped_destination + to, length, "copy_mapped", to, length);
                check_value(mapped_destination + to + length, margin, std::byte{0xee}, "copy_mapped after", to, length);

                put_bytes(plain_destination + to - margin, margin + length + margin, std::byte{0xdd});
                copy_mapped(plain_destination + to, mapped_source + from, length);
                check_value(plain_destination + to - margin, margin, std::byte{0xdd}, "copy_mapped/ord before", to, length);
                check_pattern(plain_destination + to, length, "copy_mapped/ordinary", to, length);
                check_value(plain_destination + to + length, margin, std::byte{0xdd}, "copy_mapped/ord after", to, length);

                // Mapped source, ordinary destination.
                put_bytes(plain_destination + to - margin, margin + length + margin, std::byte{0xcc});
                copy_from_mapped(plain_destination + to, mapped_source + from, length);
                check_value(plain_destination + to - margin, margin, std::byte{0xcc}, "from_mapped before", to, length);
                check_pattern(plain_destination + to, length, "from_mapped", to, length);
                check_value(plain_destination + to + length, margin, std::byte{0xcc}, "from_mapped after", to, length);

                // Ordinary source, mapped destination.
                put_bytes(mapped_destination + to - margin, margin + length + margin, std::byte{0xbb});
                copy_to_mapped(mapped_destination + to, plain_source + from, length);
                check_value(mapped_destination + to - margin, margin, std::byte{0xbb}, "to_mapped before", to, length);
                check_pattern(mapped_destination + to, length, "to_mapped", to, length);
                check_value(mapped_destination + to + length, margin, std::byte{0xbb}, "to_mapped after", to, length);

                // Both ordinary: copy_ordinary is libc memcpy.
                put_bytes(plain_destination + to - margin, margin + length + margin, std::byte{0xaa});
                copy_ordinary(plain_destination + to, plain_source + from, length);
                check_value(plain_destination + to - margin, margin, std::byte{0xaa}, "ordinary before", to, length);
                check_pattern(plain_destination + to, length, "copy_ordinary", to, length);
                check_value(plain_destination + to + length, margin, std::byte{0xaa}, "ordinary after", to, length);

                // fill_mapped into Device memory and into ordinary memory.
                const uint32_t word = 0x44332211u;
                put_bytes(mapped_destination + to - margin, margin + length + margin, std::byte{0x99});
                fill_mapped(mapped_destination + to, word, length);
                check_value(mapped_destination + to - margin, margin, std::byte{0x99}, "fill_mapped before", to, length);
                for (size_t i = 0; i < length; ++i)
                    require(std::byte(reinterpret_cast<const volatile uint8_t*>(mapped_destination + to)[i]) ==
                                std::byte(word >> (8 * (i % 4))), "fill_mapped", to, length);
                check_value(mapped_destination + to + length, margin, std::byte{0x99}, "fill_mapped after", to, length);

                put_bytes(plain_destination + to - margin, margin + length + margin, std::byte{0x88});
                fill_mapped(plain_destination + to, word, length);
                check_value(plain_destination + to - margin, margin, std::byte{0x88}, "fill ordinary before", to, length);
                for (size_t i = 0; i < length; ++i)
                    require(plain_destination[to + i] == std::byte(word >> (8 * (i % 4))), "fill ordinary", to, length);
                check_value(plain_destination + to + length, margin, std::byte{0x88}, "fill ordinary after", to, length);
                ++cases;
            }
            check_pattern(mapped_source + from, length, "source unchanged", from, length);
        }
    }
    std::printf("mapped copy exhaustive: %zu offset/length pairs (lengths 0..%zu, offsets 0..%zu)\n",
                cases, max_length, offsets - 1);
}

// Every length 0..256 ending at the guard page, with all 16 relative offsets and both directions: an over-wide read
// past the source end or write past the destination end faults; sentinels check the bytes next to the range.
static void guard_page_end()
{
    constexpr size_t max_length = 256, tail = max_length + 32;
    GuardedDeviceMemory source(1), destination(1);
    std::vector<std::byte> content(2 * max_length + 64);
    for (size_t i = 0; i < content.size(); ++i) content[i] = pattern(i);
    auto* src = content.data() + max_length + 16;
    std::vector<std::byte> plain(2 * max_length + 64);
    auto* out = plain.data() + max_length + 16;
    auto* page_tail = destination.end() - tail;
    for (size_t length = 0; length <= max_length; ++length) {
        for (size_t shift = 0; shift < 16; ++shift) {
            const std::byte* wanted = src + shift;
            // Mapped source ends at the guard page; ordinary destination starts at offset shift.
            auto* last = source.put_last(std::span<const std::byte>(wanted, length), 0);
            std::fill(plain.begin(), plain.end(), std::byte{0xdd});
            copy_from_mapped(out + shift, last, length);
            require(std::equal(out + shift, out + shift + length, wanted),
                    "guard source from_mapped", shift, length);
            require((out + shift)[-1] == std::byte{0xdd} && out[shift + length] == std::byte{0xdd},
                    "guard source from_mapped sentinel", shift, length);

            // Ordinary source (offset shift); mapped destination ends at the guard page.
            put_bytes(page_tail, tail, std::byte{0xee});
            copy_to_mapped(destination.end() - length, wanted, length);
            auto* got = destination.end() - length;
            for (size_t i = 0; i < length; ++i)
                require(std::byte(reinterpret_cast<const volatile uint8_t*>(got)[i]) == wanted[i],
                        "guard destination to_mapped", shift, length);
            require(length == 0 || reinterpret_cast<const volatile uint8_t*>(got)[-1] == 0xee,
                    "guard destination to_mapped sentinel", shift, length);

            // Both sides Device memory: both end at the guard page; both mapped copy of the same source.
            put_bytes(page_tail, tail, std::byte{0xcc});
            copy_mapped(destination.end() - length, last, length);
            got = destination.end() - length;
            for (size_t i = 0; i < length; ++i)
                require(std::byte(reinterpret_cast<const volatile uint8_t*>(got)[i]) == wanted[i],
                        "guard mapped both", shift, length);
            require(length == 0 || reinterpret_cast<const volatile uint8_t*>(got)[-1] == 0xcc,
                    "guard mapped both sentinel", shift, length);

            // Both mapped with `shift` bytes of slack before the destination guard and the source shifted too.
            put_bytes(page_tail, tail, std::byte{0xbb});
            auto* last_shifted = source.put_last(std::span<const std::byte>(wanted, length), shift);
            copy_mapped(destination.end() - length - shift, last_shifted, length);
            got = destination.end() - length - shift;
            for (size_t i = 0; i < length; ++i)
                require(std::byte(reinterpret_cast<const volatile uint8_t*>(got)[i]) == wanted[i],
                        "guard mapped shifted", shift, length);
            require(length == 0 || reinterpret_cast<const volatile uint8_t*>(got)[-1] == 0xbb,
                    "guard mapped shifted sentinel", shift, length);

            // fill_mapped at the guard page.
            put_bytes(page_tail, tail, std::byte{0x99});
            fill_mapped(destination.end() - length, 0x44332211u, length);
            got = destination.end() - length;
            for (size_t i = 0; i < length; ++i)
                require(std::byte(reinterpret_cast<const volatile uint8_t*>(got)[i]) ==
                            std::byte(0x44332211u >> (8 * (i % 4))), "guard fill", shift, length);
            require(length == 0 || reinterpret_cast<const volatile uint8_t*>(got)[-1] == 0x99,
                    "guard fill sentinel", shift, length);
        }
    }
    std::printf("mapped copy guard pages: lengths 0..%zu x 16 relative offsets\n", max_length);
}

// Every source offset 0..15 into a 16-byte aligned buffer, length 0..96 and destination phase 0..15, with the bytes
// before and after each range poisoned under ASan: a load below the source (inside its own 16-byte block, which no
// guard page can catch) or past its end, or a store outside the destination, is reported. ASan tracks 8-byte
// granules and can only poison the end of one, so the bytes after a range are exact but before a range only whole
// granules are poisoned: a source at offset 8..15 of its 16-byte block has the block's first 8 bytes poisoned, at
// offset 1..7 the bytes before it share its granule and stay unpoisoned. Without ASan the same cases check contents
// and sentinels.
static void poisoned_neighbours()
{
    constexpr size_t max_length = 96, offsets = 16, span = 2 * 16 + offsets + max_length;
    alignas(16) static std::byte source_buffer[span], destination_buffer[span];
    size_t cases = 0;
    for (size_t length = 0; length <= max_length; ++length) {
        for (size_t from = 0; from < offsets; ++from) {
            std::byte* src = source_buffer + 16 + from;
            put_bytes(source_buffer, span, std::byte{0x77});
            put_pattern(src, length);
            for (size_t to = 0; to < offsets; ++to) {
                std::byte* dst = destination_buffer + 16 + to;
                for (int kind = 0; kind < 4; ++kind) {
                    put_bytes(destination_buffer, span, std::byte{0x66});
                    ASAN_POISON_MEMORY_REGION(source_buffer, size_t(src - source_buffer));
                    ASAN_POISON_MEMORY_REGION(src + length, size_t(source_buffer + span - (src + length)));
                    ASAN_POISON_MEMORY_REGION(destination_buffer, size_t(dst - destination_buffer));
                    ASAN_POISON_MEMORY_REGION(dst + length, size_t(destination_buffer + span - (dst + length)));
                    if (kind == 0) copy_mapped(dst, src, length);
                    else if (kind == 1) copy_from_mapped(dst, src, length);
                    else if (kind == 2) copy_to_mapped(dst, src, length);
                    else fill_mapped(dst, 0x44332211u, length);
                    ASAN_UNPOISON_MEMORY_REGION(source_buffer, span);
                    ASAN_UNPOISON_MEMORY_REGION(destination_buffer, span);
                    check_value(destination_buffer, size_t(dst - destination_buffer), std::byte{0x66},
                                "poisoned before", from, length);
                    if (kind < 3)
                        check_pattern(dst, length, "poisoned copy", from, length);
                    else
                        for (size_t i = 0; i < length; ++i)
                            require(dst[i] == std::byte(0x44332211u >> (8 * (i % 4))), "poisoned fill", from, length);
                    check_value(dst + length, size_t(destination_buffer + span - (dst + length)), std::byte{0x66},
                                "poisoned after", from, length);
                    ++cases;
                }
            }
            check_value(source_buffer, 16 + from, std::byte{0x77}, "poisoned source before", from, length);
            check_pattern(src, length, "poisoned source unchanged", from, length);
        }
    }
#if __has_feature(address_sanitizer)
    const char* mode = "ASan";
#else
    const char* mode = "no ASan: contents and sentinels only";
#endif
    std::printf("mapped copy poisoned neighbours (%s): %zu copies (lengths 0..%zu, source and destination offsets "
                "0..%zu)\n", mode, cases, max_length, offsets - 1);
}

// Paired best-of-count timing: each copy alternates with its libc reference so shared cache/memory contention
// (meson runs tests in parallel) hits both alike. Reports the best per-call ns of each.
template <class Copy, class Reference>
static void compare_one_mib(size_t bytes, int count, Copy copy, Reference reference, double& copy_ns, double& ref_ns)
{
    copy();
    reference();
    double best_copy = 1e30, best_ref = 1e30;
    for (int i = 0; i < count; ++i) {
        auto t0 = std::chrono::steady_clock::now();
        reference();
        __asm__ volatile("" ::: "memory");
        auto t1 = std::chrono::steady_clock::now();
        copy();
        __asm__ volatile("" ::: "memory");
        auto t2 = std::chrono::steady_clock::now();
        best_ref = std::min(best_ref, std::chrono::duration<double, std::nano>(t1 - t0).count());
        best_copy = std::min(best_copy, std::chrono::duration<double, std::nano>(t2 - t1).count());
    }
    copy_ns = best_copy;
    ref_ns = best_ref;
}

// Throughput floor at 1 MiB (ordinary buffers; the instructions are the same as on the Device path). The aligned
// copy_mapped must reach 1/2 of memcpy; the misaligned both-mapped copy, the directional copies and fill_mapped must
// reach 1/3 (of memcpy / memset).
static void throughput_floor()
{
    constexpr size_t bytes = 1u << 20;
    constexpr int count = 64;
    std::vector<std::byte> source(bytes + 64), destination(bytes + 64);
    for (size_t i = 0; i < source.size(); ++i) source[i] = std::byte(i * 17);
    std::byte* src = source.data();
    std::byte* dst = destination.data();
    volatile uint8_t sink = 0;
    double memcpy_ns = 0, aligned_ns = 0, misaligned_ns = 0, from_ns = 0, to_ns = 0, memset_ns = 0, fill_ns = 0;
    compare_one_mib(bytes, count, [&] { copy_mapped(dst, src, bytes); sink = uint8_t(dst[0]); },
                    [&] { std::memcpy(dst, src, bytes); sink = uint8_t(dst[0]); }, aligned_ns, memcpy_ns);
    compare_one_mib(bytes, count, [&] { copy_mapped(dst, src + 4, bytes); sink = uint8_t(dst[0]); },
                    [&] { std::memcpy(dst, src, bytes); sink = uint8_t(dst[0]); }, misaligned_ns, memcpy_ns);
    double from_ref = 0, to_ref = 0;
    compare_one_mib(bytes, count, [&] { copy_from_mapped(dst, src, bytes); sink = uint8_t(dst[0]); },
                    [&] { std::memcpy(dst, src, bytes); sink = uint8_t(dst[0]); }, from_ns, from_ref);
    compare_one_mib(bytes, count, [&] { copy_to_mapped(dst, src, bytes); sink = uint8_t(dst[0]); },
                    [&] { std::memcpy(dst, src, bytes); sink = uint8_t(dst[0]); }, to_ns, to_ref);
    compare_one_mib(bytes, count, [&] { fill_mapped(dst, 0x11223344u, bytes); sink = uint8_t(dst[0]); },
                    [&] { std::memset(dst, 0x5a, bytes); sink = uint8_t(dst[0]); }, fill_ns, memset_ns);
    memcpy_ns = std::min(memcpy_ns, std::min(from_ref, to_ref));
    const double memcpy_gbs = bytes / memcpy_ns, memset_gbs = bytes / memset_ns;
    std::printf("1 MiB throughput floor: memcpy %.2f GB/s (%.0f ns), copy_mapped %.2f (%.2fx), misaligned %.2f (%.2fx), "
                "from_mapped %.2f (%.2fx), to_mapped %.2f (%.2fx), memset %.2f, fill_mapped %.2f (%.2fx)\n",
                memcpy_gbs, memcpy_ns, bytes / aligned_ns, memcpy_ns / aligned_ns, bytes / misaligned_ns,
                memcpy_ns / misaligned_ns, bytes / from_ns, memcpy_ns / from_ns, bytes / to_ns, memcpy_ns / to_ns,
                memset_gbs, bytes / fill_ns, memset_ns / fill_ns);
#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer) && !__has_feature(undefined_behavior_sanitizer)
    // Release build: no sanitizer prices the volatile accesses differently from the ordinary side.
    require(aligned_ns <= memcpy_ns * 2.0, "copy_mapped 1 MiB below 1/2 of memcpy");
    require(misaligned_ns <= memcpy_ns * 3.0, "misaligned copy_mapped 1 MiB below 1/3 of memcpy");
    require(from_ns <= memcpy_ns * 3.0, "copy_from_mapped 1 MiB below 1/3 of memcpy");
    require(to_ns <= memcpy_ns * 3.0, "copy_to_mapped 1 MiB below 1/3 of memcpy");
    require(fill_ns <= memset_ns * 3.0, "fill_mapped 1 MiB below 1/3 of memset");
#endif
    (void)sink;
}

int main()
{
    alignment_and_length();
    guard_page_end();
    poisoned_neighbours();
    throughput_floor();
    return 0;
}
