/* SPDX-License-Identifier: MIT */
// Independent 12-16 verify of the byte-precise hazard verdict drain floor:
//  1. a pair writing bytes [0,64) then reading bytes [0,64) of one buffer
//     still drains (dependency=1, WFI in PM4) with the interval-proven range.
//  2. WAW and WAR pairs still drain; a read-read pair does not.
//  3. a data-dependent-index kernel (offset from a loaded value whose source
//     is GPU-resident) falls back to narrow=0 and must drain on any overlap
//     of the bound range, even when the real byte ranges are disjoint.
#include "NBDirectComputeEngine.hpp"
#include "mock.hpp"
#include "spirv_file.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using namespace piano::a830;
using piano::a830::Size;
using namespace piano::a830::detail;

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

struct TraceLine {
    unsigned dependency = 9, pipelined = 9, first = 9, hz = 9, narrow = 9;
};

struct Captured {
    std::vector<TraceLine> lines;
};

Captured parse_trace(const std::string& text)
{
    Captured out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("direct-dispatch ", 0) != 0)
            continue;
        TraceLine parsed;
        std::istringstream fields(line);
        std::string token;
        while (fields >> token) {
            const auto eq = token.find('=');
            if (eq == std::string::npos)
                continue;
            const auto key = token.substr(0, eq);
            const auto value = token.substr(eq + 1);
            if (key == "dependency") parsed.dependency = unsigned(std::stoul(value));
            else if (key == "pipelined") parsed.pipelined = unsigned(std::stoul(value));
            else if (key == "first") parsed.first = unsigned(std::stoul(value));
            else if (key == "hz") parsed.hz = unsigned(std::stoul(value));
            else if (key == "narrow") parsed.narrow = unsigned(std::stoul(value));
        }
        out.lines.push_back(parsed);
    }
    return out;
}

// Redirect the process stderr into a temp file for the duration of one batch.
class TraceCapture {
    char path_[32] = "/tmp/hzdrainXXXXXX";
    int fd_ = -1, saved_ = -1;
public:
    void begin()
    {
        fd_ = mkstemp(path_);
        REQUIRE(fd_ >= 0);
        fflush(stderr);
        saved_ = dup(2);
        REQUIRE(saved_ >= 0);
        dup2(fd_, 2);
    }
    Captured end()
    {
        fflush(stderr);
        dup2(saved_, 2);
        ::close(saved_);
        const auto size = lseek(fd_, 0, SEEK_END);
        REQUIRE(size >= 0);
        std::string text;
        text.resize(size_t(size));
        lseek(fd_, 0, SEEK_SET);
        const auto n = ::read(fd_, text.data(), text.size());
        REQUIRE(n == ssize_t(text.size()));
        ::close(fd_);
        ::unlink(path_);
        return parse_trace(text);
    }
};

struct Event { bool dependency, pipelined; };

// One pair through the mock engine: capture the PM4 barrier events and the
// direct-dispatch trace lines, and cross-check the trace against the events.
Captured run_pair(Engine& engine, std::vector<Event>& events,
                  Engine::Batch::Dispatch a, Engine::Batch::Dispatch b)
{
    events.clear();
    TraceCapture capture;
    capture.begin();
    Engine::Batch batch;
    batch.dispatches = {a, b};
    REQUIRE(engine->wait(engine->submit(batch)));
    auto captured = capture.end();
    REQUIRE(events.size() == 2);
    REQUIRE(captured.lines.size() == 2);
    REQUIRE(captured.lines[0].first == 1 && captured.lines[0].dependency == 0);
    REQUIRE(!events[0].dependency && !events[0].pipelined);
    REQUIRE(events[1].dependency == bool(captured.lines[1].dependency));
    REQUIRE(events[1].pipelined == bool(captured.lines[1].pipelined));
    return captured;
}

