/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#ifdef __OBJC__
#import <Foundation/Foundation.h>
#endif

namespace piano::a830 {

// Client memory (an IOSurface, a no-copy buffer, an app pointer) can be a Device mapping: CoreAnimation asks for
// real-time drawables, which this CPU maps as Device-GRE. Every access there must be naturally aligned, and the ones
// memcpy and memset make are not. Use copy_mapped and fill_mapped for any memory the driver did not allocate.
namespace mapped_detail {

// Byte vectors may alias any object, unlike uint16_t to uint64_t.
template <size_t bytes> struct Unit { typedef uint8_t type __attribute__((vector_size(bytes))); };

// Volatile stops the compiler from turning the loops back into memcpy or into wider, unaligned accesses.
template <size_t size> inline auto load(const std::byte* from)
{
    typename Unit<size>::type value = *reinterpret_cast<const volatile typename Unit<size>::type*>(from);
    return value;
}
template <size_t size> inline auto load_unaligned(const std::byte* from)
{
    typename Unit<size>::type value;
    __builtin_memcpy(&value, from, size);
    return value;
}
template <size_t size> inline void store(std::byte* to, typename Unit<size>::type value)
{
    *reinterpret_cast<volatile typename Unit<size>::type*>(to) = value;
}

// Stores are aligned for any `dst`. Loads are too if `mapped_source` promises that the two addresses agree
// modulo 16. Otherwise the source has to be a driver buffer.
template <bool mapped_source> class Copy {
    std::byte* dst;
    const std::byte* src;
    size_t bytes;

    template <size_t size> static auto read(const std::byte* from)
    {
        if constexpr (mapped_source) return load<size>(from);
        else return load_unaligned<size>(from);
    }
    // One access of `size` bytes, if the address and the rest allow it.
    template <size_t size> bool step()
    {
        if (bytes < size || reinterpret_cast<uintptr_t>(dst) % size)
            return false;
        store<size>(dst, read<size>(src));
        dst += size;
        src += size;
        bytes -= size;
        return true;
    }
    bool small() { return step<8>() || step<4>() || step<2>() || step<1>(); }

public:
    Copy(std::byte* dst, const std::byte* src, size_t bytes) : dst(dst), src(src), bytes(bytes) {}

    void run()
    {
        while (reinterpret_cast<uintptr_t>(dst) % 16 && small()) {}
        for (; bytes >= 64; dst += 64, src += 64, bytes -= 64) {
            const auto a = read<16>(src), b = read<16>(src + 16), c = read<16>(src + 32), d = read<16>(src + 48);
            store<16>(dst, a);
            store<16>(dst + 16, b);
            store<16>(dst + 32, c);
            store<16>(dst + 48, d);
        }
        while (step<16>()) {}
        while (small()) {}
    }
};

} // namespace mapped_detail

// memcpy for memory of any type on either side. The ranges must not overlap.
inline void copy_mapped(void* destination, const void* source, size_t bytes)
{
    auto* dst = static_cast<std::byte*>(destination);
    auto* src = static_cast<const std::byte*>(source);
    const auto lead = reinterpret_cast<uintptr_t>(src) % 16;
    if (reinterpret_cast<uintptr_t>(dst) % 16 == lead)
        return mapped_detail::Copy<true>(dst, src, bytes).run();
    // The two sides cannot both be aligned: go through a buffer that takes any access.
    alignas(16) std::byte bounce[2048];
    for (size_t skip = lead; bytes; skip = 0) {
        const auto part = std::min(bytes, sizeof(bounce) - skip);
        mapped_detail::Copy<true>(bounce + skip, src, part).run();
        mapped_detail::Copy<false>(dst, bounce + skip, part).run();
        dst += part;
        src += part;
        bytes -= part;
    }
}

// *source for memory of any type: a struct copy can use one access for several fields.
template <class T> inline T load_mapped(const T* source)
{
    T value;
    copy_mapped(&value, source, sizeof(value));
    return value;
}

// Repeats the four bytes of `pattern` over memory of any type.
inline void fill_mapped(void* destination, uint32_t pattern, size_t bytes)
{
    alignas(16) uint32_t block[128];
    std::fill(std::begin(block), std::end(block), pattern);
    for (auto* dst = static_cast<std::byte*>(destination); bytes;) {
        const auto part = std::min(bytes, sizeof(block));
        copy_mapped(dst, block, part);
        dst += part;
        bytes -= part;
    }
}

#ifdef __OBJC__
// [NSData dataWithBytes:length:] for memory of any type.
inline NSData* copy_mapped_data(const void* source, size_t bytes)
{
    auto* data = [NSMutableData dataWithLength:bytes];
    copy_mapped(data.mutableBytes, source, bytes);
    return data;
}
#endif

} // namespace piano::a830
