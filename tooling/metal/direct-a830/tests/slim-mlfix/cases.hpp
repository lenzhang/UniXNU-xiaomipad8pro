// SPDX-License-Identifier: MIT
// Reads what cases.py writes.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

struct Case {
    std::string name, library, kernel;
    uint32_t local[3], groups[3], threadgroup = 0;
    std::map<int, std::vector<uint8_t>> in, want;
    struct Pointer { int slot, offset, to; };
    std::vector<Pointer> pointers;
};

inline std::vector<Case> readCases(const char *path) {
    std::ifstream file(path);
    std::vector<Case> all;
    for (std::string line; std::getline(file, line);) {
        std::istringstream words(line);
        std::string tag, local, groups, hex;
        words >> tag;
        if (tag == "case") {
            Case c;
            words >> c.name >> c.library >> c.kernel >> local >> groups >> c.threadgroup;
            sscanf(local.c_str(), "%u,%u,%u", c.local, c.local + 1, c.local + 2);
            sscanf(groups.c_str(), "%u,%u,%u", c.groups, c.groups + 1, c.groups + 2);
            all.push_back(std::move(c));
        } else if (tag == "ptr") {
            Case::Pointer p;
            words >> p.slot >> p.offset >> p.to;
            all.back().pointers.push_back(p);
        } else if (tag == "in" || tag == "want") {
            int slot;
            words >> slot >> hex;
            auto &bytes = (tag == "in" ? all.back().in : all.back().want)[slot];
            for (size_t i = 0; i < hex.size(); i += 2) bytes.push_back(uint8_t(strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
        }
    }
    if (all.empty()) fprintf(stderr, "%s: no cases\n", path), exit(2);
    return all;
}

// The words in which GOT is not what the case asks for, all buffers together; the first is described.
inline unsigned differences(const Case &c, int slot, const uint8_t *got, std::string &first) {
    const auto want = c.want.find(slot);
    const auto &expected = want == c.want.end() ? c.in.at(slot) : want->second;
    unsigned wrong = 0;
    for (size_t i = 0; i + 4 <= expected.size(); i += 4) {
        uint32_t a, b;
        memcpy(&a, expected.data() + i, 4), memcpy(&b, got + i, 4);
        const bool pointer = std::any_of(c.pointers.begin(), c.pointers.end(), [&](auto &p) { return p.slot == slot && i - p.offset < 8; });
        if (a == b || pointer) continue;
        if (!wrong++ && first.empty()) {
            char text[128];
            float x, y;
            memcpy(&x, &a, 4), memcpy(&y, &b, 4);
            snprintf(text, sizeof text, "buffer %d word %zu: want %08x (%g), got %08x (%g)", slot, i / 4, a, x, b, y);
            first = text;
        }
    }
    return wrong;
}