void drain_floor_test(std::span<const uint32_t> spirv)
{
    std::vector<Event> events;
    auto engine = make_mock_engine({.cached_coherent = true, .context = &events,
        .complete = +[](void* ctx, const MockDispatch& d) {
            static_cast<std::vector<Event>*>(ctx)->push_back({d.dependency_barrier, d.pipelined});
        }});
    const auto program = engine->compile(spirv);

    constexpr unsigned bytes = 65536;
    auto shared = engine->allocate(bytes); // the one buffer under test
    auto src = engine->allocate(bytes);    // independent read source
    auto sinkA = engine->allocate(bytes);  // independent write sinks
    auto sinkB = engine->allocate(bytes);

    // Inline parameters: the interval proof can read the loaded base/stride,
    // so the hazard range narrows to the proven byte span.
    auto inline_params = [&](unsigned start_bytes) {
        std::array<uint32_t, 2> words{start_bytes / 4, 1};
        return engine->copy_inline(std::as_bytes(std::span(words)));
    };
    // GPU-resident parameters: the offset is a value loaded from a bound
    // buffer; the proof cannot read it, so the verdict falls back to the
    // whole bound range (narrow=0).
    auto resident_params = [&](unsigned start_bytes) {
        auto buffer = engine->allocate(8);
        std::array<uint32_t, 2> words{start_bytes / 4, 1};
        std::memcpy(buffer.contents().data(), words.data(), sizeof(words));
        return buffer;
    };

    auto work = [&](Buffer readFrom, Buffer writeTo, unsigned start, unsigned length, auto params) {
        const Binding slot0 = [&] {
            if constexpr (std::is_same_v<decltype(params), InlineBytes>)
                return Binding{0, {}, 0, 8, {}, params};
            else
                return Binding{0, params, 0, 8};
        }();
        return Engine::Batch::Dispatch{
            .pipeline = program,
            .bindings = std::vector<Binding>{
                slot0,
                Binding{1, readFrom, 0, bytes},
                Binding{2, writeTo, 0, bytes}},
            .groups = Size{length / 4, 1, 1}};
    };

    // --- interval-proven ranges (narrow=1) ---
    // RAW: write X[0,64) then read X[0,64). Must drain with the WFI barrier.
    {
        auto a = work(src, shared, 0, 64, inline_params(0));
        auto b = work(shared, sinkA, 0, 64, inline_params(0));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(events[1].dependency);
        REQUIRE(trace.lines[1].dependency == 1);
        REQUIRE(trace.lines[1].hz == 1 && trace.lines[1].narrow == 1);
        REQUIRE(!events[1].pipelined);
    }
    // WAW: write X[0,64) then write X[0,64). Must drain, hz=3.
    {
        auto a = work(src, shared, 0, 64, inline_params(0));
        auto b = work(src, shared, 0, 64, inline_params(0));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(events[1].dependency);
        REQUIRE(trace.lines[1].hz == 3 && trace.lines[1].narrow == 1);
    }
    // WAR: read X[0,64) then write X[0,64). Must drain, hz=2.
    {
        auto a = work(shared, sinkA, 0, 64, inline_params(0));
        auto b = work(src, shared, 0, 64, inline_params(0));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(events[1].dependency);
        REQUIRE(trace.lines[1].hz == 2 && trace.lines[1].narrow == 1);
    }
    // Read-read: same bytes, no ordering, no drain, hz=0.
    {
        auto a = work(shared, sinkA, 0, 64, inline_params(0));
        auto b = work(shared, sinkB, 0, 64, inline_params(0));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(!events[1].dependency);
        REQUIRE(events[1].pipelined);
        REQUIRE(trace.lines[1].dependency == 0 && trace.lines[1].hz == 0);
    }

    // --- data-dependent index, GPU-resident parameters (narrow=0) ---
    // The proven byte spans are disjoint ([0,64) vs [256,320)), but the
    // bound-range fallback covers the whole view, so every ordering still
    // has to drain.
    for (bool writeFirst : {true, false}) {
        auto producer = work(src, shared, 0, 64, resident_params(0));
        auto consumer = work(shared, sinkA, 256, 64, resident_params(256));
        auto& first = writeFirst ? producer : consumer;
        auto& second = writeFirst ? consumer : producer;
        auto trace = run_pair(*engine, events, first, second);
        REQUIRE(events[1].dependency);
        REQUIRE(trace.lines[1].dependency == 1);
        REQUIRE(trace.lines[1].narrow == 0);
        REQUIRE(trace.lines[1].hz == (writeFirst ? 1u : 2u));
        REQUIRE(!events[1].pipelined);
    }
    // Disjoint WAW under the bound range: still drains, hz=3, narrow=0.
    {
        auto a = work(src, shared, 0, 64, resident_params(0));
        auto b = work(src, shared, 256, 64, resident_params(256));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(events[1].dependency);
        REQUIRE(trace.lines[1].hz == 3 && trace.lines[1].narrow == 0);
    }
    // Bound-range reads of the same buffer are still just read-read.
    {
        auto a = work(shared, sinkA, 0, 64, resident_params(0));
        auto b = work(shared, sinkB, 256, 64, resident_params(256));
        auto trace = run_pair(*engine, events, a, b);
        REQUIRE(!events[1].dependency);
        REQUIRE(trace.lines[1].dependency == 0 && trace.lines[1].hz == 0);
        REQUIRE(trace.lines[1].narrow == 0); // the access ranges were not narrowed
    }
    std::cout << "hazard drain floor: RAW/WAW/WAR drain, RAR does not, narrow=0 bound range drains\n";
}

} // namespace

int main(int argc, char** argv)
{
    const std::string name = argc > 1 ? argv[1] : "";
    try {
        if (argc < 3 || name != "drain")
            return 2;
        const auto spirv = read_spirv(argv[2]);
        drain_floor_test(spirv);
        std::cout << "PASS hazard-drain-verify\n";
    } catch (const std::exception& error) {
        std::cerr << name << " failed: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
