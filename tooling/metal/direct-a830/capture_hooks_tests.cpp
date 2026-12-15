/* SPDX-License-Identifier: MIT */
// Host tests for PIANO_DIRECT_DUMP_ISA, PIANO_DIRECT_RD_DUMP(+_MAX_MB),
// and the shared variant key join with PIANO_DIRECT_GPU_TIMING(_OUT).
// Decode against the pinned Mesa section numbers, independently of the writer.
#include "freedreno/common/redump.h"
#include "PianoGpuInputs.h"
#include "RegisterPack.hpp"
#include "mock.hpp"
#include "pm4.hpp"
#include "spirv_file.hpp"

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <future>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern char** environ;

using namespace piano::a830;
using namespace piano::a830::detail;
namespace fs = std::filesystem;

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr))                                                                        \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) \
                                     + ": CHECK failed: " #expr);                           \
    } while (false)

namespace {

std::vector<std::byte> read_bytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    CHECK(in.good());
    const auto size = in.tellg();
    CHECK(size > 0);
    std::vector<std::byte> data(static_cast<size_t>(size));
    in.seekg(0);
    CHECK(bool(in.read(reinterpret_cast<char*>(data.data()), size)));
    return data;
}

std::string read_text(const fs::path& path)
{
    std::ifstream in(path);
    CHECK(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> split_tabs(const std::string& line)
{
    std::vector<std::string> fields;
    size_t start = 0;
    for (;;) {
        const size_t tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}

bool is_hex16(const std::string& s)
{
    if (s.size() != 16)
        return false;
    return std::ranges::all_of(s, [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

struct ParsedRd {
    uint64_t chip_id = 0;
    bool has_chip_id = false;
    std::string cmd;
    std::string test_marker;
    struct Buffer {
        uint64_t iova = 0;
        uint32_t size = 0;
        bool has_contents = false;
        std::vector<uint8_t> bytes;
    };
    std::vector<Buffer> buffers;
    struct CmdStream {
        uint64_t iova = 0;
        uint32_t dwords = 0;
    };
    std::vector<CmdStream> cmdstreams, retention;

    const Buffer* find_buffer(uint64_t addr, uint64_t need_bytes) const
    {
        for (const auto& b : buffers) {
            if (b.has_contents && addr >= b.iova && need_bytes <= b.size &&
                addr - b.iova <= b.size - need_bytes)
                return &b;
        }
        return nullptr;
    }
};

// Format round-trip parser mirroring Mesa src/freedreno/decode/rdutil.h.
ParsedRd parse_rd_file(const fs::path& path)
{
    gzFile gz = gzopen(path.c_str(), "rb");
    CHECK(gz != nullptr);
    auto read_exact = [&](void* dst, size_t n) -> bool {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t got = 0;
        while (got < n) {
            const unsigned chunk = unsigned(std::min<size_t>(n - got, 1u << 20));
            const int r = gzread(gz, p + got, chunk);
            if (r < 0)
                throw std::runtime_error("gzread error on " + path.string());
            if (r == 0)
                return false;
            got += size_t(r);
        }
        return true;
    };

    ParsedRd rd;
    bool pending_addr = false;
    uint64_t last_iova = 0;
    uint32_t last_len = 0;

    for (;;) {
        uint32_t hdr[2]{};
        const int r0 = gzread(gz, hdr, sizeof(hdr));
        if (r0 == 0)
            break;
        CHECK(r0 == int(sizeof(hdr)));
        const uint32_t type = hdr[0];
        const int32_t sz = int32_t(hdr[1]);
        CHECK(sz >= 0);
        std::vector<uint8_t> payload(static_cast<size_t>(sz));
        if (sz > 0)
            CHECK(read_exact(payload.data(), size_t(sz)));

        switch (type) {
        case RD_CHIP_ID:
            CHECK(sz == 8);
            std::memcpy(&rd.chip_id, payload.data(), 8);
            rd.has_chip_id = true;
            break;
        case RD_CMD:
            rd.cmd.assign(reinterpret_cast<const char*>(payload.data()),
                          strnlen(reinterpret_cast<const char*>(payload.data()), size_t(sz)));
            break;
        case RD_TEST:
            rd.test_marker.assign(reinterpret_cast<const char*>(payload.data()),
                                  strnlen(reinterpret_cast<const char*>(payload.data()), size_t(sz)));
            break;
        case RD_GPUADDR: {
            CHECK(sz == 12 || sz == 8);
            uint32_t words[3]{};
            std::memcpy(words, payload.data(), size_t(sz));
            last_iova = uint64_t(words[0]) | (sz > 8 ? uint64_t(words[2]) << 32 : 0);
            last_len = words[1];
            rd.buffers.push_back({last_iova, last_len, false, {}});
            pending_addr = true;
            break;
        }
        case RD_BUFFER_CONTENTS:
            CHECK(pending_addr && !rd.buffers.empty());
            CHECK(uint32_t(sz) == last_len);
            rd.buffers.back().has_contents = true;
            rd.buffers.back().bytes = std::move(payload);
            pending_addr = false;
            break;
        case RD_CMDSTREAM_ADDR: {
            CHECK(sz == 12 || sz == 8);
            uint32_t words[3]{};
            std::memcpy(words, payload.data(), size_t(sz));
            const uint64_t iova = uint64_t(words[0]) | (sz > 8 ? uint64_t(words[2]) << 32 : 0);
            if (rd.cmdstreams.empty()) {
                rd.cmdstreams.push_back({iova, words[1]});
            } else {
                // The remaining wire IBs must be exactly the two-word retention NOP.
                const std::array expected{anchor_header(), uint32_t(0)};
                const auto* ib = rd.find_buffer(iova, sizeof(expected));
                CHECK(words[1] == expected.size() && ib);
                CHECK(std::memcmp(ib->bytes.data() + (iova - ib->iova), expected.data(), sizeof(expected)) == 0);
                rd.retention.push_back({iova, words[1]});
            }
            pending_addr = false;
            break;
        }
        default:
            pending_addr = false;
            break;
        }
    }
    CHECK(gzclose(gz) == Z_OK);

    // Verify buffers are strictly non-overlapping (Mesa buffers.c RB-tree invariant).
    auto sorted = rd.buffers;
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.iova < b.iova; });
    for (size_t i = 1; i < sorted.size(); ++i)
        CHECK(sorted[i - 1].iova + sorted[i - 1].size <= sorted[i].iova);
    return rd;
}

struct DecodedIb {
    size_t exec_cs = 0;
    size_t indirect_ibs = 0;
    std::vector<uint64_t> shader_bases;
};

DecodedIb decode_rd_cmdstream(const ParsedRd& rd, size_t cmd_index)
{
    CHECK(cmd_index < rd.cmdstreams.size());
    const auto& cs = rd.cmdstreams[cmd_index];
    CHECK(cs.dwords > 0);
    const auto* buf = rd.find_buffer(cs.iova, uint64_t(cs.dwords) * sizeof(uint32_t));
    CHECK(buf != nullptr);

    const size_t byte_off = size_t(cs.iova - buf->iova);
    std::vector<uint32_t> words(cs.dwords);
    std::memcpy(words.data(), buf->bytes.data() + byte_off, words.size() * sizeof(uint32_t));

    const uint32_t sp_cs_base_reg = pack_A6XX_SP_CS_BASE({}).reg;
    DecodedIb decoded;
    std::span<const uint32_t> stream(words);
    Packet pkt{};
    while (!stream.empty()) {
        CHECK(read_packet(stream, pkt));
        if (pkt.register_write) {
            if (pkt.id == sp_cs_base_reg && pkt.payload.size() == 2) {
                const uint64_t addr = uint64_t(pkt.payload[0]) | (uint64_t(pkt.payload[1]) << 32);
                decoded.shader_bases.push_back(addr);
                const auto* code = rd.find_buffer(addr, 16);
                CHECK(code != nullptr);
                // Shader code must contain non-zero instruction bytes.
                const size_t off = size_t(addr - code->iova);
                bool any_nonzero = false;
                for (size_t i = off; i < std::min(code->bytes.size(), off + 64); ++i)
                    any_nonzero |= code->bytes[i] != 0;
                CHECK(any_nonzero);
            }
        } else if (pkt.id == CP_EXEC_CS || pkt.id == CP_EXEC_CS_INDIRECT) {
            ++decoded.exec_cs;
        } else if (pkt.id == CP_INDIRECT_BUFFER && pkt.payload.size() == 3) {
            ++decoded.indirect_ibs;
            const uint64_t ib2_iova = uint64_t(pkt.payload[0]) | (uint64_t(pkt.payload[1]) << 32);
            const uint32_t ib2_dwords = pkt.payload[2];
            CHECK(ib2_dwords > 0);
            const auto* ib2_buf = rd.find_buffer(ib2_iova, uint64_t(ib2_dwords) * sizeof(uint32_t));
            CHECK(ib2_buf != nullptr);
            std::vector<uint32_t> ib2_words(ib2_dwords);
            std::memcpy(ib2_words.data(), ib2_buf->bytes.data() + size_t(ib2_iova - ib2_buf->iova),
                        ib2_words.size() * sizeof(uint32_t));
            std::span<const uint32_t> ib2_stream(ib2_words);
            Packet sub{};
            while (!ib2_stream.empty())
                CHECK(read_packet(ib2_stream, sub));
        }
    }
    return decoded;
}

std::vector<fs::path> list_files(const fs::path& dir)
{
    std::vector<fs::path> files;
    if (!fs::exists(dir))
        return files;
    for (const auto& entry : fs::directory_iterator(dir))
        files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    return files;
}

int spawn_self(const char* exe, const std::vector<std::string>& args,
               const std::map<std::string, std::string>& overrides,
               const std::set<std::string>& removals,
               std::string* stdout_capture = nullptr)
{
    std::map<std::string, std::string> env_map;
    for (char** ep = environ; ep && *ep; ++ep) {
        const std::string entry(*ep);
        const size_t eq = entry.find('=');
        if (eq != std::string::npos)
            env_map[entry.substr(0, eq)] = entry.substr(eq + 1);
    }
    for (const auto& k : removals)
        env_map.erase(k);
    for (const auto& [k, v] : overrides)
        env_map[k] = v;

    std::vector<std::string> env_storage;
    env_storage.reserve(env_map.size());
    std::vector<char*> envp;
    envp.reserve(env_map.size() + 1);
    for (const auto& [k, v] : env_map) {
        env_storage.push_back(k + "=" + v);
        envp.push_back(env_storage.back().data());
    }
    envp.push_back(nullptr);

    std::vector<std::string> argv_storage;
    argv_storage.push_back(exe);
    for (const auto& a : args)
        argv_storage.push_back(a);
    std::vector<char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (auto& a : argv_storage)
        argv.push_back(a.data());
    argv.push_back(nullptr);

    int pipefd[2]{-1, -1};
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    if (stdout_capture) {
        CHECK(pipe(pipefd) == 0);
        posix_spawn_file_actions_addclose(&actions, pipefd[0]);
        posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
        posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    }

    pid_t pid = 0;
    const int rc = posix_spawn(&pid, exe, &actions, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&actions);
    CHECK(rc == 0);

    if (stdout_capture) {
        close(pipefd[1]);
        char buf[4096];
        stdout_capture->clear();
        for (;;) {
            const ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n <= 0)
                break;
            stdout_capture->append(buf, size_t(n));
        }
        close(pipefd[0]);
    }

    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// Child mode 1: run mock compile + submit with unset env; print allocations and dwords.
void child_unset(const fs::path& metallib_path, const fs::path& dir)
{
    const auto air = read_bytes(metallib_path);
    fs::current_path(dir);
    MockPm4Stats stats;
    Engine engine(make_counting_mock({.cached_coherent = true}, stats),
                  {UINT64_C(0x101000000), 128 << 20});
    auto pipe = engine.compile_air(air, "vector_add", {64, 1, 1});
    auto a = engine.allocate(80 * sizeof(float));
    auto b = engine.allocate(80 * sizeof(float));
    auto out = engine.allocate(80 * sizeof(float));
    const std::array<Binding, 3> bindings{{{0, a, 0, a.size()}, {1, b, 0, b.size()}, {2, out, 0, out.size()}}};
    auto fence = engine.dispatch_threads(pipe, bindings, {80, 1, 1});
    CHECK(engine.wait(fence));
    // Baseline for the two-region vector_add fixture without instrumentation: 23 engine/fixture buffers plus
    // the GPU-timing endpoint buffer each queue slot allocates once at engine construction (4 slots). The
    // dispatch itself adds no allocation and no dwords (the counting mock uses the synthetic clock).
    CHECK(engine.cache_stats().allocations == 27);
    CHECK(stats.dwords == 156 && stats.ibs == 1);
    std::cout << engine.cache_stats().allocations << ' ' << stats.dwords << ' ' << stats.ibs << '\n';
}

// Child mode 2: run mock compile (two local-size variants) + submit with ISA, RD, and GPU timing enabled.
void child_capture(const fs::path& metallib_path, const fs::path& spv_path, const fs::path& meta_out)
{
    uint64_t a_iova = 0;
    {
        Engine engine(Backend::mock);
        const auto air = read_bytes(metallib_path);
        // Nominal 64x1x1 + dispatch_threads 80x1x1 compiles regional 64x1x1 and remainder 16x1x1 variants.
        auto pipe = engine.compile_air(air, "vector_add", {64, 1, 1});
        auto a = engine.allocate(80 * sizeof(float));
        auto b = engine.allocate(80 * sizeof(float));
        auto out = engine.allocate(80 * sizeof(float));
        a_iova = a.gpu_address();
        auto* af = reinterpret_cast<uint32_t*>(a.contents().data());
        auto* bf = reinterpret_cast<uint32_t*>(b.contents().data());
        for (uint32_t i = 0; i < 80; ++i) {
            af[i] = 0x3f800000u + i;
            bf[i] = 0x40000000u + i;
        }
        const std::array<Binding, 3> bindings{{{0, a, 0, a.size()}, {1, b, 0, b.size()}, {2, out, 0, out.size()}}};
        auto fence1 = engine.dispatch_threads(pipe, bindings, {80, 1, 1});
        CHECK(engine.wait(fence1));

        // Second submit with logical SPIR-V to cover non-AIR pipelines as well.
        auto spv_pipe = engine.compile(read_spirv(spv_path));
        auto fence2 = engine.dispatch(spv_pipe, bindings, {1, 1, 1});
        CHECK(engine.wait(fence2));
    }
    std::ofstream mf(meta_out);
    mf << getpid() << ' ' << std::hex << a_iova << '\n';
}

// Child mode 3: run mock submits with incompressible 640 KiB payloads to verify RD size cap.
void child_rd_cap(const fs::path& spv_path, const fs::path& meta_out)
{
    uint64_t buf_iova = 0;
    uint32_t first_word = 0;
    {
        Engine engine(Backend::mock);
        auto pipe = engine.compile(read_spirv(spv_path));
        constexpr size_t payload_bytes = 640u * 1024u;
        auto a = engine.allocate(payload_bytes);
        auto b = engine.allocate(4096);
        auto out = engine.allocate(4096);
        buf_iova = a.gpu_address();
        uint32_t state = 0x12345678u;
        auto* words = reinterpret_cast<uint32_t*>(a.contents().data());
        for (size_t i = 0; i < payload_bytes / sizeof(uint32_t); ++i) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            words[i] = state;
        }
        first_word = words[0];
        const std::array<Binding, 3> bindings{{{0, a, 0, a.size()}, {1, b, 0, b.size()}, {2, out, 0, out.size()}}};
        for (int i = 0; i < 4; ++i) {
            auto fence = engine.dispatch(pipe, bindings, {1, 1, 1});
            CHECK(engine.wait(fence));
        }
    }
    std::ofstream mf(meta_out);
    mf << getpid() << ' ' << std::hex << buf_iova << ' ' << first_word << '\n';
}

// Child mode 4: warm cache, dump ISA over warm cache, or run timing over warm cache.
void child_warm_cache(const fs::path& metallib_path)
{
    Engine engine(Backend::mock);
    const auto air = read_bytes(metallib_path);
    auto pipe = engine.compile_air(air, "vector_add", {64, 1, 1});
    auto a = engine.allocate(64 * sizeof(float));
    auto b = engine.allocate(64 * sizeof(float));
    auto out = engine.allocate(64 * sizeof(float));
    const std::array<Binding, 3> bindings{{{0, a, 0, a.size()}, {1, b, 0, b.size()}, {2, out, 0, out.size()}}};
    auto fence = engine.dispatch(pipe, bindings, {1, 1, 1});
    CHECK(engine.wait(fence));
}

void child_chain(const fs::path& spv_path, const fs::path& dir)
{
    struct Wire final : Transport {
        std::shared_ptr<Transport> io;
        std::vector<NativeAdrenoAbiSubmit> requests;
        IOReturn call(unsigned method, const void* in, size_t bytes, void* out, size_t* size) override
        {
            const auto status = io->call(method, in, bytes, out, size);
            if (method == NativeAdrenoMethodSubmit && status == kIOReturnSuccess)
                requests.push_back(*static_cast<const NativeAdrenoAbiSubmit*>(in));
            return status;
        }
        IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
        {
            return io->map_cpu(token, coherent, address, bytes);
        }
        IOReturn unmap_cpu(unsigned token, uintptr_t address) override
        {
            return io->unmap_cpu(token, address);
        }
    };
    MockLedger ledger;
    auto wire = std::make_shared<Wire>();
    wire->io = make_mock({.complete = +[](void*, const MockDispatch& launch) {
        launch.arguments[2].bytes.front() = std::byte{0x5a};
    }, .ledger = &ledger});
    alignas(64) std::array<std::byte, 320> storage{};
    uint64_t imported;
    {
        Engine engine(wire, {UINT64_C(0x101000000), 128 << 20});
        const auto pipeline = engine.compile(read_spirv(spv_path));
        auto a = engine.allocate(256), b = engine.allocate(256);
        auto staged = engine.import_host_buffer(storage.data() + 4, 256);
        imported = staged.gpu_address();
        const std::array<Binding, 3> bindings{{{0, a, 0, 256}, {1, b, 0, 256}, {2, staged, 0, 256}}};
        auto first = engine.dispatch(pipeline, bindings, {1, 1, 1});
        // Submit without a CPU wait. The next dump must observe the first write.
        Engine::Batch batch;
        batch.dispatches.resize(64, Engine::Batch::Dispatch{
            .pipeline = pipeline, .bindings = {{0, staged, 0, 256}, {1, b, 0, 256}, {2, a, 0, 256}},
            .groups = {1, 1, 1}});
        auto second = engine.submit(batch);
        CHECK(engine.wait(second) && engine.wait(first));
    }
    CHECK(!ledger.objects && !ledger.leases && !ledger.cpu_maps && !ledger.misuse);
    CHECK(ledger.map_calls > 0 && ledger.map_calls == ledger.unmap_calls);
    auto files = list_files(dir);
    CHECK(files.size() == 2 && wire->requests.size() == 2);
    for (size_t i = 0; i < files.size(); ++i) {
        const auto rd = parse_rd_file(files[i]);
        const auto& req = wire->requests[i];
        CHECK(rd.cmdstreams.size() == 1 && !rd.retention.empty());
        CHECK(1 + rd.retention.size() == req.buffer_count);
        for (size_t j = 0; j < req.buffer_count; ++j) {
            const auto& cs = j ? rd.retention[j - 1] : rd.cmdstreams.front();
            CHECK(cs.iova == req.buffers[j].iova && cs.dwords * 4 == req.buffers[j].bytes);
        }
        const auto* buffer = rd.find_buffer(imported, 256);
        CHECK(buffer && buffer->bytes[imported - buffer->iova] == (i ? 0x5a : 0));
        const auto launches = i ? 64u : 1u;
        CHECK(decode_rd_cmdstream(rd, 0).exec_cs == launches);
        const auto keys = rd.test_marker.substr(rd.test_marker.find("keys=") + 5);
        CHECK(keys.size() == launches * 17 - 1 && std::ranges::count(keys, ',') == launches - 1);
    }
}

void child_paths(const fs::path& root, const fs::path& spv_path, const std::string& key)
{
    const auto spv = read_spirv(spv_path);
    const auto dir = root / "captures";
    const auto outside = root / "outside";
    fs::create_directories(dir);
    fs::create_directories(outside);
    fs::current_path(root);
    const auto sentinel = outside / "sentinel";
    std::ofstream(sentinel) << "unchanged";
    const auto pid = std::to_string(getpid());
    const auto isa_tmp = dir / ("." + key + ".isa.tmp." + pid + ".1");
    const auto rd_tmp = dir / ("." + pid + "-00000.rd.tmp");
    const auto index = dir / "index.tsv";
    fs::create_symlink(sentinel, isa_tmp);
    fs::create_symlink(sentinel, rd_tmp);

    Engine engine(Backend::mock);
    auto a = engine.allocate(256), b = engine.allocate(256), out = engine.allocate(256);
    const std::array<Binding, 3> bindings{{{0, a, 0, 256}, {1, b, 0, 256}, {2, out, 0, 256}}};
    auto run = [&] {
        auto pipe = engine.compile(spv);
        CHECK(engine.wait(engine.dispatch(pipe, bindings, {1, 1, 1})));
        CHECK(read_text(sentinel) == "unchanged");
    };
    run();
    CHECK(fs::is_symlink(isa_tmp) && fs::is_symlink(rd_tmp));
    // The independent global-storage fallback succeeds even if the ISAM file fails.
    CHECK(!fs::exists(dir / (key + ".isa")) && !fs::exists(dir / (key + ".stats")));
    CHECK(read_text(index).find(key + "\t") == std::string::npos);
    fs::rename(index, dir / "fallback.tsv");
    fs::remove(isa_tmp);
    fs::remove(rd_tmp);
    auto open_fds = [] {
        int n = 0;
        for (int fd = 0; fd < 256; ++fd)
            n += fcntl(fd, F_GETFD) >= 0;
        return n;
    };
    const int before = open_fds();

    // Both hooks must retain the original directory and retry failed writes.
    fs::current_path(outside);
    CHECK(setenv("PIANO_DIRECT_DUMP_ISA", outside.c_str(), 1) == 0);
    CHECK(setenv("PIANO_DIRECT_RD_DUMP", outside.c_str(), 1) == 0);
    fs::create_symlink(sentinel, index);
    run();
    fs::remove(index);
    fs::create_hard_link(sentinel, index);
    run();
    fs::remove(index);
    fs::rename(dir / "fallback.tsv", index);
    run();
    CHECK(read_text(index).find(key + "\t") != std::string::npos);
    CHECK(fs::is_regular_file(dir / (key + ".isa")));
    CHECK(fs::is_regular_file(dir / (key + ".stats")));
    CHECK(decode_rd_cmdstream(parse_rd_file(dir / (pid + "-00002.rd")), 0).exec_cs == 1);
    fs::rename(dir, root / "saved");
    fs::create_directory_symlink(outside, dir);
    run();
    CHECK(list_files(outside).size() == 1);
    CHECK(open_fds() == before);
}

void child_concurrent(const fs::path& metallib_path)
{
    std::vector<std::future<void>> workers;
    for (unsigned i = 0; i < 6; ++i)
        workers.push_back(std::async(std::launch::async, child_warm_cache, metallib_path));
    for (auto& worker : workers)
        worker.get();
}

void verify_index_and_isa(const fs::path& isa_dir, std::set<std::string>& out_keys,
                          std::map<std::string, std::string>& key_to_local)
{
    const fs::path index_path = isa_dir / "index.tsv";
    CHECK(fs::exists(index_path));
    std::istringstream in(read_text(index_path));
    std::string header_line;
    CHECK(bool(std::getline(in, header_line)));
    const auto columns = split_tabs(header_line);
    CHECK(columns.size() >= 15);
    CHECK(columns[0] == "key" && columns[1] == "label" && columns[2] == "local");

    std::string line;
    size_t rows = 0;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        const auto fields = split_tabs(line);
        CHECK(fields.size() == columns.size());
        const std::string& key = fields[0];
        const std::string& label = fields[1];
        const std::string& local = fields[2];
        CHECK(is_hex16(key));
        CHECK(!label.empty());
        CHECK(out_keys.insert(key).second);
        key_to_local[key] = local;
        ++rows;

        const fs::path isa_path = isa_dir / (key + ".isa");
        const fs::path stats_path = isa_dir / (key + ".stats");
        CHECK(fs::exists(isa_path) && fs::file_size(isa_path) > 0);
        CHECK(fs::exists(stats_path) && fs::file_size(stats_path) > 0);

        const std::string isa = read_text(isa_path);
        CHECK(isa.find("; direct-isa key=" + key) != std::string::npos);
        CHECK(isa.find("; CL prog ") != std::string::npos);
        CHECK(isa.find("max_waves") != std::string::npos);
        CHECK(isa.find("end") != std::string::npos);

        const std::string stats = read_text(stats_path);
        for (const char* req : {"key=" , "label=", "local=", "instrs=", "nops=", "ss=", "sy=",
                                "sstall=", "systall=", "full_regs=", "half_regs=", "max_waves=",
                                "constlen=", "branchstack=", "ir3_api_wavesize=",
                                "ir3_push_ubo_with_preamble=", "passes="})
            CHECK(stats.find(req) != std::string::npos);
        CHECK(stats.find("key=" + key + "\n") != std::string::npos);
        CHECK(stats.find("local=" + local + "\n") != std::string::npos);
    }
    CHECK(rows >= 2);
}

std::set<std::string> parse_timing_keys(const fs::path& timing_path)
{
    CHECK(fs::exists(timing_path));
    std::istringstream in(read_text(timing_path));
    std::string summary, columns, line;
    CHECK(bool(std::getline(in, summary)));
    CHECK(summary.rfind("direct-gpu-timing\t", 0) == 0);
    CHECK(bool(std::getline(in, columns)));
    CHECK(columns.rfind("shader_hash\t", 0) == 0);
    std::set<std::string> keys;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        const auto fields = split_tabs(line);
        CHECK(!fields.empty() && is_hex16(fields[0]));
        keys.insert(fields[0]);
    }
    return keys;
}

void maybe_run_cffdump(const fs::path& rd_path)
{
    const char* cffdump = std::getenv("PIANO_DIRECT_CFFDUMP");
    if (!cffdump || !*cffdump || !fs::exists(cffdump))
        return;
    std::string out;
    const int rc = spawn_self(cffdump, {"--no-color", "--no-pager", rd_path.string()}, {}, {}, &out);
    CHECK(rc == 0);
    CHECK(out.find("corrupt file") == std::string::npos);
    CHECK(out.find("chip_id: 0x44050001") != std::string::npos);
    CHECK(out.find("CP_EXEC_CS") != std::string::npos);
}

void orchestrate(const char* exe, const fs::path& metallib_path, const fs::path& spv_path)
{
    char tmpl[] = "/tmp/piano-capture-hooks-XXXXXX";
    char* root_cstr = mkdtemp(tmpl);
    CHECK(root_cstr != nullptr);
    const fs::path root(root_cstr);
    struct Cleanup {
        fs::path path;
        ~Cleanup()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } cleanup{root};

    const std::set<std::string> clean_env{
        "PIANO_DIRECT_DUMP_ISA", "PIANO_DIRECT_RD_DUMP", "PIANO_DIRECT_RD_DUMP_MAX_MB",
        "PIANO_DIRECT_GPU_TIMING", "PIANO_DIRECT_GPU_TIMING_OUT",
        "PIANO_DIRECT_SHADER_CACHE", "PIANO_DIRECT_SHADER_CACHE_DIR",
    };

    // 1. Unset env = no files, no extra allocation on hot path.
    const fs::path unset_dir = root / "unset";
    fs::create_directories(unset_dir);
    std::string unset_out, empty_out;
    CHECK(spawn_self(exe, {"child-unset", metallib_path.string(), unset_dir.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"}}, clean_env, &unset_out) == 0);
    CHECK(spawn_self(exe, {"child-unset", metallib_path.string(), unset_dir.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_DUMP_ISA", ""},
                      {"PIANO_DIRECT_RD_DUMP", ""}}, clean_env, &empty_out) == 0);
    CHECK(!unset_out.empty() && unset_out == empty_out);
    CHECK(list_files(unset_dir).empty());

    // 2. Capture ISA + RD + GPU timing together, verify two variants and 3-way key join.
    const fs::path isa_dir = root / "isa";
    const fs::path rd_dir = root / "rd";
    const fs::path timing_path = root / "timing.tsv";
    const fs::path capture_meta = root / "capture.meta";
    CHECK(spawn_self(exe, {"child-capture", metallib_path.string(), spv_path.string(), capture_meta.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_DUMP_ISA", isa_dir.string()},
                      {"PIANO_DIRECT_RD_DUMP", rd_dir.string()},
                      {"PIANO_DIRECT_GPU_TIMING", "2"},
                      {"PIANO_DIRECT_GPU_TIMING_OUT", timing_path.string()}},
                     clean_env) == 0);

    std::set<std::string> isa_keys;
    std::map<std::string, std::string> key_to_local;
    verify_index_and_isa(isa_dir, isa_keys, key_to_local);

    // Must contain both 64x1x1 and 16x1x1 local-size variants with distinct keys.
    bool saw_64 = false, saw_16 = false;
    for (const auto& [k, local] : key_to_local) {
        if (local == "64x1x1")
            saw_64 = true;
        if (local == "16x1x1")
            saw_16 = true;
    }
    CHECK(saw_64 && saw_16);

    const auto timing_keys = parse_timing_keys(timing_path);
    CHECK(timing_keys.size() >= 3); // regional 64x1x1, regional 16x1x1, logical SPIR-V 64x1x1
    for (const auto& tk : timing_keys)
        CHECK(isa_keys.contains(tk));

    long child_pid = 0;
    uint64_t a_iova = 0;
    {
        std::ifstream mf(capture_meta);
        mf >> child_pid >> std::hex >> a_iova;
        CHECK(child_pid > 0 && a_iova != 0);
    }
    const auto rd_files = list_files(rd_dir);
    CHECK(rd_files.size() == 2);
    const fs::path rd0_path = rd_dir / (std::to_string(child_pid) + "-00000.rd");
    const fs::path rd1_path = rd_dir / (std::to_string(child_pid) + "-00001.rd");
    CHECK(rd_files[0] == rd0_path && rd_files[1] == rd1_path);

    const ParsedRd rd0 = parse_rd_file(rd0_path);
    CHECK(rd0.has_chip_id && rd0.chip_id == PIANO_GPU_CHIP_ID);
    CHECK(rd0.cmd == "piano-direct");
    CHECK(rd0.test_marker.find("direct submit=0 ") == 0);
    CHECK(rd0.test_marker.find("dispatches=2 ") != std::string::npos);
    CHECK(rd0.cmdstreams.size() == 1);
    const DecodedIb ib0 = decode_rd_cmdstream(rd0, 0);
    CHECK(ib0.exec_cs == 2);
    CHECK(ib0.shader_bases.size() >= 2);
    // Input buffer A payload must be present verbatim in BUFFER_CONTENTS.
    const auto* a_buf = rd0.find_buffer(a_iova, 80 * sizeof(uint32_t));
    CHECK(a_buf != nullptr);
    uint32_t word0 = 0, word79 = 0;
    std::memcpy(&word0, a_buf->bytes.data() + size_t(a_iova - a_buf->iova), 4);
    std::memcpy(&word79, a_buf->bytes.data() + size_t(a_iova - a_buf->iova) + 79 * 4, 4);
    CHECK(word0 == 0x3f800000u && word79 == 0x3f800000u + 79u);
    // Verify RD marker keys join with ISA + timing keys.
    size_t matched_marker_keys = 0;
    for (const auto& tk : timing_keys)
        if (rd0.test_marker.find(tk) != std::string::npos)
            ++matched_marker_keys;
    CHECK(matched_marker_keys == 2);

    const ParsedRd rd1 = parse_rd_file(rd1_path);
    CHECK(rd1.has_chip_id && rd1.chip_id == PIANO_GPU_CHIP_ID);
    CHECK(rd1.cmdstreams.size() == 1);
    const DecodedIb ib1 = decode_rd_cmdstream(rd1, 0);
    CHECK(ib1.exec_cs == 1);
    maybe_run_cffdump(rd0_path);
    maybe_run_cffdump(rd1_path);

    CHECK(spawn_self(exe, {"child-chain", spv_path.string(), (root / "chain").string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_RD_DUMP", (root / "chain").string()}}, clean_env) == 0);

    const auto key_pos = rd1.test_marker.find("keys=");
    CHECK(key_pos != std::string::npos);
    const auto spv_key = rd1.test_marker.substr(key_pos + 5);
    CHECK(isa_keys.contains(spv_key));
    CHECK(spawn_self(exe, {"child-paths", (root / "paths").string(), spv_path.string(), spv_key},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"}, {"PIANO_DIRECT_DUMP_ISA", "captures"},
                      {"PIANO_DIRECT_RD_DUMP", "captures"}}, clean_env) == 0);

    const auto concurrent = root / "concurrent";
    CHECK(spawn_self(exe, {"child-concurrent", metallib_path.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_DUMP_ISA", (concurrent / "isa").string()},
                      {"PIANO_DIRECT_RD_DUMP", (concurrent / "rd").string()}}, clean_env) == 0);
    std::set<std::string> concurrent_keys;
    std::map<std::string, std::string> concurrent_locals;
    verify_index_and_isa(concurrent / "isa", concurrent_keys, concurrent_locals);
    const auto concurrent_files = list_files(concurrent / "rd");
    CHECK(concurrent_files.size() == 6);
    for (const auto& path : concurrent_files) {
        auto rd = parse_rd_file(path);
        CHECK(rd.cmdstreams.size() == 1 && decode_rd_cmdstream(rd, 0).exec_cs == 1);
        CHECK(concurrent_keys.contains(rd.test_marker.substr(rd.test_marker.find("keys=") + 5)));
    }

    // 3. RD size cap stops cleanly (1 MiB cap with 640 KiB incompressible submits -> 1 file, <= 1 MiB, valid IB2 preamble).
    const fs::path rd_cap_dir = root / "rd_cap";
    const fs::path cap_meta = root / "cap.meta";
    CHECK(spawn_self(exe, {"child-rd-cap", spv_path.string(), cap_meta.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_RD_DUMP", rd_cap_dir.string()},
                      {"PIANO_DIRECT_RD_DUMP_MAX_MB", "1"}},
                     clean_env) == 0);
    long cap_pid = 0;
    uint64_t cap_iova = 0;
    uint32_t cap_word0 = 0;
    {
        std::ifstream mf(cap_meta);
        mf >> cap_pid >> std::hex >> cap_iova >> cap_word0;
        CHECK(cap_pid > 0 && cap_iova != 0);
    }
    const auto cap_files = list_files(rd_cap_dir);
    CHECK(cap_files.size() == 1);
    CHECK(cap_files[0] == rd_cap_dir / (std::to_string(cap_pid) + "-00000.rd"));
    CHECK(fs::file_size(cap_files[0]) <= (1u << 20));
    const ParsedRd cap_rd = parse_rd_file(cap_files[0]);
    CHECK(cap_rd.has_chip_id && cap_rd.chip_id == PIANO_GPU_CHIP_ID);
    const DecodedIb cap_ib = decode_rd_cmdstream(cap_rd, 0);
    CHECK(cap_ib.exec_cs == 1 && cap_ib.indirect_ibs >= 1); // untimed primary calls preamble via CP_INDIRECT_BUFFER
    const auto* prng_buf = cap_rd.find_buffer(cap_iova, 640u * 1024u);
    CHECK(prng_buf != nullptr);
    uint32_t observed_word0 = 0;
    std::memcpy(&observed_word0, prng_buf->bytes.data() + size_t(cap_iova - prng_buf->iova), 4);
    CHECK(observed_word0 == cap_word0);
    maybe_run_cffdump(cap_files[0]);

    // 3b. Zero cap stops immediately without leaving any files.
    const fs::path rd_zero_dir = root / "rd_zero";
    const fs::path zero_meta = root / "zero.meta";
    CHECK(spawn_self(exe, {"child-rd-cap", spv_path.string(), zero_meta.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "0"},
                      {"PIANO_DIRECT_RD_DUMP", rd_zero_dir.string()},
                      {"PIANO_DIRECT_RD_DUMP_MAX_MB", "0"}},
                     clean_env) == 0);
    CHECK(list_files(rd_zero_dir).empty());

    // 4. Warm disk cache: ISA dump bypasses native hit, and a cached GPU-timing-only run still joins on <key>.
    const fs::path cache_dir = root / "cache";
    const fs::path warm_isa_dir = root / "warm_isa";
    const fs::path warm_timing = root / "warm_timing.tsv";
    CHECK(spawn_self(exe, {"child-warm", metallib_path.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "1"},
                      {"PIANO_DIRECT_SHADER_CACHE_DIR", cache_dir.string()}},
                     clean_env) == 0);
    CHECK(spawn_self(exe, {"child-warm", metallib_path.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "1"},
                      {"PIANO_DIRECT_SHADER_CACHE_DIR", cache_dir.string()},
                      {"PIANO_DIRECT_DUMP_ISA", warm_isa_dir.string()}},
                     clean_env) == 0);
    CHECK(spawn_self(exe, {"child-warm", metallib_path.string()},
                     {{"PIANO_DIRECT_SHADER_CACHE", "1"},
                      {"PIANO_DIRECT_SHADER_CACHE_DIR", cache_dir.string()},
                      {"PIANO_DIRECT_GPU_TIMING", "2"},
                      {"PIANO_DIRECT_GPU_TIMING_OUT", warm_timing.string()}},
                     clean_env) == 0);
    std::set<std::string> warm_isa_keys;
    std::map<std::string, std::string> warm_locals;
    verify_index_and_isa(warm_isa_dir, warm_isa_keys, warm_locals);
    const auto warm_timing_keys = parse_timing_keys(warm_timing);
    CHECK(warm_timing_keys.size() == 1);
    CHECK(warm_isa_keys.contains(*warm_timing_keys.begin()));
}

} // namespace

int main(int argc, char** argv)
{
    try {
        CHECK(argc >= 2);
        const std::string mode(argv[1]);
        if (mode == "orchestrate") {
            CHECK(argc == 4);
            orchestrate(argv[0], argv[2], argv[3]);
        } else if (mode == "child-unset") {
            CHECK(argc == 4);
            child_unset(argv[2], argv[3]);
        } else if (mode == "child-capture") {
            CHECK(argc == 5);
            child_capture(argv[2], argv[3], argv[4]);
        } else if (mode == "child-rd-cap") {
            CHECK(argc == 4);
            child_rd_cap(argv[2], argv[3]);
        } else if (mode == "child-chain") {
            CHECK(argc == 4);
            child_chain(argv[2], argv[3]);
        } else if (mode == "child-paths") {
            CHECK(argc == 5);
            child_paths(argv[2], argv[3], argv[4]);
        } else if (mode == "child-concurrent") {
            CHECK(argc == 3);
            child_concurrent(argv[2]);
        } else if (mode == "child-warm") {
            CHECK(argc == 3);
            child_warm_cache(argv[2]);
        } else {
            throw std::invalid_argument("unknown mode: " + mode);
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
