// SPDX-License-Identifier: MIT
#include "DirectPerfProfile.hpp"
#include "../RegisterPack.hpp"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <sys/stat.h>
#include <unistd.h>

// The Direct dylib carries this marker; tooling/k27/check-gpu-abi-match.py reports whether the kernel collection beside
// it answers NativeAdrenoMethodPerfCounters (piano-a830-perfctr) or the profile will stay off.
extern "C" __attribute__((used, visibility("default"))) const char piano_a830_perfctr_client_marker[] =
    "piano-a830-perfctr-client=1";

namespace piano::a830::render::perf {
namespace {

using a830::detail::Packet;
using a830::detail::read_packet;

constexpr uint64_t clock_frequency = 19'200'000;
constexpr uint64_t clock_mask = (uint64_t{1} << 48) - 1;
// Mesa tu_query_pool.cc: the timestamp read (CP_ALWAYS_ON_COUNTER, CNT 2, 64B) and the raw counter read (counter_reg_lo,
// 64B: one 64-bit value, "Number of registers/dwords copied is max(CNT, 1). With 64B it gets rounded" adreno_pm4.xml).
constexpr uint32_t clock_read = CP_REG_TO_MEM_0_REG(__CP_ALWAYS_ON_COUNTER<A8XX>({}).reg) | CP_REG_TO_MEM_0_CNT(2) |
                                CP_REG_TO_MEM_0_64B;
constexpr uint32_t counter_read(uint16_t reg) { return CP_REG_TO_MEM_0_REG(reg) | CP_REG_TO_MEM_0_64B; }
constexpr uint32_t accumulate = CP_MEM_TO_MEM_0_WAIT_FOR_MEM_WRITES | CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C;

void qword(std::vector<uint32_t>& out, uint64_t value)
{
    out.push_back(uint32_t(value));
    out.push_back(uint32_t(value >> 32));
}

// emit_counter_barrier (tu_query_pool.cc:606-614): WFI, then CP_BARRIER(1) on A8XX.
void barrier(std::vector<uint32_t>& out)
{
    out.insert(out.end(), {pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_BARRIER, 1), 1u});
}

void reads(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t base)
{
    out.insert(out.end(), {pm4_pkt7_hdr(CP_REG_TO_MEM, 3), clock_read});
    qword(out, base);
    for (size_t i = 0; i < registers.size(); ++i) {
        out.insert(out.end(), {pm4_pkt7_hdr(CP_REG_TO_MEM, 3), counter_read(registers[i])});
        qword(out, base + (i + 1) * sizeof(uint64_t));
    }
}

void emit_begin(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t samples, Site site)
{
    barrier(out);
    reads(out, registers, samples + begin_offset(site));
}

// emit_end_perf_query_raw (tu_query_pool.cc:1786-1845): barrier, end reads, barrier, result += end - begin, wait.
void emit_end(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t samples, Site site)
{
    barrier(out);
    reads(out, registers, samples + end_offset(site));
    barrier(out);
    for (size_t v = 0; v < registers.size() + 1; ++v) {
        const uint64_t at = v * sizeof(uint64_t);
        out.insert(out.end(), {pm4_pkt7_hdr(CP_MEM_TO_MEM, 9), accumulate});
        qword(out, samples + sum_offset(site) + at);
        qword(out, samples + sum_offset(site) + at);
        qword(out, samples + end_offset(site) + at);
        qword(out, samples + begin_offset(site) + at);
    }
    out.push_back(pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0));
}

uint64_t address(std::span<const uint32_t> words) { return words[0] | (uint64_t(words[1]) << 32); }

// The target a packet calls, if any: 1 rendering, 2 binning.
int target(const Packet& p, uint64_t render_ib, uint64_t binning_ib)
{
    if (p.register_write || p.id != CP_INDIRECT_BUFFER || p.payload.size() != 3)
        return 0;
    const auto at = address(p.payload);
    if (render_ib && at == render_ib)
        return 1;
    if (binning_ib && at == binning_ib)
        return 2;
    return 0;
}

// The end of a conditional body that starts after this packet, or 0.
size_t conditional_body(const Packet& p)
{
    if (p.register_write)
        return 0;
    if (p.id == CP_COND_REG_EXEC && p.payload.size() == 2)
        return p.payload[1];
    if (p.id == CP_COND_EXEC && p.payload.size() == 6)
        return p.payload[5];
    return 0;
}

bool writes_samples(const Packet& p, uint64_t samples)
{
    if (p.register_write)
        return false;
    if (p.id == CP_REG_TO_MEM && p.payload.size() == 3) {
        const auto at = address(p.payload.subspan(1));
        return at >= samples && at < samples + sample_bytes;
    }
    return false;
}

} // namespace

const char* refusal_name(Refusal r)
{
    switch (r) {
    case Refusal::none: return "none";
    case Refusal::no_call: return "no_call";
    case Refusal::conditional: return "conditional";
    case Refusal::nested: return "nested";
    case Refusal::too_large: return "too_large";
    case Refusal::malformed: return "malformed";
    }
    return "?";
}

size_t Insertions::shift(size_t offset, bool range_end) const
{
    size_t added = 0;
    for (const auto& [where, count] : at)
        if (where < offset || (where == offset && !range_end))
            added += count;
    return added;
}

