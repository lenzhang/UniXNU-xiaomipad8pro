// SPDX-License-Identifier: MIT
// Host tests of the per-pass GPU profile (DirectPerfProfile.hpp): the brackets against the reference shape (Mesa
// tu_query_pool.cc @cecc0e96d raw perf query), refusals, the parser, the trigger, the kernel call and the output file.
#include "DirectPerfProfile.hpp"
#include "../RegisterPack.hpp"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

using namespace piano::a830::render;
using piano::a830::detail::Packet;
using piano::a830::detail::read_packet;

namespace {

unsigned checks = 0;

void require(bool condition, const std::string& what)
{
    ++checks;
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
        std::exit(1);
    }
}

constexpr uint64_t render_ib = 0x1'0000'1000, binning_ib = 0x1'0000'8000, samples = 0x1'2000'0000;
constexpr uint64_t other_ib = 0x1'0000'9000;

std::array<uint16_t, perf::work_counters.size()> registers()
{
    std::array<uint16_t, perf::work_counters.size()> r{};
    for (size_t i = 0; i < r.size(); ++i)
        r[i] = uint16_t(0x200 + 2 * i);
    return r;
}

void call(std::vector<uint32_t>& w, uint64_t ib, uint32_t dwords = 64)
{
    w.insert(w.end(), {pm4_pkt7_hdr(CP_INDIRECT_BUFFER, 3), uint32_t(ib), uint32_t(ib >> 32), dwords});
}
void op(std::vector<uint32_t>& w, uint32_t opcode, std::initializer_list<uint32_t> payload = {})
{
    w.push_back(pm4_pkt7_hdr(opcode, uint32_t(payload.size())));
    w.insert(w.end(), payload);
}
void reg(std::vector<uint32_t>& w, uint32_t r, uint32_t value)
{
    w.insert(w.end(), {pm4_pkt4_hdr(r, 1), value});
}

// A sysmem-shaped pass: thread select, state, the draw IB, the close.
std::vector<uint32_t> sysmem_pass(uint64_t draw = render_ib)
{
    std::vector<uint32_t> w;
    op(w, CP_THREAD_CONTROL, {CP_SET_THREAD_BR});
    reg(w, 0x8e07, 0x10);
    op(w, CP_WAIT_FOR_IDLE);
    call(w, draw);
    op(w, CP_EVENT_WRITE7, {CACHE_INVALIDATE7});
    op(w, CP_WAIT_FOR_IDLE);
    return w;
}

// A binned GMEM-shaped pass: the binning call, then per tile a window, the draw IB and a conditional store.
std::vector<uint32_t> gmem_pass(unsigned tiles)
{
    std::vector<uint32_t> w;
    op(w, CP_THREAD_CONTROL, {CP_SET_THREAD_BR});
    op(w, CP_SET_MODE, {1});
    call(w, binning_ib, 32);
    op(w, CP_SET_MODE, {0});
    for (unsigned t = 0; t < tiles; ++t) {
        reg(w, 0x88d0, t);
        call(w, render_ib);
        op(w, CP_COND_REG_EXEC, {CP_COND_REG_EXEC_0_MODE(PRED_TEST), 2});
        op(w, CP_WAIT_FOR_IDLE);
        op(w, CP_WAIT_FOR_IDLE);
    }
    op(w, CP_EVENT_WRITE7, {CCU_RESOLVE_CLEAN});
    return w;
}

std::vector<Packet> packets(std::span<const uint32_t> words)
{
    std::vector<Packet> out;
    Packet p{};
    while (!words.empty()) {
        require(read_packet(words, p), "readable packet");
        out.push_back(p);
    }
    return out;
}

uint64_t qword(std::span<const uint32_t> w) { return w[0] | (uint64_t(w[1]) << 32); }

