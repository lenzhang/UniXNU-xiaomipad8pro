// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/Case.h
#pragma once
#include <string_view>
#include <vector>

struct Case {
    const char *name;                                      // "group.what-it-shows"
    void (*run)();
    std::string_view file;
    int line;
    int seconds;                                           // after which it counts as hung
};
inline std::vector<Case> &cases() {
    static std::vector<Case> all;
    return all;
}

inline bool ordinary(std::string_view name) {
    return !name.empty() && !name.starts_with("fault.");
}

inline const Case *selectCase(std::string_view name) {
    if (!ordinary(name)) return nullptr;
    for (const Case &test : cases())
        if (test.name == name) return &test;
    return nullptr;
}

struct CaseEntry {
    CaseEntry(void (*run)(), const char *file, int line, const char *name, int seconds = 30) {
        if (ordinary(name)) cases().push_back({name, run, file, line, seconds});
    }
};
#define JOIN_(a, b) a##b
#define JOIN(a, b) JOIN_(a, b)
// CASE("group.name") { ... } or CASE("group.name", seconds) { ... }
#define CASE(...)                                                         \
    static void JOIN(run, __LINE__)();                                    \
    static const CaseEntry JOIN(entry, __LINE__)(JOIN(run, __LINE__), __FILE__, __LINE__, __VA_ARGS__); \
    static void JOIN(run, __LINE__)()
