/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#ifdef __OBJC__
#import <Foundation/Foundation.h>
#endif

namespace piano::a830 {

// Client memory can be a Device mapping: CoreAnimation asks for real-time drawables, which this CPU maps as
// Device-GRE, and every access there must be naturally aligned (memcpy and memset make unaligned ones and fault with
// SIGBUS). An IOSurface, a no-copy buffer and any app pointer copied from or to by a Metal call (setBytes,
// newBufferWithBytes, an array, an argument buffer, texture transfer bytes) can be such a mapping. Memory the driver
// allocated (arena/render BOs, slabs, pools, std::vector, stack, our NSMutableData) is ordinary, and so is an app
// malloc pointer that does not point into such a mapping. Pick the narrowest copy whose pointer classes fit:
//   copy_ordinary(dst, src, bytes)     both sides ordinary: libc memcpy.
//   copy_from_mapped(dst, src, bytes)  dst ordinary, src may be Device memory.
//   copy_to_mapped(dst, src, bytes)    dst may be Device memory, src ordinary.
//   copy_mapped(dst, src, bytes)       either or both sides may be Device memory.
//   fill_mapped(dst, pattern, bytes)   dst may be Device memory.
// A safe copy makes only naturally aligned accesses on each side that may be mapped, and never reads or writes
// outside [ptr, ptr + bytes). The directional copies read or write the ordinary side with memcpy (which may be
// unaligned) and align the mapped side once, so they need no bounce buffer.
namespace mapped_detail {

// Byte vectors may alias any object, unlike uint16_t to uint64_t.
template <size_t bytes> struct Unit { typedef uint8_t type __attribute__((vector_size(bytes))); };

// Volatile stops the compiler from turning the loops back into memcpy or into wider, unaligned accesses.
template <size_t size> __attribute__((always_inline)) inline auto load(const std::byte* from)
{
    typename Unit<size>::type value = *reinterpret_cast<const volatile typename Unit<size>::type*>(from);
    return value;
}
template <size_t size> __attribute__((always_inline)) inline void store(std::byte* to, typename Unit<size>::type value)
{
    *reinterpret_cast<volatile typename Unit<size>::type*>(to) = value;
}
// Ordinary memory allows the unaligned access that memcpy makes; the compiler keeps the width it was given.
template <size_t size> __attribute__((always_inline)) inline auto load_unaligned(const std::byte* from)
{
    typename Unit<size>::type value;
    __builtin_memcpy(&value, from, size);
    return value;
}
template <size_t size> __attribute__((always_inline)) inline void store_unaligned(std::byte* to,
                                                                                   typename Unit<size>::type value)
{
    __builtin_memcpy(to, &value, size);
}

// The 16 bytes at `first + offset` of the 32 bytes [first, first + 32); lo's bytes below `offset` are not used.
__attribute__((always_inline)) inline typename Unit<16>::type shift_bytes(typename Unit<16>::type lo,
                                                                         typename Unit<16>::type hi,
                                                                         unsigned offset)
{
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t a[2], b[2], out[2];
    __builtin_memcpy(a, &lo, sizeof(a));
    __builtin_memcpy(b, &hi, sizeof(b));
    if (offset < 8) {
        const unsigned s = offset * 8;
        out[0] = (a[0] >> s) | (a[1] << (64 - s));
        out[1] = (a[1] >> s) | (b[0] << (64 - s));
    } else if (offset == 8) {
        out[0] = a[1];
        out[1] = b[0];
    } else {
        const unsigned s = (offset - 8) * 8;
        out[0] = (a[1] >> s) | (b[0] << (64 - s));
        out[1] = (b[0] >> s) | (b[1] << (64 - s));
    }
    typename Unit<16>::type value;
    __builtin_memcpy(&value, out, sizeof(out));
    return value;
#else
    std::byte join[32], out[16];
    __builtin_memcpy(join, &lo, 16);
    __builtin_memcpy(join + 16, &hi, 16);
    __builtin_memcpy(out, join + offset, 16);
    typename Unit<16>::type value;
    __builtin_memcpy(&value, out, 16);
    return value;
#endif
}

// mapped_source: src may be Device memory; mapped_destination: dst may be Device memory (default: it may be).
// Accesses on a mapped side are naturally aligned; accesses on an ordinary side go through memcpy.
template <bool mapped_source, bool mapped_destination = true> class Copy {
    std::byte* dst;
    const std::byte* src;
    size_t bytes;

    template <size_t size> static __attribute__((always_inline)) auto read(const std::byte* from)
    {
        if constexpr (mapped_source) return load<size>(from);
        else return load_unaligned<size>(from);
    }
    template <size_t size> static __attribute__((always_inline)) void write(std::byte* to,
                                                                            typename Unit<size>::type value)
    {
        if constexpr (mapped_destination) store<size>(to, value);
        else store_unaligned<size>(to, value);
    }
    // One access of `size` bytes, if both addresses and the remaining length allow it.
    template <size_t size>
    static __attribute__((always_inline)) bool step(std::byte*& to, const std::byte*& from, size_t& left)
    {
        if (left < size)
            return false;
        if constexpr (mapped_destination)
            if (reinterpret_cast<uintptr_t>(to) % size)
                return false;
        if constexpr (mapped_source)
            if (reinterpret_cast<uintptr_t>(from) % size)
                return false;
        write<size>(to, read<size>(from));
        to += size;
        from += size;
        left -= size;
        return true;
    }
    template <size_t stride, size_t size>
    static __attribute__((always_inline)) void copy_blocks(std::byte*& to, const std::byte*& from, size_t& left)
    {
        constexpr size_t count = stride / size;
        for (; left >= stride; to += stride, from += stride, left -= stride) {
            typename Unit<size>::type values[count];
            for (size_t i = 0; i < count; ++i)
                values[i] = read<size>(from + i * size);
            for (size_t i = 0; i < count; ++i)
                write<size>(to + i * size, values[i]);
        }
    }
    static __attribute__((always_inline)) bool small(std::byte*& to, const std::byte*& from, size_t& left)
    {
        return step<8>(to, from, left) || step<4>(to, from, left) || step<2>(to, from, left) ||
               step<1>(to, from, left);
    }
    // One naturally aligned source access of `size` bytes into `block` at `at`, if `at` needs it on the way to 16.
    template <size_t size>
    static __attribute__((always_inline)) void head_part(typename Unit<16>::type& block, const std::byte*& from,
                                                         unsigned& at)
    {
        if (!(at & size))
            return;
        const auto value = load<size>(from);
        __builtin_memcpy(reinterpret_cast<std::byte*>(&block) + at, &value, size);
        from += size;
        at += size;
    }
    // The source bytes [from, next 16-byte boundary) at positions offset..15 of a block, read with naturally aligned
    // 1/2/4/8-byte accesses inside the range; positions below offset stay zero (shift_bytes drops them).
    static __attribute__((always_inline)) typename Unit<16>::type head(const std::byte* from, unsigned offset)
    {
        typename Unit<16>::type block = {};
        head_part<1>(block, from, offset);
        head_part<2>(block, from, offset);
        head_part<4>(block, from, offset);
        head_part<8>(block, from, offset);
        return block;
    }

public:
    Copy(std::byte* dst, const std::byte* src, size_t bytes) : dst(dst), src(src), bytes(bytes) {}

    __attribute__((always_inline)) void run()
    {
        // Locals: a volatile store can alias the members, so reloading them after each store costs 3x.
        std::byte* to = dst;
        const std::byte* from = src;
        size_t left = bytes;
        if constexpr (!mapped_source && !mapped_destination) {
            std::memcpy(to, from, left);
            return;
        }
        // Bring the mapped side (or both) to 16 bytes with naturally aligned accesses.
        if constexpr (mapped_source && mapped_destination) {
            while (reinterpret_cast<uintptr_t>(to) % 16 && small(to, from, left)) {}
        } else if constexpr (mapped_source) {
            while (reinterpret_cast<uintptr_t>(from) % 16 && small(to, from, left)) {}
        } else {
            while (reinterpret_cast<uintptr_t>(to) % 16 && small(to, from, left)) {}
        }
        if constexpr (mapped_source && mapped_destination) {
            const unsigned offset = reinterpret_cast<uintptr_t>(from) & 15;
            if (offset == 0) {
                copy_blocks<64, 16>(to, from, left);
                while (step<16>(to, from, left)) {}
            } else if (left >= 32 - offset) {
                // Both sides are Device-mapped and disagree modulo 16: shift aligned source blocks into aligned
                // stores. The first lo holds only the bytes from `from` up to the 16-byte boundary (nothing below
                // `from` is read); each later lo is the previous hi. hi is at floor(from) + 16; reading it needs
                // 32 - offset bytes from `from`.
                const std::byte* base = reinterpret_cast<const std::byte*>(
                    reinterpret_cast<uintptr_t>(from) & ~uintptr_t(15));
                auto lo = head(from, offset);
                while (left >= 32 - offset) {
                    const auto hi = load<16>(base + 16);
                    store<16>(to, shift_bytes(lo, hi, offset));
                    lo = hi;
                    base += 16;
                    to += 16;
                    from += 16;
                    left -= 16;
                }
            }
        } else {
            copy_blocks<64, 16>(to, from, left);
            while (step<16>(to, from, left)) {}
        }
        while (small(to, from, left)) {}
    }
};

} // namespace mapped_detail

// Both sides ordinary memory: libc memcpy. The ranges must not overlap.
inline void copy_ordinary(void* destination, const void* source, size_t bytes)
{
    std::memcpy(destination, source, bytes);
}

// dst ordinary memory, src may be Device memory. The ranges must not overlap.
inline void copy_from_mapped(void* destination, const void* source, size_t bytes)
{
    mapped_detail::Copy<true, false>(static_cast<std::byte*>(destination),
                                     static_cast<const std::byte*>(source), bytes).run();
}

// dst may be Device memory, src ordinary memory. The ranges must not overlap.
inline void copy_to_mapped(void* destination, const void* source, size_t bytes)
{
    mapped_detail::Copy<false, true>(static_cast<std::byte*>(destination),
                                     static_cast<const std::byte*>(source), bytes).run();
}

// Either or both sides may be Device memory. The ranges must not overlap.
inline void copy_mapped(void* destination, const void* source, size_t bytes)
{
    mapped_detail::Copy<true, true>(static_cast<std::byte*>(destination),
                                    static_cast<const std::byte*>(source), bytes).run();
}

// *source for memory of any type: a struct copy can use aligned accesses for several fields.
template <class T> inline T load_mapped(const T* source)
{
    T value;
    copy_from_mapped(&value, source, sizeof(value));
    return value;
}

// Repeats the four bytes of `pattern` over memory of any type; the destination may be Device memory.
inline void fill_mapped(void* destination, uint32_t pattern, size_t bytes)
{
    auto* to = static_cast<std::byte*>(destination);
    unsigned phase = 0;
    while (reinterpret_cast<uintptr_t>(to) % 16 && bytes) {
        *reinterpret_cast<volatile uint8_t*>(to) = uint8_t(pattern >> (8 * phase));
        ++to;
        --bytes;
        phase = (phase + 1) & 3;
    }
    if (bytes >= 16) {
        const uint32_t word = phase ? ((pattern >> (8 * phase)) | (pattern << (32 - 8 * phase))) : pattern;
        const uint32_t words[4] = {word, word, word, word};
        typename mapped_detail::Unit<16>::type block;
        __builtin_memcpy(&block, words, sizeof(words));
        for (; bytes >= 64; to += 64, bytes -= 64) {
            mapped_detail::store<16>(to, block);
            mapped_detail::store<16>(to + 16, block);
            mapped_detail::store<16>(to + 32, block);
            mapped_detail::store<16>(to + 48, block);
        }
        while (bytes >= 16) {
            mapped_detail::store<16>(to, block);
            to += 16;
            bytes -= 16;
        }
    }
    while (bytes) {
        *reinterpret_cast<volatile uint8_t*>(to) = uint8_t(pattern >> (8 * phase));
        ++to;
        --bytes;
        phase = (phase + 1) & 3;
    }
}

#ifdef __OBJC__
// [NSData dataWithBytes:length:] for memory of any type. The NSMutableData bytes are ordinary memory.
inline NSData* copy_mapped_data(const void* source, size_t bytes)
{
    auto* data = [NSMutableData dataWithLength:bytes];
    copy_from_mapped(data.mutableBytes, source, bytes);
    return data;
}
#endif

} // namespace piano::a830
