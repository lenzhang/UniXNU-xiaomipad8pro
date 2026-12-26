/* SPDX-License-Identifier: MIT */
// Command words written once, where they stay (Turnip's tu_cs: a window into a BO that packets are written
// to, tu_cs.h:195-240, with a larger BO when it is full, tu_cs_reserve_space, tu_cs.cc:356). The words can
// be in write-combined memory: the writers never read them.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <vector>

namespace piano::a830::detail {

class WordStream {
public:
    WordStream(const WordStream&) = delete;
    WordStream& operator=(const WordStream&) = delete;

    size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return !size_; }
    uint32_t* data() noexcept { return data_; }
    std::span<const uint32_t> words() const noexcept { return {data_, size_}; }

    // Room for `count` more words, for a writer that knows only then how many it wrote: advance() takes them.
    uint32_t* room(size_t count)
    {
        if (count > capacity_ - size_) [[unlikely]]
            grow(size_ + count);
        return data_ + size_;
    }
    void advance(size_t count) noexcept { size_ += count; }

    void push(uint32_t word)
    {
        *room(1) = word;
        ++size_;
    }
    void packet(uint32_t header, const uint32_t* payload, size_t count)
    {
        uint32_t* out = room(count + 1);
        *out++ = header;
        // Packets are a few words: a call to memcpy costs more than they do.
        for (size_t i = 0; i < count; ++i)
            out[i] = payload[i];
        size_ += count + 1;
    }
    void append(std::span<const uint32_t> from)
    {
        if (from.empty())
            return;
        std::memcpy(room(from.size()), from.data(), from.size_bytes());
        size_ += from.size();
    }
    void set(size_t at, uint32_t word) noexcept { data_[at] = word; }
    void truncate(size_t size) noexcept { size_ = size; }

protected:
    WordStream() = default;
    ~WordStream() = default;
    // Makes room for `count` words in all and keeps those written.
    virtual void grow(size_t count) = 0;

    uint32_t* data_ = nullptr;
    size_t size_ = 0, capacity_ = 0;
};

// What the caller of a pass builder writes between the builder's own words.
struct StreamHooks {
    void* context = nullptr;
    void (*started)(void* context, WordStream& words) = nullptr;  // after the thread selection
    void (*fragment)(void* context, WordStream& words) = nullptr; // where the tile phase of a binned pass begins
};

// Words that are copied into another stream or never reach the GPU.
class HeapWords final : public WordStream {
public:
    std::vector<uint32_t> take()
    {
        storage_.resize(size_);
        data_ = nullptr;
        size_ = capacity_ = 0;
        return std::move(storage_);
    }

private:
    void grow(size_t count) override
    {
        storage_.resize(std::max(count, 2 * capacity_ + 64));
        data_ = storage_.data();
        capacity_ = storage_.size();
    }
    std::vector<uint32_t> storage_;
};

} // namespace piano::a830::detail
