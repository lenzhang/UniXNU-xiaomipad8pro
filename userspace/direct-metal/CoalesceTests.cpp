// SPDX-License-Identifier: MIT
#include "DirectCoalesce.inc"
#include <cstdio>

using namespace direct_coalesce;

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "FAIL %s\n", #expr); return 1; } } while (0)

int main()
{
    const char* mode = "PIANO_DIRECT_COALESCE_COMMANDS";
    const char* threads = "PIANO_DIRECT_COALESCE_MAX_THREADS";
    const char* launches = "PIANO_DIRECT_COALESCE_MAX_DISPATCHES";
    unsetenv(mode);
    unsetenv(threads);
    unsetenv(launches);
    CHECK(Policy::read(true).mode == Mode::off);
    setenv(mode, "auto", 1);
    const Policy defaults = Policy::read(true);
    CHECK(defaults.mode == Mode::automatic);
    CHECK(defaults.threads == 65536);
    CHECK(defaults.dispatches == 8);
    const Work small{1, 32768, 1}, large{1, 65536, 1}, many{8, 8, 8};
    CHECK(defaults.eligible(small, false));
    CHECK(defaults.eligible({7, 65535, 7}, false));
    CHECK(!defaults.eligible(large, false));
    CHECK(!defaults.eligible(many, false));
    CHECK(!defaults.eligible(small, true));
    CHECK(!defaults.eligible({}, false));

    Work pending;
    CHECK(defaults.extend(pending, small, false, 16));
    CHECK(defaults.extend(pending, small, false, 16));
    CHECK(!defaults.extend(pending, small, false, 16));
    CHECK(pending.estimated_threads == 65536 && pending.dispatch_count == 2);
    pending = {7, 1, 7};
    CHECK(!defaults.extend(pending, {2, 2, 2}, false, 8));
    CHECK(!defaults.extend(pending, small, true, 8));
    CHECK(!defaults.extend(pending, large, false, 8));
    CHECK(defaults.extend(pending, small, false, 8));
    CHECK(pending.dispatch_count == 8 && pending.estimated_threads == 32769);
    CHECK(!defaults.extend(pending, small, false, 8));

    setenv(mode, "0", 1);
    CHECK(!Policy::read(true).eligible(small, false));
    setenv(mode, "1", 1);
    const auto always = Policy::read(true);
    CHECK(always.eligible(many, false) && always.eligible(large, false));
    CHECK(!always.eligible(small, true));
    CHECK(!always.extend(pending, large, false, 8));
    CHECK(always.extend(pending, large, false, 16));
    CHECK(always.extend(pending, small, false, 16));
    CHECK(Policy::read(false).mode == Mode::off);
    setenv(mode, "unknown", 1);
    CHECK(Policy::read(true).mode == Mode::off);
    setenv(mode, "auto", 1);
    setenv(threads, "4294967297", 1);
    setenv(launches, "2", 1);
    const auto custom = Policy::read(true);
    CHECK(custom.mode == Mode::automatic && custom.threads == 4294967297ULL && custom.dispatches == 2);
    CHECK(custom.eligible({1, 4294967296ULL, 1}, false));
    CHECK(!custom.eligible({2, 2, 2}, false));
    for (auto invalid : {"", "0", "-1", "2x", " 2", "18446744073709551616"}) {
        setenv(threads, invalid, 1);
        setenv(launches, invalid, 1);
        const auto policy = Policy::read(true);
        CHECK(policy.threads == 65536 && policy.dispatches == 8);
    }

    Work work;
    work.record({3, 5, 7}, {2, 3, 4}, false, false);
    CHECK(work.estimated_threads == 2520 && work.dispatch_count == 1 && work.regions == 1);
    work.record({3, 5, 7}, {2, 3, 4}, true, false);
    CHECK(work.estimated_threads == 2625 && work.dispatch_count == 2 && work.regions == 9);
    work.record({1, 2, 3}, {4, 2, 3}, true, false);
    CHECK(work.estimated_threads == 2631 && work.regions == 10);
    work.record({1, 0, 3}, {1, 1, 1}, true, false);
    CHECK(work.dispatch_count == 3);
    work.record({1, 1, 1}, {1, 1, 1}, false, true);
    CHECK(work.estimated_threads == UINT64_MAX && work.dispatch_count == 4);
    CHECK(!defaults.eligible(work, false));
    work = {};
    work.record({UINT32_MAX, UINT32_MAX, UINT32_MAX}, {1, 1, 1}, true, false);
    CHECK(work.estimated_threads == UINT64_MAX);
    work = {};
    work.record({UINT32_MAX, UINT32_MAX, 1}, {1, 1, 2}, false, false);
    CHECK(work.estimated_threads == UINT64_MAX);
    work = {1, UINT64_MAX - 1, 1};
    work.append(small);
    CHECK(work.estimated_threads == UINT64_MAX);
    CHECK(add(UINT64_MAX - 1, 1) == UINT64_MAX && multiply(UINT64_MAX, 0) == 0);
    std::printf("PASS %u policy checks\n", checks);
}
