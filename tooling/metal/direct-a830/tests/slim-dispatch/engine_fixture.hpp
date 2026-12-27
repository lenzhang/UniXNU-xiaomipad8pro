/* SPDX-License-Identifier: MIT */
// A transport in front of the fake kernel. It keeps what the engine submits, the command stream with every table it points at,
// and splits the time of a submission: preparation up to the kernel call, and the call itself.
#pragma once

#include "mock.hpp"
#include "pm4.hpp"
#include "GpuTiming.hpp"
#include "spirv_file.hpp"

#include "adreno_pm4.xml.h"

#include <chrono>
#include <cstdlib>
#include <map>
#include <new>
#include <ostream>
#include <sstream>

namespace slim_dispatch {
using namespace piano::a830;
using namespace piano::a830::detail;
using piano::a830::Size;

inline void require(bool holds, const std::string& what)
{
    if (!holds)
        throw std::runtime_error(what);
}

inline uint64_t digest(std::span<const std::byte> bytes)
{
    uint64_t hash = 14695981039346656037u;
    for (const auto byte : bytes)
        hash = (hash ^ uint64_t(byte)) * 1099511628211u;
    return hash;
}

// What this thread takes from the C++ heap while it is counting.
struct HeapUse {
    uint64_t calls = 0, bytes = 0;
};
inline thread_local HeapUse* counting;

class Recorder final : public Transport {
public:
    struct Submission {
        std::string stream;
        uint32_t tag = 0;
        double prepare_ns = 0, submit_ns = 0;
        HeapUse heap;

        // The stream without the number that tells one submission from the next.
        std::string without_tag() const
        {
            auto text = stream;
            const auto word = " tag=" + std::to_string(tag);
            for (auto at = text.find(word); at != std::string::npos; at = text.find(word, at))
                text.replace(at, word.size(), " tag");
            return text;
        }
    };

    explicit Recorder(std::shared_ptr<Transport> kernel) : kernel_(std::move(kernel)) {}

    bool keep = true; // Decode every submission. Off for a measurement.
    std::ostream* text = nullptr;
    const Submission& last() const { return last_; }

    // Runs one call into the engine that submits, and times it up to its last kernel call.
    template <class Call>
    auto measure(Call call)
    {
        last_ = {};
        heap_ = {};
        counting = &heap_;
        began_ = std::chrono::steady_clock::now();
        struct Stop { ~Stop() { counting = nullptr; } } stop;
        return call();
    }

    IOReturn call(unsigned selector, const void* input, size_t input_bytes, void* output, size_t* output_bytes) override
    {
        if (selector != NativeAdrenoMethodSubmitJob) {
            const auto status = kernel_->call(selector, input, input_bytes, output, output_bytes);
            auto* const outer = std::exchange(counting, nullptr);
            if (status == kIOReturnSuccess)
                track(selector, input, output);
            counting = outer;
            return status;
        }
        const auto entered = std::chrono::steady_clock::now();
        auto* const outer = std::exchange(counting, nullptr);
        last_.heap = heap_;
        last_.prepare_ns = std::chrono::duration<double, std::nano>(entered - began_).count();
        if (keep || text)
            decode(input, input_bytes);
        const auto status = kernel_->call(selector, input, input_bytes, output, output_bytes);
        last_.submit_ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - entered).count();
        counting = outer;
        return status;
    }

    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        const auto status = kernel_->map_cpu(token, coherent, address, bytes);
        if (status == kIOReturnSuccess)
            for (auto& [handle, object] : objects_)
                if (object.token == token)
                    object.cpu = reinterpret_cast<const std::byte*>(address);
        return status;
    }
    IOReturn unmap_cpu(unsigned token, uintptr_t address) override { return kernel_->unmap_cpu(token, address); }
    void abandon() noexcept override { kernel_->abandon(); }
    bool synthetic_clock() const noexcept override { return kernel_->synthetic_clock(); }