// The reference shape, written out from tu_query_pool.cc rather than from the emitter: begin = emit_counter_barrier
// (WFI, CP_BARRIER 1) then one CP_REG_TO_MEM per counter (counter_reg_lo | 64B) into begin; end = barrier, the reads
// into end, barrier, CP_MEM_TO_MEM(WAIT_FOR_MEM_WRITES | DOUBLE | NEG_C, result, result, end, begin) per counter, then
// CP_WAIT_MEM_WRITES. Our value 0 is the always-on clock (CmdWriteTimestamp's CP_REG_TO_MEM CNT 2, 64B).
// ib: the call the bracket wraps; 0: the bracket wraps `inner` packets (a per-draw bracket). base: the samples.
size_t check_bracket(const std::vector<Packet>& p, size_t i, perf::Site site, uint64_t ib, const std::string& label,
                     uint64_t base = samples, size_t inner = 0)
{
    const auto regs = registers();
    const size_t values = regs.size() + 1;
    const uint64_t begin = base + perf::begin_offset(site), end = base + perf::end_offset(site),
                   sum = base + perf::sum_offset(site);
    const uint32_t clock = CP_REG_TO_MEM_0_REG(__CP_ALWAYS_ON_COUNTER<A8XX>({}).reg) | CP_REG_TO_MEM_0_CNT(2) |
                           CP_REG_TO_MEM_0_64B;
    const auto barrier = [&](const std::string& where) {
        require(!p[i].register_write && p[i].id == CP_WAIT_FOR_IDLE && p[i].payload.empty(), label + where + ": WFI");
        ++i;
        require(!p[i].register_write && p[i].id == CP_BARRIER && p[i].payload.size() == 1 && p[i].payload[0] == 1,
                label + where + ": CP_BARRIER(1)");
        ++i;
    };
    const auto reads = [&](uint64_t base, const std::string& where) {
        for (size_t v = 0; v < values; ++v, ++i) {
            require(!p[i].register_write && p[i].id == CP_REG_TO_MEM && p[i].payload.size() == 3,
                    label + where + ": CP_REG_TO_MEM " + std::to_string(v));
            const uint32_t want = v ? CP_REG_TO_MEM_0_REG(regs[v - 1]) | CP_REG_TO_MEM_0_64B : clock;
            require(p[i].payload[0] == want, label + where + ": reads its counter " + std::to_string(v));
            require(qword(p[i].payload.subspan(1)) == base + 8 * v, label + where + ": into its slot");
        }
    };
    barrier(" begin");
    reads(begin, " begin");
    if (ib) {
        require(!p[i].register_write && p[i].id == CP_INDIRECT_BUFFER && qword(p[i].payload) == ib, label + ": the call");
        ++i;
    } else {
        i += inner;
    }
    barrier(" end");
    reads(end, " end");
    barrier(" accumulate");
    for (size_t v = 0; v < values; ++v, ++i) {
        require(!p[i].register_write && p[i].id == CP_MEM_TO_MEM && p[i].payload.size() == 9, label + ": MEM_TO_MEM");
        require(p[i].payload[0] == (CP_MEM_TO_MEM_0_WAIT_FOR_MEM_WRITES | CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C),
                label + ": sum += end - begin flags");
        require(qword(p[i].payload.subspan(1)) == sum + 8 * v && qword(p[i].payload.subspan(3)) == sum + 8 * v &&
                    qword(p[i].payload.subspan(5)) == end + 8 * v && qword(p[i].payload.subspan(7)) == begin + 8 * v,
                label + ": operands result, result, end, begin");
    }
    require(!p[i].register_write && p[i].id == CP_WAIT_MEM_WRITES, label + ": CP_WAIT_MEM_WRITES");
    return i + 1;
}

void reference_shapes()
{
    const auto regs = registers();
    // Sysmem: one rendering bracket.
    const auto plain = sysmem_pass();
    std::vector<uint32_t> out;
    perf::Wraps wraps;
    perf::Insertions ins;
    require(perf::instrument(plain, render_ib, 0, samples, regs, 0xfffff, out, wraps, &ins) == perf::Refusal::none,
            "sysmem pass instruments");
    require(wraps.rendering == 1 && wraps.binning == 0, "sysmem: one rendering bracket");
    require(out.size() == plain.size() + perf::begin_words(regs.size()) + perf::end_words(regs.size()), "sysmem: begin + end words");
    auto p = packets(out);
    size_t i = 3;   // thread, state, WFI
    i = check_bracket(p, i, perf::Site::rendering, render_ib, "sysmem");
    require(p.size() == i + 2, "sysmem: the close follows the bracket");
    // No select is written from the stream: the brackets add no register write (the kernel owns the selects).
    size_t writes_plain = 0, writes_out = 0;
    for (const auto& q : packets(plain))
        writes_plain += q.register_write;
    for (const auto& q : p)
        writes_out += q.register_write;
    require(writes_plain == writes_out, "select+read pairs: reads only, no select write in the stream");
    // Each counter: exactly one begin read and one end read per bracket.
    std::map<uint32_t, unsigned> reads;
    for (const auto& q : p)
        if (!q.register_write && q.id == CP_REG_TO_MEM)
            ++reads[q.payload[0]];
    for (const auto r : regs)
        require(reads[CP_REG_TO_MEM_0_REG(r) | CP_REG_TO_MEM_0_64B] == 2, "each counter read at begin and end");

    // GMEM, 3 tiles: a binning bracket, then one rendering bracket per tile; the conditional store stays outside.
    const auto gmem = gmem_pass(3);
    require(perf::instrument(gmem, render_ib, binning_ib, samples, regs, 0xfffff, out, wraps, &ins) ==
                perf::Refusal::none, "gmem pass instruments");
    require(wraps.binning == 1 && wraps.rendering == 3, "gmem: binning once, rendering per tile");
    p = packets(out);
    i = 2;
    i = check_bracket(p, i, perf::Site::binning, binning_ib, "binning");
    ++i;   // SET_MODE 0
    for (unsigned t = 0; t < 3; ++t) {
        ++i;   // window
        i = check_bracket(p, i, perf::Site::rendering, render_ib, "tile " + std::to_string(t));
        require(!p[i].register_write && p[i].id == CP_COND_REG_EXEC && p[i].payload[1] == 2,
                "the conditional body keeps its count");
        i += 3;
    }
    const auto shape = perf::parse(out, render_ib, binning_ib, samples, regs);
    require(shape.error.empty() && shape.plain == gmem && shape.wraps.binning == 1 && shape.wraps.rendering == 3,
            "parse recovers the original gmem pass: " + shape.error);
}