Refusal instrument(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
                   std::span<const uint16_t> registers, size_t max_words, std::vector<uint32_t>& out, Wraps& wraps,
                   Insertions* insertions)
{
    out.clear();
    wraps = {};
    if (insertions)
        insertions->at.clear();
    if (registers.empty() || registers.size() > max_counters || !render_ib)
        return Refusal::malformed;
    // First pass: find the calls and refuse what a bracket would break.
    struct Call { size_t at, words; Site site; };
    std::vector<Call> calls;
    std::vector<size_t> bodies;   // ends of the open conditional bodies
    auto rest = words;
    Packet p{};
    while (!rest.empty()) {
        const size_t at = size_t(rest.data() - words.data());
        while (!bodies.empty() && bodies.back() <= at)
            bodies.pop_back();
        if (!read_packet(rest, p))
            return Refusal::malformed;
        const size_t next = size_t(rest.data() - words.data());
        if (writes_samples(p, samples) ||
            (!p.register_write && p.id == CP_REG_TO_MEM && p.payload.size() == 3 &&
             p.payload[0] == counter_read(registers[0])))
            return Refusal::nested;
        if (const int t = target(p, render_ib, binning_ib)) {
            if (!bodies.empty())
                return Refusal::conditional;
            calls.push_back({at, next - at, t == 1 ? Site::rendering : Site::binning});
        }
        if (const size_t body = conditional_body(p))
            bodies.push_back(next + body);
    }
    if (calls.empty())
        return Refusal::no_call;
    const size_t n = registers.size();
    const size_t total = words.size() + calls.size() * (begin_words(n) + end_words(n));
    if (total > max_words)
        return Refusal::too_large;
    out.reserve(total);
    size_t copied = 0;
    for (const auto& call : calls) {
        out.insert(out.end(), words.begin() + std::ptrdiff_t(copied), words.begin() + std::ptrdiff_t(call.at));
        emit_begin(out, registers, samples, call.site);
        out.insert(out.end(), words.begin() + std::ptrdiff_t(call.at),
                   words.begin() + std::ptrdiff_t(call.at + call.words));
        emit_end(out, registers, samples, call.site);
        copied = call.at + call.words;
        ++(call.site == Site::rendering ? wraps.rendering : wraps.binning);
        if (insertions) {
            insertions->at.push_back({call.at, begin_words(n)});
            insertions->at.push_back({call.at + call.words, end_words(n)});
        }
    }
    out.insert(out.end(), words.begin() + std::ptrdiff_t(copied), words.end());
    return Refusal::none;
}