private:
    struct Object {
        uint64_t iova = 0, bytes = 0;
        uint32_t token = UINT32_MAX;
        const std::byte* cpu = nullptr;
    };

    void track(unsigned selector, const void* input, const void* output)
    {
        switch (selector) {
        case NativeAdrenoMethodBoAlloc:
            objects_[static_cast<const NativeAdrenoAbiBoAllocReply*>(output)->handle].bytes =
                static_cast<const NativeAdrenoAbiBoAlloc*>(input)->bytes;
            break;
        case NativeAdrenoMethodBoImport: {
            const auto& request = *static_cast<const NativeAdrenoAbiBoImport*>(input);
            objects_[static_cast<const NativeAdrenoAbiBoAllocReply*>(output)->handle] = {
                0, request.bytes, UINT32_MAX, reinterpret_cast<const std::byte*>(request.address)};
            break;
        }
        case NativeAdrenoMethodBoMap: {
            const auto& request = *static_cast<const NativeAdrenoAbiBoMap*>(input);
            objects_[request.handle].iova = request.iova;
            break;
        }
        case NativeAdrenoMethodBoCpuMap:
            objects_[static_cast<const NativeAdrenoAbiBoCpuMap*>(input)->handle].token =
                static_cast<const NativeAdrenoAbiBoCpuMapReply*>(output)->token;
            break;
        case NativeAdrenoMethodBoFree:
            objects_.erase(static_cast<const NativeAdrenoAbiBoFree*>(input)->handle);
            break;
        }
    }

    std::span<const std::byte> memory(uint64_t iova, uint64_t bytes) const
    {
        for (const auto& [handle, object] : objects_)
            if (object.cpu && iova >= object.iova && bytes <= object.bytes && iova - object.iova <= object.bytes - bytes)
                return {object.cpu + (iova - object.iova), size_t(bytes)};
        throw std::runtime_error("the stream points outside the mapped memory");
    }

    void walk(std::ostream& out, uint64_t iova, uint64_t bytes, unsigned depth)
    {
        const auto view = memory(iova, bytes);
        std::span words(reinterpret_cast<const uint32_t*>(view.data()), view.size() / 4);
        Packet packet{};
        while (!words.empty()) {
            require(read_packet(words, packet), "every packet decodes");
            const auto& p = packet.payload;
            out << std::string(2 * depth + 2, ' ') << (packet.register_write ? "reg " : "op ") << std::hex << packet.id;
            const bool tagged = !packet.register_write && packet.id == CP_EVENT_WRITE7 && p.size() == 4 && depth == 0;
            for (size_t i = 0; i < p.size(); ++i) {
                if (tagged && i == 3 && words.empty()) {
                    last_.tag = p[i];
                    out << std::dec << " tag=" << p[i];
                } else {
                    out << ' ' << p[i];
                }
            }
            out << std::dec << '\n';
            if (packet.register_write)
                continue;
            if (packet.id == CP_INDIRECT_BUFFER)
                walk(out, p[0] | uint64_t(p[1]) << 32, uint64_t(p[2] & 0xfffff) * 4, depth + 1);
            // A constant buffer: slot, two unused words, address, and the size in 16-byte units above bit 17.
            constexpr uint32_t ubo = CP_LOAD_STATE6_0_STATE_TYPE(ST6_UBO), kind = CP_LOAD_STATE6_0_STATE_TYPE__MASK;
            if (packet.id == CP_LOAD_STATE6_FRAG && p.size() == 5 && (p[0] & kind) == ubo)
                out << std::string(2 * depth + 4, ' ') << "table " << std::hex
                    << digest(memory(p[3] | uint64_t(p[4] & 0x1ffff) << 32, uint64_t(p[4] >> 17) * 16)) << std::dec << '\n';
        }
    }

    void decode(const void* input, size_t bytes)
    {
        NativeAdrenoAbiSubmitJob head{};
        uint64_t pins = 0;
        require(NativeAdrenoSubmitJobLayout(input, bytes, head, pins), "a well-formed job");
        NativeAdrenoSubmitCommands commands;
        NativeAdrenoDecodeSubmitJob(input, head, commands);
        std::ostringstream out;
        for (uint32_t i = 0; i < head.pin_count; ++i) {
            uint64_t handle = 0;
            std::memcpy(&handle, static_cast<const std::byte*>(input) + pins + i * 8, 8);
            out << "  pin " << std::hex << objects_.at(handle).iova << std::dec << '\n';
        }
        for (uint32_t i = 0; i < commands.buffer_count; ++i)
            walk(out, commands.buffers[i].iova, commands.buffers[i].bytes, 0);
        last_.stream = out.str();
        if (text)
            *text << " submission\n" << last_.stream;
    }

    std::shared_ptr<Transport> kernel_;
    std::map<uint64_t, Object> objects_;
    Submission last_;
    HeapUse heap_;
    std::chrono::steady_clock::time_point began_{};
};
} // namespace slim_dispatch

// Every C++ allocation of the process, the engine's library included.
void* operator new(size_t bytes)
{
    if (auto* heap = slim_dispatch::counting) {
        ++heap->calls;
        heap->bytes += bytes;
    }
    if (void* memory = std::malloc(bytes ? bytes : 1))
        return memory;
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, size_t) noexcept { std::free(memory); }