void refusals()
{
    const auto regs = registers();
    std::vector<uint32_t> out;
    perf::Wraps wraps;
    // A call inside a conditional body: wrapping it would change the body's dword count.
    std::vector<uint32_t> cond;
    op(cond, CP_COND_REG_EXEC, {CP_COND_REG_EXEC_0_MODE(PRED_TEST), 4});
    call(cond, render_ib);
    require(perf::instrument(cond, render_ib, 0, samples, regs, 0xfffff, out, wraps) == perf::Refusal::conditional &&
                out.empty(), "a call in a CP_COND_REG_EXEC body is refused");
    std::vector<uint32_t> after;
    op(after, CP_COND_REG_EXEC, {CP_COND_REG_EXEC_0_MODE(PRED_TEST), 1});
    op(after, CP_WAIT_FOR_IDLE);   // the whole body
    call(after, render_ib);
    require(perf::instrument(after, render_ib, 0, samples, regs, 0xfffff, out, wraps) == perf::Refusal::none &&
                wraps.rendering == 1, "a call after a conditional body is wrapped");
    // Nested: an instrumented stream again (same or other samples).
    const auto pass = sysmem_pass();
    std::vector<uint32_t> once;
    require(perf::instrument(pass, render_ib, 0, samples, regs, 0xfffff, once, wraps) == perf::Refusal::none, "once");
    require(perf::instrument(once, render_ib, 0, samples, regs, 0xfffff, out, wraps) == perf::Refusal::nested,
            "re-instrumenting is refused (nested)");
    require(perf::instrument(once, render_ib, 0, samples + 0x10000, regs, 0xfffff, out, wraps) ==
                perf::Refusal::nested, "nested with other samples is refused");
    // No call, too large, malformed.
    require(perf::instrument(pass, other_ib, 0, samples, regs, 0xfffff, out, wraps) == perf::Refusal::no_call,
            "a pass without its draw IB call is skipped");
    require(perf::instrument(pass, render_ib, 0, samples, regs, pass.size() + 100, out, wraps) ==
                perf::Refusal::too_large && out.empty(), "over the IB limit is refused, the stream kept");
    std::vector<uint32_t> broken = pass;
    broken.resize(broken.size() - 2);   // the event's payload and the last WFI: a header without its payload
    require(perf::instrument(broken, render_ib, 0, samples, regs, 0xfffff, out, wraps) == perf::Refusal::malformed,
            "an unreadable stream is refused");
    require(perf::instrument(pass, render_ib, 0, samples, {}, 0xfffff, out, wraps) == perf::Refusal::malformed,
            "an empty register list is refused");
    std::vector<uint16_t> too_many(perf::max_counters + 1, 0x200);
    require(perf::instrument(pass, render_ib, 0, samples, too_many, 0xfffff, out, wraps) == perf::Refusal::malformed,
            "more registers than two kernel calls hold is refused");
}

void parser_errors()
{
    const auto regs = registers();
    const auto pass = gmem_pass(2);
    std::vector<uint32_t> out;
    perf::Wraps wraps;
    require(perf::instrument(pass, render_ib, binning_ib, samples, regs, 0xfffff, out, wraps) == perf::Refusal::none,
            "gmem instruments");
    // Missing end: cut the last rendering bracket's end.
    {
        auto p = packets(out);
        size_t at = 0, last_call = 0;
        for (const auto& q : p) {
            if (!q.register_write && q.id == CP_INDIRECT_BUFFER && qword(q.payload) == render_ib)
                last_call = at + 1 + q.payload.size();
            at += 1 + q.payload.size();
        }
        auto cut = out;
        cut.erase(cut.begin() + std::ptrdiff_t(last_call), cut.begin() + std::ptrdiff_t(last_call + perf::end_words(regs.size())));
        const auto shape = perf::parse(cut, render_ib, binning_ib, samples, regs);
        require(shape.error.find("missing end") == 0, "missing end is found: " + shape.error);
        auto partial = out;
        partial.erase(partial.begin() + std::ptrdiff_t(last_call + 3),
                      partial.begin() + std::ptrdiff_t(last_call + 7));   // one end read gone
        require(!perf::parse(partial, render_ib, binning_ib, samples, regs).error.empty(), "a partial end is found");
    }
    // Nested: a second begin inside an open bracket.
    {
        std::vector<uint32_t> once;
        require(perf::instrument(sysmem_pass(), render_ib, 0, samples, regs, 0xfffff, once, wraps) ==
                    perf::Refusal::none, "sysmem");
        const auto words = std::ptrdiff_t(perf::begin_words(regs.size()));
        std::vector<uint32_t> begin(once.begin() + 5, once.begin() + 5 + words);
        auto nested = once;
        nested.insert(nested.begin() + 5 + words, begin.begin(), begin.end());
        const auto shape = perf::parse(nested, render_ib, 0, samples, regs);
        require(shape.error.find("nested bracket") == 0, "nested bracket is found: " + shape.error);
        // An unwrapped call is found too.
        auto bare = once;
        call(bare, render_ib);
        require(perf::parse(bare, render_ib, 0, samples, regs).error.find("call without a bracket") == 0,
                "an unwrapped call is found");
    }
}

// Two passes merged into one kernel job (batched SYSMEM chunks), each with its own samples: each parses on its own,
// and the batch-sync ranges move so that a NOP variant never cuts a bracket.
void merged_pass()
{
    const auto regs = registers();
    const auto a = sysmem_pass(render_ib), b = sysmem_pass(other_ib);
    std::vector<uint32_t> ia, ib;
    perf::Wraps wraps;
    perf::Insertions ins;
    require(perf::instrument(a, render_ib, 0, samples, regs, 0xfffff, ia, wraps, &ins) == perf::Refusal::none, "a");
    require(perf::instrument(b, other_ib, 0, samples + perf::sample_bytes, regs, 0xfffff, ib, wraps) ==
                perf::Refusal::none, "b");
    auto job = ia;
    job.insert(job.end(), ib.begin(), ib.end());
    const auto sa = perf::parse(job, render_ib, 0, samples, regs);
    std::vector<uint32_t> want = a;
    want.insert(want.end(), ib.begin(), ib.end());
    require(sa.error.empty() && sa.wraps.rendering == 1 && sa.plain == want, "pass a parses in the merged job");
    const auto sb = perf::parse(job, other_ib, 0, samples + perf::sample_bytes, regs);
    want = ia;
    want.insert(want.end(), b.begin(), b.end());
    require(sb.error.empty() && sb.wraps.rendering == 1 && sb.plain == want, "pass b parses in the merged job");
    // Head sync [0, call) and tail sync [after call, end) of pass a.
    const size_t call_at = 5, after = 9;
    require(call_at + ins.shift(call_at, true) == call_at, "a range ending at the call ends before the begin bracket");
    require(after + ins.shift(after) == after + perf::begin_words(regs.size()) + perf::end_words(regs.size()),
            "a range starting after the call starts after the end bracket");
    require(ia[after + ins.shift(after)] == a[after], "the tail range starts at the same packet");
}

