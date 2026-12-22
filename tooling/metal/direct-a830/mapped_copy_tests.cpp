/* SPDX-License-Identifier: MIT */
// copy_mapped and fill_mapped on a cache-inhibited IOSurface: the Device mapping on which memcpy's unaligned
// accesses fault, as real-time CAMetalLayer drawables do on the tablet.
#include "MappedCopy.hpp"
#include "device_memory_fixture.hpp"

#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace piano::a830;

static void require(bool condition, const char* what)
{
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
}

static sigjmp_buf after_fault;

template <class F> static bool faults(F access)
{
    struct sigaction catcher{}, before{};
    catcher.sa_handler = [](int) { siglongjmp(after_fault, 1); };
    require(!sigaction(SIGBUS, &catcher, &before), "catch SIGBUS");
    const bool faulted = sigsetjmp(after_fault, 1);
    if (!faulted) access();
    sigaction(SIGBUS, &before, nullptr);
    return faulted;
}

int main()
{
    constexpr size_t room = 16384; // More than a crashing row.
    GuardedDeviceMemory memory(2), other(1);
    auto* mapped = memory.begin();
    std::vector<std::byte> source(room), result(room);
    for (size_t i = 0; i < room; ++i) source[i] = std::byte((i * 131 + (i >> 8)) & 0xff);

    require(faults([&] { __asm__ volatile("str q0, [%0]" :: "r"(mapped + 8) : "memory"); }),
            "the host must map a cache-inhibited surface as Device memory, or this test proves nothing");
    require(faults([&] { *reinterpret_cast<volatile uint8_t*>(memory.end()); }), "the page behind the surface is not mapped");
#if !__has_feature(address_sanitizer) // Its memcpy ends in other accesses.
    void* (*volatile plain)(void*, const void*, size_t) = std::memcpy;
    require(faults([&] { plain(mapped, source.data(), 9576); }), "a plain memcpy of a 2394-pixel BGRA8 row faults");
#endif

    // Byte accesses are aligned everywhere, so these two check the routine without using it.
    const auto put = [&](size_t bytes, std::byte value) {
        for (size_t i = 0; i < bytes; ++i) reinterpret_cast<volatile uint8_t*>(mapped)[i] = uint8_t(value);
    };
    const auto at = [&](size_t i) { return std::byte(reinterpret_cast<volatile uint8_t*>(mapped)[i]); };

    std::vector<size_t> sizes;
    for (size_t n = 0; n <= 80; ++n) sizes.push_back(n);
    for (size_t n : {127, 128, 129, 511, 513, 2031, 2032, 2033, 2047, 2048, 2049, 4111}) sizes.push_back(n);
    size_t cases = 0;
    for (size_t to = 0; to < 17; ++to)
        for (size_t from = 0; from < 17; ++from)
            for (const auto n : sizes) {
                put(to + n + 33, std::byte{0xee});
                copy_mapped(mapped + to, source.data() + from, n);
                for (size_t i = 0; i < to + n + 33; ++i)
                    require(at(i) == (i >= to && i < to + n ? source[from + i - to] : std::byte{0xee}), "write to Device memory");
                std::fill(result.begin(), result.begin() + from + n + 33, std::byte{0xdd});
                copy_mapped(result.data() + from, mapped + to, n);
                for (size_t i = 0; i < from + n + 33; ++i)
                    require(result[i] == (i >= from && i < from + n ? source[i] : std::byte{0xdd}), "read from Device memory");
                ++cases;
            }
    // Device memory on both sides, at every relative alignment.
    for (size_t to = 0; to < 16; ++to) {
        copy_mapped(mapped, source.data(), 2048);
        copy_mapped(mapped + 4096 + to, mapped + 3, 1500);
        for (size_t i = 0; i < 1500; ++i) require(at(4096 + to + i) == source[3 + i], "copy between Device ranges");
    }
    // The rows of the crash, both directions.
    copy_mapped(mapped, source.data(), 9576);
    std::fill(result.begin(), result.end(), std::byte{});
    copy_mapped(result.data(), mapped, 9576);
    require(!std::memcmp(result.data(), source.data(), 9576), "2394-pixel BGRA8 row");

    for (size_t to = 0; to < 16; ++to)
        for (size_t n : {0, 4, 12, 16, 60, 508, 512, 516, 2052}) {
            const uint32_t pattern = 0x44332211;
            put(to + n + 33, std::byte{0xee});
            fill_mapped(mapped + to, pattern, n);
            for (size_t i = 0; i < to + n + 33; ++i)
                require(at(i) == (i >= to && i < to + n ? std::byte(pattern >> (8 * ((i - to) % 4))) : std::byte{0xee}), "pattern fill");
        }
    // The last byte of either side is the last one before an unmapped page.
    for (size_t n = 1; n < 2100; n += n < 100 ? 1 : 97)
        for (size_t shift = 0; shift < 16; ++shift) {
            const std::span bytes(source.data() + shift, n);
            std::fill(result.begin(), result.end(), std::byte{0xdd});
            copy_mapped(result.data() + shift, memory.put_last(bytes), n);
            require(!std::memcmp(result.data() + shift, bytes.data(), n) && result[shift + n] == std::byte{0xdd}, "read up to the guard page");
            copy_mapped(other.end() - n, bytes.data(), n);
            require(!std::memcmp(other.get(other.end() - n, n).data(), bytes.data(), n), "write up to the guard page");
            copy_mapped(other.end() - n - shift, memory.end() - n, n);
            require(!std::memcmp(other.get(other.end() - n - shift, n).data(), bytes.data(), n), "copy between guarded ranges");
            fill_mapped(other.end() - n, 0x5a5a5a5a, n);
            for (auto byte : other.get(other.end() - n, n)) require(byte == std::byte{0x5a}, "fill up to the guard page");
        }
    // Exactly sized heap ranges: the sanitizer sees any access outside them.
    for (size_t n = 1; n < 100; ++n) {
        std::vector<std::byte> in(source.begin(), source.begin() + n), out(n);
        copy_mapped(out.data(), in.data(), n);
        copy_mapped(out.data() + n / 2, in.data() + n / 3, n - n / 2 < n - n / 3 ? n - n / 2 : n - n / 3);
    }
    std::printf("mapped copy: %zu alignment and size cases in both directions\n", cases);
}