Shape parse(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
            std::span<const uint16_t> registers)
{
    Shape shape;
    std::array<std::vector<uint32_t>, 2> begins, ends;
    for (const auto site : {Site::binning, Site::rendering}) {
        emit_begin(begins[size_t(site)], registers, samples, site);
        emit_end(ends[size_t(site)], registers, samples, site);
    }
    const auto matches = [&](size_t at, const std::vector<uint32_t>& expected) {
        return at + expected.size() <= words.size() &&
               std::equal(expected.begin(), expected.end(), words.begin() + std::ptrdiff_t(at));
    };
    const auto fail = [&](const std::string& why, size_t at) {
        shape.error = why + " at word " + std::to_string(at);
        return shape;
    };
    enum class State { outside, begun, called } state = State::outside;
    Site open = Site::rendering;
    size_t at = 0;
    while (at < words.size()) {
        bool matched = false;
        for (const auto site : {Site::binning, Site::rendering}) {
            if (matches(at, begins[size_t(site)])) {
                if (state != State::outside)
                    return fail(state == State::begun ? "nested bracket" : "missing end", at);
                state = State::begun;
                open = site;
                at += begins[size_t(site)].size();
                matched = true;
                break;
            }
            if (matches(at, ends[size_t(site)])) {
                if (state != State::called || open != site)
                    return fail(state == State::outside ? "end without begin" : "end without its call", at);
                state = State::outside;
                ++(site == Site::rendering ? shape.wraps.rendering : shape.wraps.binning);
                at += ends[size_t(site)].size();
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        auto rest = words.subspan(at);
        Packet p{};
        if (!read_packet(rest, p))
            return fail("unreadable packet", at);
        const size_t next = size_t(rest.data() - words.data());
        if (writes_samples(p, samples))
            return fail("partial bracket", at);
        if (const int t = target(p, render_ib, binning_ib)) {
            const Site site = t == 1 ? Site::rendering : Site::binning;
            if (state == State::outside)
                return fail("call without a bracket", at);
            if (state == State::called)
                return fail("missing end", at);
            if (site != open)
                return fail("bracket of the other site", at);
            state = State::called;
        } else if (state == State::begun) {
            return fail("bracket without its call", at);
        } else if (state == State::called) {
            return fail("missing end", at);
        }
        shape.plain.insert(shape.plain.end(), words.begin() + std::ptrdiff_t(at), words.begin() + std::ptrdiff_t(next));
        at = next;
    }
    if (state != State::outside)
        return fail("missing end", at);
    return shape;
}

Refusal instrument_draws(std::vector<uint32_t>& ib, std::span<const DrawWords> draws, uint64_t samples,
                         std::span<const uint16_t> registers, size_t max_words, Insertions* insertions)
{
    if (insertions)
        insertions->at.clear();
    if (draws.empty())
        return Refusal::no_call;
    if (registers.empty() || registers.size() > max_counters)
        return Refusal::malformed;
    // Every boundary must start a packet outside any conditional body: a bracket there changes no skip count.
    std::vector<size_t> boundaries;
    for (const auto& d : draws) {
        if (d.begin >= d.end || d.end > ib.size() || (!boundaries.empty() && d.begin < boundaries.back()))
            return Refusal::malformed;
        boundaries.push_back(d.begin);
        boundaries.push_back(d.end);
    }
    std::vector<size_t> bodies;
    size_t next_boundary = 0;
    auto rest = std::span<const uint32_t>(ib);
    Packet p{};
    const auto check = [&](size_t at) {
        if (next_boundary < boundaries.size() && boundaries[next_boundary] < at)
            return Refusal::malformed;   // a boundary fell inside the previous packet
        while (next_boundary < boundaries.size() && boundaries[next_boundary] == at) {
            if (!bodies.empty())
                return Refusal::conditional;
            ++next_boundary;
        }
        return Refusal::none;
    };
    while (!rest.empty()) {
        const size_t at = size_t(rest.data() - ib.data());
        while (!bodies.empty() && bodies.back() <= at)
            bodies.pop_back();
        if (const auto r = check(at); r != Refusal::none)
            return r;
        if (!read_packet(rest, p))
            return Refusal::malformed;
        const size_t next = size_t(rest.data() - ib.data());
        if (const size_t body = conditional_body(p))
            bodies.push_back(next + body);
    }
    while (!bodies.empty() && bodies.back() <= ib.size())
        bodies.pop_back();
    if (const auto r = check(ib.size()); r != Refusal::none)
        return r;
    if (next_boundary != boundaries.size())
        return Refusal::malformed;
    const size_t n = registers.size();
    const size_t total = ib.size() + draws.size() * (begin_words(n) + end_words(n));
    if (total > max_words)
        return Refusal::too_large;
    std::vector<uint32_t> out;
    out.reserve(total);
    size_t copied = 0;
    for (size_t i = 0; i < draws.size(); ++i) {
        const uint64_t base = samples + i * site_bytes;   // this draw's begin/end/sum, laid out as one site
        out.insert(out.end(), ib.begin() + std::ptrdiff_t(copied), ib.begin() + std::ptrdiff_t(draws[i].begin));
        emit_begin(out, registers, base, Site::binning);
        out.insert(out.end(), ib.begin() + std::ptrdiff_t(draws[i].begin), ib.begin() + std::ptrdiff_t(draws[i].end));
        emit_end(out, registers, base, Site::binning);
        copied = draws[i].end;
        if (insertions) {
            insertions->at.push_back({draws[i].begin, begin_words(n)});
            insertions->at.push_back({draws[i].end, end_words(n)});
        }
    }
    out.insert(out.end(), ib.begin() + std::ptrdiff_t(copied), ib.end());
    ib = std::move(out);
    return Refusal::none;
}

DrawSyncs count_syncs(std::span<const uint32_t> words)
{
    DrawSyncs out;
    Packet p{};
    while (!words.empty() && read_packet(words, p)) {
        if (p.register_write)
            continue;
        const auto bump = [](uint16_t& v) { v = uint16_t(std::min<uint32_t>(v + 1u, UINT16_MAX)); };
        switch (p.id) {
        case CP_WAIT_FOR_IDLE: bump(out.wfi); break;
        case CP_WAIT_FOR_ME: bump(out.wait_for_me); break;
        case CP_WAIT_MEM_WRITES: bump(out.wait_mem_writes); break;
        case CP_EVENT_WRITE7: bump(out.events); break;
        case CP_MEMCPY: case CP_MEM_TO_MEM: bump(out.memcpy); break;
        default: break;
        }
    }
    return out;
}

const CounterSet* find_set(std::string_view name) noexcept
{
    for (const auto& set : counter_sets)
        if (name == set.name)
            return &set;
    return nullptr;
}

std::array<uint64_t, max_values> sums(const std::byte* site)
{
    std::array<uint64_t, max_values> out{};
    std::memcpy(out.data(), site + 2 * max_values * sizeof(uint64_t), sizeof(out));
    out[0] &= clock_mask;
    return out;
}

std::array<uint64_t, max_values> sums(const std::byte* cpu, Site site)
{
    return sums(cpu + begin_offset(site));
}

namespace {

// Full: " p.us=.. p.name=v ..."; compact: " p=us,v,v,..." in the set's order.
void append_site(std::string& line, const char* prefix, const CounterSet& set, std::span<const uint64_t> v,
                 bool compact)
{
    char text[64];
    std::snprintf(text, sizeof(text), compact ? " %s=%.1f" : " %s.us=%.1f", prefix,
                  double(v[0]) * 1e6 / clock_frequency);
    line += text;
    for (size_t i = 0; i < set.counters.size(); ++i) {
        if (compact)
            std::snprintf(text, sizeof(text), ",%" PRIu64, v[i + 1]);
        else
            std::snprintf(text, sizeof(text), " %s.%s=%" PRIu64, prefix, set.counters[i].name, v[i + 1]);
        line += text;
    }
}

} // namespace

std::string format_line(const Sample& sample, const CounterSet& set, std::span<const uint64_t> binning,
                        std::span<const uint64_t> rendering, uint64_t chunk_ticks, double t_ms, uint64_t fence,
                        bool compact)
{
    char head[320];
    const auto& info = sample.info;
    std::snprintf(head, sizeof(head),
                  compact ? "p %" PRIu64 " t=%.1f m=%s s=%ux%u d=%u ti=%u ft=%u ib=%u c=b%u/r%u cu=%.1f fe=%" PRIu64
                          : "pass %" PRIu64 " t_ms=%.1f mode=%s size=%ux%u draws=%u tiles=%u first_tile=%u ibs=%u "
                            "calls=b%u/r%u chunk_us=%.1f fence=%" PRIu64,
                  sample.pass, t_ms, info.mode, info.width, info.height, info.draws, info.tiles, info.first_tile,
                  info.ibs, sample.wraps.binning, sample.wraps.rendering, double(chunk_ticks) * 1e6 / clock_frequency,
                  fence);
    std::string line = head;
    line += compact ? " f=" : " fs=";
    line += info.fragments.empty() ? "none" : info.fragments;
    if (!info.variants.empty()) {
        line += compact ? " v=" : " fsv=";
        line += info.variants;
    }
    if (sample.wraps.binning)
        append_site(line, "b", set, binning, compact);
    if (sample.wraps.rendering)
        append_site(line, "r", set, rendering, compact);
    return line;
}

std::string format_draws(const Sample& sample, const CounterSet& set)
{
    static constexpr const char* primitives[] = {"point", "line", "linestrip", "tri", "tristrip"};
    std::string out;
    for (size_t i = 0; i < sample.info.draw_facts.size(); ++i) {
        const auto& d = sample.info.draw_facts[i];
        char text[384];
        std::snprintf(text, sizeof(text),
                      "draw %" PRIu64 " %zu fsv=%012" PRIx64 " prim=%s index=%u indirect=%u vertices=%u instances=%u "
                      "blend=%u fbf=%u params=%u depth_test=%u depth_write=%u samples=%u words=%u wfi=%u "
                      "wait_for_me=%u wait_mem_writes=%u events=%u memcpy=%u\n",
                      sample.pass, i, d.fsv, d.primitive < 5 ? primitives[d.primitive] : "?", unsigned(d.index_type),
                      unsigned(d.indirect), d.vertices, d.instances, unsigned(d.blend), unsigned(d.fbf),
                      unsigned(d.params), unsigned(d.depth_test), unsigned(d.depth_write), d.samples, d.words,
                      d.syncs.wfi, d.syncs.wait_for_me, d.syncs.wait_mem_writes, d.syncs.events, d.syncs.memcpy);
        out += text;
        if (sample.draw_cpu) {
            const auto v = sums(sample.draw_cpu + i * site_bytes);
            std::string line = "drawc " + std::to_string(sample.pass) + " " + std::to_string(i);
            append_site(line, "r", set, v, true);
            out += line;
            out += '\n';
        }
    }
    if (!out.empty())
        out.pop_back();
    return out;
}

std::string format_variant(uint64_t id, const VariantStats& v)
{
    char text[512];
    std::snprintf(text, sizeof(text),
                  "fsv %012" PRIx64 " name=%s instrs=%u nops=%u preamble=%u mov=%u cov=%u cat=%u,%u,%u,%u,%u,%u,%u,%u "
                  "loops=%u ss=%u sy=%u sstall=%u systall=%u full_regs=%u half_regs=%u max_waves=%u wave=%u "
                  "constlen=%u branchstack=%u private_bytes=%" PRIu64 " discard=%u",
                  id, v.name.empty() ? "none" : v.name.c_str(), v.instrs, v.nops, v.preamble, v.mov, v.cov, v.cat[0],
                  v.cat[1], v.cat[2], v.cat[3], v.cat[4], v.cat[5], v.cat[6], v.cat[7], v.loops, v.ss, v.sy, v.sstall,
                  v.systall, v.full_regs, v.half_regs, v.max_waves, v.wave, v.constlen, v.branchstack,
                  v.private_bytes, unsigned(v.discard));
    return text;
}

namespace {

constexpr uint64_t gate_active = 1, gate_off = UINT64_MAX;
constexpr unsigned default_seconds = 20, max_seconds = 600;
constexpr uint64_t default_bytes = 8ull << 20, max_bytes = 64ull << 20;
constexpr uint64_t reserve_bytes = 1024;   // the summary and end lines always fit under the cap
constexpr size_t flush_bytes = 16 * 1024;

[[clang::no_destroy]] std::atomic<Profiler*> g_current{nullptr};
std::atomic<uint64_t> g_gate{2};   // next poll (mach ticks), gate_active, or gate_off

os_log_t log_handle()
{
    static os_log_t handle = os_log_create("com.unixnu.piano.direct", "gpu-profile");
    return handle;
}

// A set is reserved in kernel-sized calls of at most NativeAdrenoAbiPerfMaxEntries.
constexpr size_t per_call = NativeAdrenoAbiPerfMaxEntries;
static_assert(max_counters == 2 * per_call);
constexpr bool sets_fit()
{
    for (const auto& set : counter_sets)
        if (set.counters.empty() || set.counters.size() > max_counters ||
            std::string_view(set.counters.back().name) != "cp_always")
            return false;
    return true;
}
static_assert(sets_fit(), "every set fits two kernel calls and ends with the GPU clock");

// The value of key= in the trigger text: [A-Za-z0-9_.-], at most size - 1 characters; empty when absent.
void trigger_value(const char* text, const char* key, char* out, size_t size)
{
    out[0] = 0;
    const size_t len = std::strlen(key);
    for (const char* at = text; (at = std::strstr(at, key)); at += len) {
        if (at != text && !std::isspace(static_cast<unsigned char>(at[-1])))
            continue;   // "xset=" is not "set="
        size_t n = 0;
        for (at += len; n + 1 < size && (std::isalnum(static_cast<unsigned char>(*at)) || *at == '_' || *at == '-' ||
                                        *at == '.');
             ++at)
            out[n++] = *at;
        out[n] = 0;
        return;
    }
}

} // namespace

Profiler& Profiler::shared() noexcept
{
    if (auto* current = g_current.load(std::memory_order_acquire))
        return *current;
    [[clang::no_destroy]] static Profiler profiler(getprogname(), nullptr);
    Profiler* expected = nullptr;
    g_current.compare_exchange_strong(expected, &profiler, std::memory_order_acq_rel);
    return *g_current.load(std::memory_order_acquire);
}

Profiler::Profiler(const char* program, const char* directory, uid_t owner) noexcept : owner_(owner)
{
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    second_ = uint64_t(1'000'000'000) * timebase.denom / std::max(timebase.numer, 1u);
    size_t n = 0;
    for (const char* p = program && *program ? program : "unknown"; *p && n + 1 < sizeof(program_); ++p, ++n)
        program_[n] = std::isalnum(static_cast<unsigned char>(*p)) || *p == '-' || *p == '_' || *p == '.' ? *p : '_';
    std::snprintf(trigger_, sizeof(trigger_), "piano-gpu-profile.%s", program_);
    const char* env = directory ? directory : std::getenv("TMPDIR");
    if (env && env[0] == '/')
        std::snprintf(directory_, sizeof(directory_), "%s", env);
    else if (confstr(_CS_DARWIN_USER_TEMP_DIR, directory_, sizeof(directory_)) == 0)
        directory_[0] = 0;
    for (size_t len = std::strlen(directory_); len > 1 && directory_[len - 1] == '/'; --len)
        directory_[len - 1] = 0;
}

Profiler::~Profiler()
{
    stop("exit");
    if (dir_fd_ >= 0)
        close(dir_fd_);
}

Profiler::Scope::Scope(Profiler& profiler) noexcept
    : previous_(g_current.exchange(&profiler, std::memory_order_acq_rel))
{
    g_gate.store(2, std::memory_order_relaxed);
}

Profiler::Scope::~Scope()
{
    g_current.store(previous_, std::memory_order_release);
    g_gate.store(2, std::memory_order_relaxed);
}

bool Profiler::gate() noexcept
{
    // Several calls per render pass against a one-second poll: the approximate clock (a commpage read, a few milliseconds behind)
    // does. The exact one enters the kernel on a machine whose counter user space cannot read.
    const uint64_t g = g_gate.load(std::memory_order_relaxed);
    return g == gate_active || (g != gate_off && mach_approximate_time() >= g);
}

bool Profiler::active(const std::shared_ptr<Transport>& transport) noexcept
{
    std::lock_guard locked(lock_);
    try {
        const uint64_t now = mach_absolute_time();
        if (capturing_ && now >= end_)
            close_locked("time");
        if (capturing_) {
            summary_locked(now, false);
            if (now >= next_poll_) {
                next_poll_ = now + second_;
                flush_locked();
            }
            return transport_.lock() == transport;
        }
        if (now < next_poll_) {
            g_gate.store(next_poll_, std::memory_order_relaxed);
            return false;
        }
        poll_locked(transport, now);
        return capturing_ && transport_.lock() == transport;
    } catch (...) {
        close_locked("error");
        return false;
    }
}

void Profiler::poll_locked(const std::shared_ptr<Transport>& transport, uint64_t now)
{
    next_poll_ = now + second_;
    g_gate.store(next_poll_, std::memory_order_relaxed);
    if (dir_fd_ < 0) {
        if (directory_failed_) {
            g_gate.store(gate_off, std::memory_order_relaxed);
            return;
        }
        const int fd = directory_[0] ? open(directory_, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
        struct stat st {};
        const bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
                        (st.st_uid == geteuid() || st.st_uid == 0) && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
        if (!ok) {
            if (fd >= 0)
                close(fd);
            directory_failed_ = true;
            g_gate.store(gate_off, std::memory_order_relaxed);
            os_log(log_handle(), "gpu-profile: off: %{public}s is not a directory only root or this user can write",
                   directory_[0] ? directory_ : "(no temporary directory)");
            return;
        }
        dir_fd_ = fd;
        os_log(log_handle(), "gpu-profile: trigger %{public}s/%{public}s (root-owned, token=...)", directory_, trigger_);
    }
    const int fd = openat(dir_fd_, trigger_, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT && errno != open_errno_)
            os_log(log_handle(), "gpu-profile: ignored %{public}s: cannot open it (errno %d; a symlink, or not "
                                 "readable for this user: create it mode 0644)", trigger_, errno);
        open_errno_ = errno == ENOENT ? 0 : errno;
        return;
    }
    open_errno_ = 0;
    struct stat st {};
    char text[256] = {};
    const bool regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    const uint64_t key = uint64_t(st.st_ino) ^ (uint64_t(st.st_mtimespec.tv_sec) << 32) ^
                         uint64_t(st.st_mtimespec.tv_nsec) ^ (uint64_t(st.st_size) << 48);
    if (regular && key == seen_key_) {
        close(fd);
        return;   // judged already: one look per trigger change
    }
    seen_key_ = key;
    const bool trusted = regular && st.st_uid == owner_ && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
    const ssize_t got = trusted ? read(fd, text, sizeof(text) - 1) : -1;
    close(fd);
    if (!trusted) {
        os_log(log_handle(), "gpu-profile: ignored %{public}s: not a regular root-owned file", trigger_);
        return;
    }
    text[got > 0 ? got : 0] = 0;
    char token[33] = {};
    if (const char* t = std::strstr(text, "token=")) {
        size_t n = 0;
        for (t += 6; n + 1 < sizeof(token) && (std::isalnum(static_cast<unsigned char>(*t)) || *t == '_' || *t == '-'); ++t)
            token[n++] = *t;
    }
    if (!token[0]) {
        os_log(log_handle(), "gpu-profile: ignored %{public}s: no token=", trigger_);
        return;
    }
    if (std::strcmp(token, used_token_) == 0)
        return;   // this token's capture is done
    std::memcpy(used_token_, token, sizeof(token));
    unsigned seconds = default_seconds;
    uint64_t cap = default_bytes;
    if (const char* s = std::strstr(text, "seconds="))
        seconds = unsigned(std::clamp(std::atol(s + 8), 1L, long(max_seconds)));
    if (const char* m = std::strstr(text, "max_mb="))
        cap = uint64_t(std::clamp(std::atol(m + 7), 1L, long(max_bytes >> 20))) << 20;
    char set_name[16], format[16], brackets[16];
    trigger_value(text, "set=", set_name, sizeof(set_name));
    trigger_value(text, "format=", format, sizeof(format));
    trigger_value(text, "brackets=", brackets, sizeof(brackets));
    const CounterSet* set = set_name[0] ? find_set(set_name) : &counter_sets[0];
    const bool known_format = !format[0] || !std::strcmp(format, "full") || !std::strcmp(format, "compact");
    const bool known_brackets = !brackets[0] || !std::strcmp(brackets, "pass") || !std::strcmp(brackets, "draw");
    if (!set || !known_format || !known_brackets) {
        os_log(log_handle(), "gpu-profile: ignored token %{public}s: unknown %{public}s", token,
               !set ? "set= (work, sp, ras, cp)" : !known_format ? "format= (full, compact)" : "brackets= (pass, draw)");
        return;
    }
    set_ = set;
    compact_ = !std::strcmp(format, "compact");
    trigger_value(text, "draws=", draws_, sizeof(draws_));
    brackets_ = draws_[0] && !std::strcmp(brackets, "draw");
    std::snprintf(name_, sizeof(name_), "%s.%s.txt", trigger_, token);
    fd_ = openat(dir_fd_, name_, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    struct stat out {};
    if (fd_ >= 0 && (fstat(fd_, &out) != 0 || !S_ISREG(out.st_mode))) {
        close(fd_);
        fd_ = -1;
    }
    if (fd_ < 0) {
        os_log(log_handle(), "gpu-profile: no capture for token %{public}s: %{public}s (errno %d)", token,
               errno == EEXIST ? "its file exists (token used)" : "cannot create the file", errno);
        return;
    }
    cap_ = cap;
    bytes_ = 0;
    buffer_.clear();
    if (!reserve_locked(*transport, token)) {
        close(fd_);
        fd_ = -1;
        return;
    }
    transport_ = transport;
    start_ = now;
    end_ = now + seconds * second_;
    next_summary_ = now + 10 * second_;
    ++capture_;
    passes_ = lines_ = gpu_ticks_ = late_ = lost_ = dropped_ = window_passes_ = window_ticks_ = frames_ = 0;
    variants_.clear();
    std::fill(std::begin(skipped_), std::end(skipped_), 0);
    std::string header = "gpuprof 2 program=" + std::string(program_) + " token=" + token + " set=" + set_->name +
                         " format=" + (compact_ ? "compact" : "full") + " draws=" + (draws_[0] ? draws_ : "none") +
                         " brackets=" + (brackets_ ? "draw" : "pass") +
                         " seconds=" + std::to_string(seconds) + " max_bytes=" + std::to_string(cap) +
                         " generation=" + std::to_string(generation_) + " reapplies=" + std::to_string(reapplies_) +
                         " deferred=" + std::to_string(deferred_) + " counters=";
    const auto counters = set_->counters;
    for (size_t i = 0; i < counters.size(); ++i) {
        char text[64];
        std::snprintf(text, sizeof(text), "%s%s:%u:%u:0x%x", i ? "," : "", counters[i].name, counters[i].group,
                      counters[i].countable, registers_[i]);
        header += text;
    }
    line_locked(header);
    capturing_ = true;
    g_gate.store(gate_active, std::memory_order_relaxed);
    if (!exit_hook_) {
        exit_hook_ = true;
        std::atexit([] { Profiler::shared().stop("exit"); });
    }
    os_log(log_handle(), "gpu-profile: start %{public}s/%{public}s seconds=%u max_bytes=%llu", directory_, name_,
           seconds, (unsigned long long)cap);
}

bool Profiler::reserve_locked(Transport& transport, const char* token)
{
    const auto counters = set_->counters;
    NativeAdrenoAbiPerfCountersReply reply{};
    const auto call = [&](size_t first, size_t count, uint32_t op) {
        NativeAdrenoAbiPerfCounters request{};
        request.op = op;
        request.count = uint32_t(count);
        for (size_t i = 0; i < count; ++i)
            request.entries[i] = {counters[first + i].group, counters[first + i].countable};
        reply = {};
        return transport.request(NativeAdrenoMethodPerfCounters, request, reply);
    };
    const auto refuse = [&](const char* what, IOReturn status, size_t first) {
        std::string text = "gpuprof 2 program=" + std::string(program_) + " token=" + token + " set=" + set_->name +
                           " status=" + what;
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%x", status);
        text += " ioreturn=";
        text += hex;
        if (status == kIOReturnSuccess || status == kIOReturnNotPermitted || status == kIOReturnBusy ||
            status == kIOReturnBadArgument)
            for (size_t i = 0; i < std::min<size_t>(reply.count, NativeAdrenoAbiPerfMaxEntries); ++i)
                if (reply.slots[i].status && first + i < counters.size())
                    text += " refused=" + std::string(counters[first + i].name) + ":" +
                            std::to_string(reply.slots[i].status);
        line_locked(text);
        flush_locked();
        os_log(log_handle(), "gpu-profile: no capture for token %{public}s: %{public}s (0x%x)", token, what, status);
        return false;
    };
    const auto granted = [&](size_t first, size_t count) {
        if (reply.count != count)
            return false;
        for (size_t i = 0; i < count; ++i) {
            const auto& slot = reply.slots[i];
            if (slot.status || !slot.lo || slot.hi != slot.lo + 1)
                return false;
            registers_[first + i] = slot.lo;
        }
        return true;
    };
    if (unsupported_)
        return refuse("unsupported", kIOReturnUnsupported, 0);   // said by an earlier call on this process
    for (size_t first = 0; first < counters.size(); first += per_call) {
        const size_t count = std::min(per_call, counters.size() - first);
        const auto status = call(first, count, NativeAdrenoPerfGet);
        if (status == kIOReturnUnsupported && first == 0) {
            unsupported_ = true;   // an older kernel: the method does not exist on this connection
            return refuse("unsupported", status, 0);
        }
        if (status != kIOReturnSuccess || !granted(first, count)) {
            const auto refused = reply;
            if (status == kIOReturnSuccess)
                call(first, count, NativeAdrenoPerfPut);
            for (size_t earlier = 0; earlier < first; earlier += per_call)
                call(earlier, std::min(per_call, counters.size() - earlier), NativeAdrenoPerfPut);
            reply = refused;
            return refuse("refused", status, first);
        }
    }
    generation_ = reply.generation;
    reapplies_ = reply.reapplies;
    deferred_ = reply.flags & NativeAdrenoPerfDeferred;
    return true;
}

void Profiler::release_locked()
{
    const auto transport = transport_.lock();
    transport_.reset();
    if (!transport)
        return;   // the connection closed: the kernel dropped its references
    const auto counters = set_->counters;
    uint32_t reapplies = reapplies_;
    for (size_t first = 0; first < counters.size(); first += per_call) {
        const size_t count = std::min(per_call, counters.size() - first);
        NativeAdrenoAbiPerfCounters request{};
        request.op = NativeAdrenoPerfPut;
        request.count = uint32_t(count);
        for (size_t i = 0; i < count; ++i)
            request.entries[i] = {counters[first + i].group, counters[first + i].countable};
        NativeAdrenoAbiPerfCountersReply reply{};
        if (transport->request(NativeAdrenoMethodPerfCounters, request, reply) == kIOReturnSuccess)
            reapplies = reply.reapplies;
    }
    end_reapplies_ = reapplies;
}

void Profiler::line_locked(const std::string& text)
{
    if (fd_ < 0)
        return;
    if (bytes_ + text.size() + 1 > cap_ - std::min(cap_, reserve_bytes) && capturing_) {
        ++dropped_;
        return;
    }
    buffer_ += text;
    buffer_ += '\n';
    bytes_ += text.size() + 1;
    ++lines_;
    if (buffer_.size() >= flush_bytes)
        flush_locked();
}

void Profiler::flush_locked()
{
    if (fd_ < 0 || buffer_.empty())
        return;
    size_t done = 0;
    while (done < buffer_.size()) {
        const ssize_t n = write(fd_, buffer_.data() + done, buffer_.size() - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        done += size_t(n);
    }
    buffer_.clear();
}

void Profiler::summary_locked(uint64_t now, bool force)
{
    if (!capturing_ || (!force && now < next_summary_))
        return;
    next_summary_ = now + 10 * second_;
    char text[384];
    std::snprintf(text, sizeof(text),
                  "summary t_s=%.1f passes=%" PRIu64 " window_passes=%" PRIu64 " window_gpu_ms=%.2f gpu_ms=%.2f "
                  "skipped=no_call:%" PRIu64 ",conditional:%" PRIu64 ",nested:%" PRIu64 ",too_large:%" PRIu64
                  ",malformed:%" PRIu64 " late=%" PRIu64 " lost=%" PRIu64 " dropped=%" PRIu64 " bytes=%" PRIu64,
                  double(now - start_) / double(second_), passes_, window_passes_,
                  double(window_ticks_) * 1e3 / clock_frequency, double(gpu_ticks_) * 1e3 / clock_frequency,
                  skipped_[1], skipped_[2], skipped_[3], skipped_[4], skipped_[5], late_, lost_, dropped_, bytes_);
    window_passes_ = window_ticks_ = 0;
    capturing_ = !force;   // the last summary may use the reserve
    line_locked(text);
    capturing_ = true;
    flush_locked();
}

void Profiler::close_locked(const char* reason)
{
    if (!capturing_)
        return;
    const uint64_t now = mach_absolute_time();
    summary_locked(now, true);
    release_locked();
    capturing_ = false;
    // The end line always fits (reserve_bytes): it says how many lines the cap dropped.
    line_locked("end reason=" + std::string(reason) + " passes=" + std::to_string(passes_) +
                " frames=" + std::to_string(frames_) + " dropped=" + std::to_string(dropped_) +
                " reapplies=" + std::to_string(reapplies_) + "->" + std::to_string(end_reapplies_));
    flush_locked();
    close(fd_);
    fd_ = -1;
    g_gate.store(next_poll_, std::memory_order_relaxed);
    os_log(log_handle(), "gpu-profile: end %{public}s/%{public}s reason=%{public}s passes=%llu", directory_, name_,
           reason, (unsigned long long)passes_);
}

void Profiler::claim(Sample& sample) noexcept
{
    std::lock_guard locked(lock_);
    sample.pass = ++passes_;
    sample.capture = capture_;
}

void Profiler::skipped(Refusal refusal) noexcept
{
    std::lock_guard locked(lock_);
    ++skipped_[std::min<size_t>(size_t(refusal), std::size(skipped_) - 1)];
}

void Profiler::retired(const Sample& sample, bool ok, uint64_t chunk_ticks, uint64_t fence) noexcept
{
    std::lock_guard locked(lock_);
    try {
        if (!capturing_ || sample.capture != capture_) {
            ++late_;
            return;
        }
        if (!ok) {
            ++lost_;
            return;
        }
        const auto binning = sums(sample.cpu, Site::binning), rendering = sums(sample.cpu, Site::rendering);
        const uint64_t now = mach_absolute_time();
        line_locked(format_line(sample, *set_, binning, rendering, chunk_ticks,
                                double(now - start_) * 1e3 / double(second_), fence, compact_));
        if (!sample.info.draw_facts.empty())
            line_locked(format_draws(sample, *set_));
        const uint64_t ticks = (sample.wraps.binning ? binning[0] : 0) + (sample.wraps.rendering ? rendering[0] : 0);
        gpu_ticks_ += ticks;
        window_ticks_ += ticks;
        ++window_passes_;
        if (now >= end_)
            close_locked("time");
        else
            summary_locked(now, false);
    } catch (...) {
        close_locked("error");
    }
}

bool Profiler::wants_draws(std::string_view fragments) noexcept
{
    std::lock_guard locked(lock_);
    if (!capturing_ || !draws_[0])
        return false;
    const std::string_view want(draws_);
    while (!fragments.empty()) {
        const size_t comma = fragments.find(',');
        if (fragments.substr(0, comma) == want)
            return true;
        if (comma == std::string_view::npos)
            break;
        fragments.remove_prefix(comma + 1);
    }
    return false;
}

bool Profiler::draw_brackets() noexcept
{
    std::lock_guard locked(lock_);
    return capturing_ && brackets_;
}

bool Profiler::variant_known(uint64_t id) noexcept
{
    std::lock_guard locked(lock_);
    return !capturing_ || std::find(variants_.begin(), variants_.end(), id) != variants_.end();
}

void Profiler::variant(uint64_t id, const VariantStats& stats) noexcept
{
    std::lock_guard locked(lock_);
    try {
        if (!capturing_ || std::find(variants_.begin(), variants_.end(), id) != variants_.end())
            return;
        variants_.push_back(id);
        line_locked(format_variant(id, stats));
    } catch (...) {
        close_locked("error");
    }
}

void Profiler::frame(const char* kind, uint64_t fence) noexcept
{
    std::lock_guard locked(lock_);
    try {
        if (!capturing_)
            return;
        char text[128];
        std::snprintf(text, sizeof(text), "frame %" PRIu64 " kind=%s fence=%" PRIu64 " t_ms=%.1f", ++frames_, kind,
                      fence, double(mach_absolute_time() - start_) * 1e3 / double(second_));
        line_locked(text);
    } catch (...) {
        close_locked("error");
    }
}

void Profiler::stop(const char* reason) noexcept
{
    std::lock_guard locked(lock_);
    try {
        close_locked(reason);
    } catch (...) {
    }
}

void Profiler::poll_now_for_test() noexcept
{
    std::lock_guard locked(lock_);
    next_poll_ = 0;
    g_gate.store(2, std::memory_order_relaxed);
}

bool Profiler::capturing_for_test() noexcept
{
    std::lock_guard locked(lock_);
    return capturing_;
}

std::string Profiler::file_for_test()
{
    std::lock_guard locked(lock_);
    return std::string(directory_) + "/" + name_;
}

} // namespace piano::a830::render::perf