// Fake kernel: NativeAdrenoMethodPerfCounters with a chosen answer.
struct FakeKernel final : piano::a830::detail::Transport {
    IOReturn status = kIOReturnSuccess;
    uint8_t refuse_status = 0;
    size_t refuse_entry = SIZE_MAX, refuse_call = SIZE_MAX;
    unsigned gets = 0, puts = 0, put_entries = 0;
    unsigned* calls_out = nullptr;   // outlives the connection
    std::map<std::pair<uint16_t, uint16_t>, int> refs;

    IOReturn call(unsigned selector, const void* input, size_t input_bytes, void* output, size_t* output_bytes) override
    {
        if (selector != NativeAdrenoMethodPerfCounters)
            return kIOReturnUnsupported;
        if (calls_out)
            ++*calls_out;
        if (status == kIOReturnUnsupported)
            return status;
        NativeAdrenoAbiPerfCounters request{};
        NativeAdrenoAbiPerfCountersReply reply{};
        if (input_bytes != sizeof(request) || !output || !output_bytes || *output_bytes < sizeof(reply))
            return kIOReturnBadArgument;
        std::memcpy(&request, input, sizeof(request));
        const bool get = request.op == NativeAdrenoPerfGet;
        const size_t index = get ? gets++ : puts++;
        reply.count = request.count;
        IOReturn answer = kIOReturnSuccess;
        for (uint32_t i = 0; i < request.count; ++i) {
            const auto& e = request.entries[i];
            if (get && index == refuse_call && i == refuse_entry) {
                reply.slots[i].status = refuse_status;
                answer = kIOReturnNotPermitted;
            }
        }
        if (answer == kIOReturnSuccess) {
            for (uint32_t i = 0; i < request.count; ++i) {
                const auto& e = request.entries[i];
                if (get) {
                    ++refs[{e.group, e.countable}];
                    const uint16_t lo = uint16_t(0x1b0 + e.group * 0x10 + (e.countable & 7) * 2);
                    reply.slots[i] = {lo, uint16_t(lo + 1), 0, uint8_t(i), 0};
                } else {
                    --refs[{e.group, e.countable}];
                    ++put_entries;
                }
            }
        }
        reply.generation = 7;
        reply.reapplies = 3 + puts;
        reply.flags = NativeAdrenoPerfDeferred;
        std::memcpy(output, &reply, sizeof(reply));
        *output_bytes = sizeof(reply);
        return answer;
    }
    IOReturn map_cpu(unsigned, bool, uintptr_t&, size_t&) override { return kIOReturnUnsupported; }
    IOReturn unmap_cpu(unsigned, uintptr_t) override { return kIOReturnUnsupported; }
    int held() const
    {
        int n = 0;
        for (const auto& [k, v] : refs)
            n += v;
        return n;
    }
};

std::string read_file(const std::string& path)
{
    std::ifstream in(path);
    std::stringstream s;
    s << in.rdbuf();
    return s.str();
}

void write_trigger(const std::string& dir, const char* text, mode_t mode = 0644)
{
    const std::string path = dir + "/piano-gpu-profile.probe";
    unlink(path.c_str());
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    require(fd >= 0, "trigger created");
    require(write(fd, text, std::strlen(text)) == ssize_t(std::strlen(text)), "trigger written");
    close(fd);
    chmod(path.c_str(), mode);
}

