/* SPDX-License-Identifier: MIT */
// The part of a metallib that one function needs. A request to the compiler carries its input across a process
// boundary and names its result in Metal's cache, and an application's library holds thousands of functions
// (Weather's is 9 MB): the function's own records are what the translator reads of it.
//
// The container is the one of the translator's crates/metal2vulkan-air/src/container/mtlb.rs. A library that names no
// such function, shares one module between its functions (a dynamic library) or omits a module's size travels whole,
// so the translator, not this file, is what judges an input.
#include "DirectTargetCodec.hpp"

namespace piano::a830::target {
namespace {

constexpr size_t header_bytes = 0x58;

struct Container {
    std::span<const uint8_t> file;

    bool holds(uint64_t at, uint64_t size) const { return at <= file.size() && size <= file.size() - at; }
    template<class T>
    std::optional<T> read(uint64_t at) const
    {
        if (!holds(at, sizeof(T)))
            return std::nullopt;
        T value;
        std::memcpy(&value, file.data() + at, sizeof(T));
        return value;
    }
};

struct Tag {
    std::string_view name;
    uint64_t at; // of its bytes
    uint16_t size;
};

// The tags from `at`, and where the list ends. A list that runs past `end` is no list.
std::optional<uint64_t> tags(const Container& in, uint64_t at, uint64_t end, std::vector<Tag>& list)
{
    for (;;) {
        if (at > end || end - at < 4 || !in.holds(at, 4))
            return std::nullopt;
        const std::string_view name(reinterpret_cast<const char*>(in.file.data() + at), 4);
        if (name == "ENDT")
            return at + 4;
        const auto size = in.read<uint16_t>(at + 4);
        if (!size || end - at < 6 + uint64_t(*size) || !in.holds(at + 6, *size))
            return std::nullopt;
        list.push_back({name, at + 6, *size});
        at += 6 + *size;
    }
}

const Tag* find(const std::vector<Tag>& list, std::string_view name)
{
    for (const auto& tag : list)
        if (tag.name == name)
            return &tag;
    return nullptr;
}

struct Section {
    uint64_t at, size;
};

std::optional<Bytes> extract(const Container& in, std::string_view function)
{
    if (!in.holds(0, header_bytes) || std::memcmp(in.file.data(), "MTLB", 4) || in.file[10] != 0)
        return std::nullopt;
    std::array<Section, 4> sections; // functions, public metadata, private metadata, modules
    std::memcpy(sections.data(), in.file.data() + 24, sizeof(sections));
    for (const auto& s : sections)
        if (s.at < header_bytes || !in.holds(s.at, s.size))
            return std::nullopt;

    uint64_t at = sections[0].at + 4, entry = 0, entry_bytes = 0;
    std::vector<Tag> found;
    for (auto count = in.read<uint32_t>(sections[0].at); *count; --*count) {
        const auto size = in.read<uint32_t>(at);
        std::vector<Tag> list;
        if (!size || *size < 8 || !in.holds(at, *size) || tags(in, at + 4, at + *size, list) != at + *size)
            return std::nullopt;
        const auto* name = find(list, "NAME");
        if (!entry && name && name->size == function.size() + 1 &&
            !std::memcmp(in.file.data() + name->at, function.data(), function.size()))
            entry = at, entry_bytes = *size, found = std::move(list);
        at += *size;
    }
    const auto *offsets = find(found, "OFFT"), *module = find(found, "MDSZ");
    if (!entry || !offsets || offsets->size != 24 || !module || module->size != 8)
        return std::nullopt;

    // The extended header names two regions of the file: the library's own name with the dynamic libraries it was
    // linked against, and the symbols it imports from them.
    std::vector<Tag> extended;
    uint64_t extended_end = at;
    if (at != sections[1].at) {
        const auto end = tags(in, at, in.file.size(), extended);
        if (!end)
            return std::nullopt;
        extended_end = *end;
    }

    std::array<uint64_t, 3> from;
    std::memcpy(from.data(), in.file.data() + offsets->at, sizeof(from));
    std::array<Section, 3> records;
    for (unsigned i = 0; i < 2; ++i) {
        const auto& s = sections[1 + i];
        const auto size = from[i] <= s.size ? in.read<uint32_t>(s.at + from[i]) : std::nullopt;
        std::vector<Tag> list;
        if (!size)
            return std::nullopt;
        const auto end = tags(in, s.at + from[i] + 4, s.at + s.size, list);
        if (!end)
            return std::nullopt;
        records[i] = {s.at + from[i], *end - (s.at + from[i])};
    }
    records[2] = {sections[3].at + from[2], *in.read<uint64_t>(module->at)};
    if (from[2] > sections[3].size || records[2].size > sections[3].size - from[2])
        return std::nullopt;

    Bytes out;
    const auto copy = [&](uint64_t start, uint64_t size) {
        const uint64_t to = out.size();
        out.insert(out.end(), in.file.begin() + ptrdiff_t(start), in.file.begin() + ptrdiff_t(start + size));
        return to;
    };
    const auto patch = [&](uint64_t start, const auto& value) { std::memcpy(out.data() + start, &value, sizeof(value)); };
    copy(0, header_bytes);
    const uint64_t list = out.size();
    const uint32_t one = 1;
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(&one), reinterpret_cast<const uint8_t*>(&one) + 4);
    const auto new_entry = copy(entry, entry_bytes);
    patch(new_entry + (offsets->at - entry), std::array<uint64_t, 3>{});
    const auto new_extended = copy(at, extended_end - at);
    std::array<Section, 4> placed{Section{list, entry_bytes}};
    for (unsigned i = 0; i < 3; ++i)
        placed[1 + i] = {copy(records[i].at, records[i].size), records[i].size};
    for (const auto& tag : extended) {
        if (tag.name != "HDYN" && tag.name != "ILST")
            continue;
        const auto region = in.read<Section>(tag.at);
        if (tag.size != sizeof(Section) || !in.holds(region->at, region->size))
            return std::nullopt;
        patch(new_extended + (tag.at - at), Section{copy(region->at, region->size), region->size});
    }
    patch(16, uint64_t(out.size()));
    patch(24, placed);
    return out;
}

} // namespace

Bytes function_library(std::span<const uint8_t> library, std::string_view function)
{
    if (auto alone = extract({library}, function))
        return std::move(*alone);
    return {library.begin(), library.end()};
}

} // namespace piano::a830::target