void profiler()
{
    const char* base = std::getenv("TMPDIR");
    std::string pattern = std::string(base && *base ? base : "/tmp") + "/perfprofile.XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back(0);
    const char* dir = mkdtemp(buf.data());
    require(dir != nullptr, "temp dir");
    chmod(dir, 0700);
    const std::string d = dir;
    const auto regs_of = [](perf::Profiler& p) { return std::vector<uint16_t>(p.registers().begin(), p.registers().end()); };

    // No trigger: nothing, and the kernel is never called.
    {
        auto kernel = std::make_shared<FakeKernel>();
        perf::Profiler p("probe", dir, geteuid());
        perf::Profiler::Scope scope(p);
        require(perf::Profiler::gate(), "the first poll is due");
        require(!p.active(kernel) && kernel->gets == 0, "no trigger: off, no kernel call");
        require(!perf::Profiler::gate(), "the gate stays shut until the next poll second");
    }
    // Untrusted triggers: group-writable, a symlink, no token.
    {
        auto kernel = std::make_shared<FakeKernel>();
        perf::Profiler p("probe", dir, geteuid());
        perf::Profiler::Scope scope(p);
        write_trigger(d, "token=g1\n", 0666);
        require(!p.active(kernel) && kernel->gets == 0, "a group/other-writable trigger is ignored");
        unlink((d + "/piano-gpu-profile.probe").c_str());
        write_trigger(d, "token=s1\n");
        rename((d + "/piano-gpu-profile.probe").c_str(), (d + "/real").c_str());
        symlink((d + "/real").c_str(), (d + "/piano-gpu-profile.probe").c_str());
        p.poll_now_for_test();
        require(!p.active(kernel) && kernel->gets == 0, "a symlinked trigger is ignored");
        unlink((d + "/piano-gpu-profile.probe").c_str());
        unlink((d + "/real").c_str());
        write_trigger(d, "seconds=5\n");
        p.poll_now_for_test();
        require(!p.active(kernel) && kernel->gets == 0, "a trigger without token= is ignored");
        perf::Profiler other("probe", dir, geteuid() + 1);
        perf::Profiler::Scope s2(other);
        write_trigger(d, "token=o1\n");
        require(!other.active(kernel) && kernel->gets == 0, "a trigger of another owner is ignored");
    }
    // Old kernel: kIOReturnUnsupported; the file says so and the process stays off.
    {
        auto kernel = std::make_shared<FakeKernel>();
        kernel->status = kIOReturnUnsupported;
        perf::Profiler p("probe", dir, geteuid());
        perf::Profiler::Scope scope(p);
        write_trigger(d, "token=old1\n");
        require(!p.active(kernel) && kernel->gets == 0, "unsupported: off");
        const auto text = read_file(d + "/piano-gpu-profile.probe.old1.txt");
        require(text.find("status=unsupported ioreturn=0xe00002c7") != std::string::npos, "the file says unsupported");
        write_trigger(d, "token=old2\n");
        p.poll_now_for_test();
        require(!p.active(kernel), "a later token stays off");
        require(read_file(d + "/piano-gpu-profile.probe.old2.txt").find("status=unsupported") != std::string::npos &&
                    kernel->gets == 0, "and says so without calling the kernel again");
    }
    // Kernel refusals: the first call refused (nothing held), the second refused (the first released).
    {
        auto kernel = std::make_shared<FakeKernel>();
        kernel->refuse_call = 0;
        kernel->refuse_entry = 2;
        kernel->refuse_status = 4;   // GroupFull
        perf::Profiler p("probe", dir, geteuid());
        perf::Profiler::Scope scope(p);
        write_trigger(d, "token=r1\n");
        require(!p.active(kernel) && kernel->held() == 0 && kernel->puts == 0, "first call refused: nothing held");
        require(read_file(d + "/piano-gpu-profile.probe.r1.txt").find("status=refused ioreturn=0xe00002e2 refused=" +
                                                                       std::string(perf::work_counters[2].name) + ":4") !=
                    std::string::npos, "the refusal names the counter and its status");
        kernel->refuse_call = kernel->gets + 1;   // the second Get of the next attempt
        kernel->refuse_entry = 0;
        write_trigger(d, "token=r2\n");
        p.poll_now_for_test();
        require(!p.active(kernel) && kernel->held() == 0 && kernel->puts == 1, "second call refused: the first put back");
    }
    // A capture: header, pass lines, late and lost passes, summary, release, end line; a new token starts again.
    {
        auto kernel = std::make_shared<FakeKernel>();
        perf::Profiler p("probe", dir, geteuid());
        perf::Profiler::Scope scope(p);
        write_trigger(d, "token=c1 seconds=30\n");
        require(p.active(kernel) && kernel->gets == 2 && kernel->held() == int(perf::work_counters.size()),
                "capture: two kernel calls hold every counter");
        auto other = std::make_shared<FakeKernel>();
        require(!p.active(other), "another connection is not profiled");
        const auto regs = regs_of(p);
        require(regs[0] == 0x1b0 + 3 * 2 && regs[1] == 0x1b0 + perf::SP * 0x10 + 2, "offsets from the kernel");
        std::vector<std::byte> mem(perf::sample_bytes);
        perf::Sample s;
        s.cpu = mem.data();
        s.wraps = {1, 4};
        s.info = {1587, 966, 12, 20, 0, 3, "gmem", "particle_quad_frag,sky_frag"};
        p.claim(s);
        std::array<uint64_t, perf::max_values> sums{};
        for (size_t v = 0; v < perf::max_values; ++v)
            sums[v] = 1000 + v;
        sums[0] = 19'200 | (uint64_t{0xab} << 48);   // 1 ms, with bits above the 48-bit clock
        std::memcpy(mem.data() + perf::sum_offset(perf::Site::rendering), sums.data(), sizeof(sums));
        sums[0] = 1'920;
        std::memcpy(mem.data() + perf::sum_offset(perf::Site::binning), sums.data(), sizeof(sums));
        p.retired(s, true, 19'200 * 2, 77);
        p.retired(s, false, 0, 78);
        perf::Sample stale = s;
        stale.capture = 0;
        p.retired(stale, true, 0, 79);
        p.stop("test");
        require(kernel->held() == 0 && kernel->puts == 2 && kernel->put_entries == perf::work_counters.size(),
                "the end puts every counter back");
        const auto text = read_file(d + "/piano-gpu-profile.probe.c1.txt");
        require(text.find("gpuprof 2 program=probe token=c1 set=work format=full draws=none brackets=pass seconds=30") == 0,
                "header first: " + text.substr(0, 120));
        require(text.find("deferred=1") != std::string::npos && text.find("cp_busy:0:3:0x1b6") != std::string::npos,
                "header: deferred flag and counter offsets");
        require(text.find("pass 1 t_ms=") != std::string::npos &&
                    text.find(" mode=gmem size=1587x966 draws=12 tiles=20 first_tile=0 ibs=3 calls=b1/r4 chunk_us=2000.0 "
                              "fence=77 fs=particle_quad_frag,sky_frag b.us=100.0 b.cp_busy=1001") != std::string::npos &&
                    text.find(" r.us=1000.0 r.cp_busy=1001 r.sp_busy=1002") != std::string::npos &&
                    text.find(" r.ccu_gmem_write=1028 r.cp_always=1029\n") != std::string::npos,
                "the pass line: " + text);
        require(text.find("late=1 lost=1") != std::string::npos, "a lost and a late pass are counted, not written");
        require(text.find("end reason=test passes=1 frames=0 dropped=0 reapplies=3->5") != std::string::npos, "end line");
        write_trigger(d, "token=c1 seconds=30\n");
        p.poll_now_for_test();
        require(!p.active(kernel), "a used token does not start again");
        write_trigger(d, "token=c2 seconds=1 max_mb=1\n");
        p.poll_now_for_test();
        require(p.active(kernel), "a new token starts");
        // Bounded: 1 MiB cap.
        perf::Sample big = s;
        p.claim(big);
        for (int i = 0; i < 4000; ++i)
            p.retired(big, true, 0, 1);
        p.stop("test");
        struct stat st {};
        require(stat((d + "/piano-gpu-profile.probe.c2.txt").c_str(), &st) == 0 && st.st_size <= (1 << 20),
                "the file stays under max_mb");
        const auto capped = read_file(d + "/piano-gpu-profile.probe.c2.txt");
        const size_t end_at = capped.find("end reason=test");
        require(capped.find("dropped=") != std::string::npos && capped.find("dropped=0 ") == std::string::npos &&
                    end_at != std::string::npos, "dropped lines are counted; the end fits");
        const size_t dropped_at = capped.find(" dropped=", end_at);
        require(dropped_at != std::string::npos && std::atol(capped.c_str() + dropped_at + 9) > 1000,
                "the end line says how many lines the cap dropped");
        // A connection that closed: the kernel dropped its references; stop does not call it.
        write_trigger(d, "token=c3\n");
        p.poll_now_for_test();
        auto gone = std::make_shared<FakeKernel>();
        unsigned calls = 0;
        gone->calls_out = &calls;
        require(p.active(gone) && calls == 2, "c3 starts");
        gone.reset();
        p.stop("test");
        require(calls == 2, "no put on a closed connection (the kernel released its references)");
    }
    std::string cleanup = std::string("rm -rf '") + dir + "'";
    require(std::system(cleanup.c_str()) == 0, "temp dir removed");
}

// Every set against the kernel's allowlist (package/PianoA830/adreno830/A830PerfctrTable.h on the perf-counter kernel
// branches, generated by scripts/derive-a830-perfctr.py): allowed group, countable below the group's bound (Mesa enum
// maximum + 1), per-group count within the group's counters (CP: 13, the kernel keeps counter 0), at most two
// kernel calls, names unique, cp_always last.
void sets_fit_the_allowlist()
{
    struct Limit { int counters; int bound; };
    std::map<uint16_t, Limit> allow{{0, {13, 91}},  {2, {8, 87}},   {3, {8, 28}},   {4, {6, 137}},  {5, {6, 71}},
                                    {6, {4, 119}},  {7, {4, 39}},   {8, {24, 203}}, {9, {12, 143}}, {10, {24, 205}},
                                    {11, {8, 56}},  {12, {2, 8}},   {13, {5, 137}}, {14, {4, 34}},  {15, {4, 63}},
                                    {16, {4, 49}}};
    require(perf::find_set("work") == &perf::counter_sets[0] && perf::find_set("sp") && perf::find_set("ras") &&
                perf::find_set("cp") && !perf::find_set("busy") && !perf::find_set(""), "find_set");
    for (const auto& set : perf::counter_sets) {
        const std::string name = set.name;
        require(!set.counters.empty() && set.counters.size() <= perf::max_counters &&
                    set.counters.size() <= 2 * NativeAdrenoAbiPerfMaxEntries, name + ": two kernel calls");
        require(std::string(set.counters.back().name) == "cp_always" && set.counters.back().group == perf::CP &&
                    set.counters.back().countable == 1, name + ": the GPU clock last");
        std::map<uint16_t, int> per_group;
        std::map<std::string, int> names;
        for (const auto& c : set.counters) {
            const auto limit = allow.find(c.group);
            require(limit != allow.end(), name + ": " + c.name + " in an allowed group");
            require(c.countable > 0 && c.countable < limit->second.bound, name + ": " + c.name + " countable in bounds");
            ++per_group[c.group];
            require(++names[c.name] == 1, name + ": " + c.name + " once");
        }
        for (const auto& [group, n] : per_group)
            require(n <= allow[group].counters, name + ": group " + std::to_string(group) + " holds " +
                                                    std::to_string(n) + " counters");
    }
    require(perf::sp_counters.size() == 32 && perf::ras_counters.size() == 31 && perf::cp_counters.size() == 23 &&
                perf::work_counters.size() == 29, "set sizes");
}

// Per-draw brackets inside a draw IB: each draw's words wrapped in place, its sums in its own site; boundaries that
// are not packet starts, or lie in a conditional body, are refused with the IB unchanged.
void draw_brackets()
{
    const auto regs = registers();
    std::vector<uint32_t> ib;
    std::vector<perf::DrawWords> draws;
    const auto draw = [&](bool sync) {
        perf::DrawWords d{uint32_t(ib.size()), 0, false, sync};
        if (sync) {
            op(ib, CP_WAIT_FOR_ME);
            op(ib, CP_MEMCPY, {4, 0, 1, 0, 1});
            op(ib, CP_WAIT_MEM_WRITES);
            op(ib, CP_EVENT_WRITE7, {CACHE_INVALIDATE7});
            op(ib, CP_WAIT_FOR_IDLE);
        }
        reg(ib, 0x8e07, 0x10);
        op(ib, CP_DRAW_INDX_OFFSET, {0, 1, 3});
        d.end = uint32_t(ib.size());
        draws.push_back(d);
    };
    reg(ib, 0x8800, 1);   // IB preamble outside any draw
    draw(false);
    draw(true);
    draw(false);
    op(ib, CP_WAIT_FOR_IDLE);   // the tail
    const auto plain = ib;
    const auto syncs = perf::count_syncs(std::span(plain).subspan(draws[1].begin, draws[1].end - draws[1].begin));
    require(syncs.wfi == 1 && syncs.wait_for_me == 1 && syncs.wait_mem_writes == 1 && syncs.events == 1 &&
                syncs.memcpy == 1, "count_syncs: the indirect-parameter drain of one draw");
    const auto quiet = perf::count_syncs(std::span(plain).subspan(draws[0].begin, draws[0].end - draws[0].begin));
    require(quiet.wfi == 0 && quiet.events == 0 && quiet.memcpy == 0, "count_syncs: a plain draw");
    auto bracketed = plain;
    require(perf::instrument_draws(bracketed, draws, samples, regs, 0xfffff) == perf::Refusal::none, "3 draws");
    const size_t per = perf::begin_words(regs.size()) + perf::end_words(regs.size());
    require(bracketed.size() == plain.size() + 3 * per, "3 brackets added");
    auto p = packets(bracketed);
    size_t i = 1;   // the preamble register write
    const size_t inner[3] = {2, 7, 2};
    for (size_t d = 0; d < 3; ++d)
        i = check_bracket(p, i, perf::Site::binning, 0, "draw " + std::to_string(d), samples + d * perf::site_bytes,
                          inner[d]);
    require(i + 1 == p.size() && p[i].id == CP_WAIT_FOR_IDLE, "the tail stays after the last bracket");
    // Refusals keep the IB as it was.
    auto mid = draws;
    mid[1].begin += 1;   // inside the WAIT_FOR_ME header's packet? it has no payload: inside the MEMCPY then
    mid[1].begin += 1;
    auto copy = plain;
    require(perf::instrument_draws(copy, mid, samples, regs, 0xfffff) == perf::Refusal::malformed && copy == plain,
            "a boundary inside a packet is refused");
    std::vector<uint32_t> cond;
    std::vector<perf::DrawWords> in_body;
    op(cond, CP_COND_REG_EXEC, {CP_COND_REG_EXEC_0_MODE(PRED_TEST), 4});
    in_body.push_back({uint32_t(cond.size()), 0, false, false});
    op(cond, CP_DRAW_INDX_OFFSET, {0, 1, 3});
    in_body.back().end = uint32_t(cond.size());
    copy = cond;
    require(perf::instrument_draws(copy, in_body, samples, regs, 0xfffff) == perf::Refusal::conditional && copy == cond,
            "a draw inside a conditional body is refused");
    copy = plain;
    require(perf::instrument_draws(copy, draws, samples, regs, plain.size() + per) == perf::Refusal::too_large &&
                copy == plain, "over the IB limit is refused");
    require(perf::instrument_draws(copy, {}, samples, regs, 0xfffff) == perf::Refusal::no_call, "no draws");
}

// The trigger's set=, format=, draws=, brackets=; compact lines; frame, fsv and draw lines.
void profiler_keys()
{
    const char* base = std::getenv("TMPDIR");
    std::string pattern = std::string(base && *base ? base : "/tmp") + "/perfkeys.XXXXXX";
    std::vector<char> buf(pattern.begin(), pattern.end());
    buf.push_back(0);
    const char* dir = mkdtemp(buf.data());
    require(dir != nullptr, "temp dir");
    chmod(dir, 0700);
    const std::string d = dir;
    auto kernel = std::make_shared<FakeKernel>();
    perf::Profiler p("probe", dir, geteuid());
    perf::Profiler::Scope scope(p);
    // Unknown values: ignored, nothing reserved, no file.
    for (const char* bad : {"token=k0 set=busy\n", "token=k1 format=xml\n", "token=k2 brackets=tile\n"}) {
        write_trigger(d, bad);
        p.poll_now_for_test();
        require(!p.active(kernel) && kernel->gets == 0, std::string("ignored: ") + bad);
    }
    struct stat st {};
    require(stat((d + "/piano-gpu-profile.probe.k0.txt").c_str(), &st) != 0, "no file for an unknown set");
    // set=sp, compact, a detailed pass with per-draw brackets.
    write_trigger(d, "token=k3 seconds=30 set=sp format=compact draws=particle_quad_frag brackets=draw\n");
    p.poll_now_for_test();
    require(p.active(kernel) && kernel->gets == 2 && kernel->held() == 32 && p.registers().size() == 32,
            "set=sp: 32 counters in two calls");
    require(&p.set() == perf::find_set("sp"), "the set");
    require(p.wants_draws("fragment_skybox_texture1d,particle_quad_frag") && !p.wants_draws("post_process") &&
                !p.wants_draws("particle_quad_frag_x") && p.draw_brackets(), "draws= names one fragment function");
    perf::VariantStats v{.name = "particle_quad_frag", .instrs = 21, .loops = 1};
    v.cat[4] = 3;
    v.full_regs = 40;
    require(!p.variant_known(0xabc), "a new variant");
    p.variant(0xabc, v);
    p.variant(0xabc, v);
    require(p.variant_known(0xabc), "known after its line");
    std::vector<std::byte> mem(perf::sample_bytes), draws_mem(perf::draw_sample_bytes(2));
    perf::Sample s;
    s.cpu = mem.data();
    s.draw_cpu = draws_mem.data();
    s.draw_bytes = draws_mem.size();
    s.wraps = {0, 2};
    s.info.width = 252;
    s.info.height = 96;
    s.info.draws = 2;
    s.info.mode = "gmem";
    s.info.fragments = "fragment_skybox_texture1d,particle_quad_frag";
    s.info.variants = "000000000def,000000000abc";
    perf::DrawFacts f;
    f.fsv = 0xabc;
    f.vertices = 4;
    f.instances = 300;
    f.primitive = 4;
    f.indirect = true;
    f.params = true;
    f.syncs.wfi = 1;
    s.info.draw_facts = {f, f};
    p.claim(s);
    std::array<uint64_t, perf::max_values> sums{};
    for (size_t k = 0; k < sums.size(); ++k)
        sums[k] = 10 + k;
    sums[0] = 19'200;
    std::memcpy(mem.data() + perf::sum_offset(perf::Site::rendering), sums.data(), sizeof(sums));
    sums[0] = 1'920;
    std::memcpy(draws_mem.data() + perf::site_bytes + 2 * perf::max_values * 8, sums.data(), sizeof(sums));
    p.retired(s, true, 0, 501);
    p.frame("swap", 501);
    p.stop("test");
    const auto text = read_file(d + "/piano-gpu-profile.probe.k3.txt");
    require(text.find("gpuprof 2 program=probe token=k3 set=sp format=compact draws=particle_quad_frag brackets=draw") == 0,
            "header: " + text.substr(0, 120));
    require(text.find("sp_nonexec:10:7:") != std::string::npos && text.find("hlsq_l0_ins_miss:4:81:") != std::string::npos,
            "header lists the sp set");
    const size_t fsv = text.find("fsv 000000000abc name=particle_quad_frag instrs=21 ");
    require(fsv != std::string::npos && text.find("fsv 000000000abc", fsv + 1) == std::string::npos &&
                text.find("cat=0,0,0,0,3,0,0,0 loops=1") != std::string::npos &&
                text.find("full_regs=40") != std::string::npos, "one fsv line per variant: " + text);
    require(text.find("p 1 t=") != std::string::npos &&
                text.find(" m=gmem s=252x96 d=2 ti=0 ft=0 ib=0 c=b0/r2 cu=0.0 fe=501 "
                          "f=fragment_skybox_texture1d,particle_quad_frag v=000000000def,000000000abc r=1000.0,11,12,") !=
                    std::string::npos, "compact pass line: " + text);
    const size_t line = text.find("p 1 t=");
    const size_t eol = text.find('\n', line);
    const std::string pass = text.substr(line, eol - line);
    const std::string values = pass.substr(pass.find(" r=") + 3);
    require(size_t(std::count(values.begin(), values.end(), ',')) == perf::sp_counters.size(),
            "compact: the clock then one value per counter");
    require(text.find("draw 1 0 fsv=000000000abc prim=tristrip index=0 indirect=1 vertices=4 instances=300 blend=0 "
                      "fbf=0 params=1 depth_test=0 depth_write=0 samples=1 words=0 wfi=1 ") != std::string::npos,
            "draw facts line");
    require(text.find("drawc 1 0 r=0.0,0,0,") != std::string::npos && text.find("drawc 1 1 r=100.0,11,12,") !=
                std::string::npos, "per-draw counter lines (draw 1's site)");
    require(text.find("frame 1 kind=swap fence=501 t_ms=") != std::string::npos, "frame line");
    require(text.find("end reason=test passes=1 frames=1 dropped=0 ") != std::string::npos, "end line counts frames");
    // A plain capture afterwards is the work set again, full format, no draws.
    write_trigger(d, "token=k4\n");
    p.poll_now_for_test();
    require(p.active(kernel) && p.registers().size() == perf::work_counters.size() && !p.draw_brackets() &&
                !p.wants_draws("particle_quad_frag"), "defaults: work, no draws");
    p.frame("present", 0);
    p.stop("test");
    require(read_file(d + "/piano-gpu-profile.probe.k4.txt").find("set=work format=full draws=none brackets=pass") !=
                std::string::npos, "default header");
    // brackets=draw without draws= has no pass to bracket.
    write_trigger(d, "token=k5 brackets=draw\n");
    p.poll_now_for_test();
    require(p.active(kernel) && !p.draw_brackets(), "brackets=draw needs draws=");
    p.stop("test");
    std::string cleanup = std::string("rm -rf '") + dir + "'";
    require(std::system(cleanup.c_str()) == 0, "temp dir removed");
}

// The frame lines' fence: the highest issued, whatever order the connections issue in.
void issued_fence()
{
    perf::issued_fence = 0;
    perf::note_issued(5);
    perf::note_issued(3);
    require(perf::issued_fence == 5, "an older fence does not lower it");
    perf::note_issued(9);
    require(perf::issued_fence == 9, "a newer fence raises it");
    perf::issued_fence = 0;
}

} // namespace

int main()
{
    reference_shapes();
    refusals();
    parser_errors();
    merged_pass();
    profiler();
    sets_fit_the_allowlist();
    draw_brackets();
    profiler_keys();
    issued_fence();
    std::printf("perf-profile: PASS (%u checks: reference shapes, 7 refusals, parser errors, merged pass, trigger, "
                "kernel unsupported/refused, capture file, sets vs the allowlist, per-draw brackets, trigger keys, "
                "compact/frame/fsv/draw lines, issued fence)\n", checks);
    return 0;
}
