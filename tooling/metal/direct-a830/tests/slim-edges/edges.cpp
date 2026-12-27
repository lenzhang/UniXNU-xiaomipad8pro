// SPDX-License-Identifier: MIT
// The boundaries between the passes of one job, without a GPU: which cache packets lie there, and whether what is left is
// enough. The engine encodes and batches real passes; the words the mock GPU ran are compared with the encoded ones and
// followed by a model of the caches. Nothing here uses the driver's own names for a boundary, so it runs on older code too.
//   edges DirectRenderTests.metallib [bench]
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type" // Only a function named main may end without a return.
#define main direct_render_main
#include "../../render/DirectRenderTests.cpp"
#undef main
#pragma clang diagnostic pop

#include <libproc.h>

namespace {

using piano::a830::detail::Packet;
using Words = std::vector<uint32_t>;

int failures = 0;
void check(bool ok, const std::string& what)
{
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "WRONG %s\n", what.c_str());
    }
}

bool is_event(const Packet& p, uint32_t event)
{
    return !p.register_write && p.id == CP_EVENT_WRITE7 && (p.payload[0] & 0xff) == event;
}
bool is_op(const Packet& p, uint32_t op) { return !p.register_write && p.id == op; }

// ---- The caches ----------------------------------------------------------------------------------------------

// A colour or depth write stays in the CCU until a clean, and the clean is done after a wait. A sample may find any line that
// UCHE could have read since its last invalidate, and an attachment any line of the CCU since its own; an invalidate counts
// when it was issued after that clean was done, and is done after a wait itself. These are Turnip's pending flush bits
// (tu_cmd_buffer.cc: tu_flush_for_access, tu6_emit_flushes) with every cache holding the worst it may.
struct PassUse {
    std::string binding;            // the attachments as the CCU knows them: another view of the same memory is another one
    std::vector<unsigned> written, sampled; // memory
};

std::string follow(std::span<const Words> primaries, std::span<const PassUse> uses)
{
    struct Memory {
        uint64_t written = 0, landed = 0, sampled = 0;
    };
    std::map<unsigned, Memory> memory;
    std::string bound;
    uint64_t now = 0, clean[2]{}, uche = 0, ccu[2]{}, uche_done = 0, ccu_done[2]{}, idle = 0, last_draw = 0;
    for (size_t i = 0; i < primaries.size(); ++i) {
        for (const auto& p : packets(primaries[i])) {
            ++now;
            if (is_event(p, CCU_CLEAN_COLOR)) clean[0] = now;
            if (is_event(p, CCU_CLEAN_DEPTH)) clean[1] = now;
            if (is_event(p, CCU_INVALIDATE_COLOR)) ccu[0] = now;
            if (is_event(p, CCU_INVALIDATE_DEPTH)) ccu[1] = now;
            if (is_event(p, CACHE_INVALIDATE7)) uche = now;
            if (is_op(p, CP_WAIT_FOR_IDLE)) {
                idle = now;
                for (auto& [id, m] : memory)
                    if (m.written && !m.landed && std::min(clean[0], clean[1]) > m.written)
                        m.landed = now;
                uche_done = uche, ccu_done[0] = ccu[0], ccu_done[1] = ccu[1];
            }
            if (!is_op(p, CP_INDIRECT_BUFFER))
                continue;
            const auto& use = uses[i];
            const auto at = " before pass " + std::to_string(i);
            for (const auto id : use.sampled) {
                auto& m = memory[id];
                if (m.written && !m.landed)
                    return "a sampled write is still in the CCU" + at;
                if (m.written && uche_done < m.landed)
                    return "UCHE may hold the sampled memory as it was" + at;
                m.sampled = now;
            }
            if (use.binding != bound && last_draw) {
                for (const auto& [id, m] : memory)
                    if (m.written && !m.landed)
                        return "the attachments change over a dirty CCU" + at;
                uint64_t landed = 0;
                for (const auto& [id, m] : memory)
                    landed = std::max(landed, m.landed);
                if (std::min(ccu_done[0], ccu_done[1]) < landed)
                    return "the CCU may hold lines of the last attachments" + at;
            }
            bound = use.binding;
            for (const auto id : use.written) {
                auto& m = memory[id];
                if (m.sampled && m.sampled != now && idle < m.sampled)
                    return "an attachment may still be sampled" + at;
                m.written = now, m.landed = 0;
            }
            last_draw = now;
        }
    }
    for (const auto& [id, m] : memory)
        if (m.written && !m.landed)
            return "the job ends with a dirty CCU";
    return {};
}

// ---- What a boundary has -------------------------------------------------------------------------------------

std::string sync_name(const Packet& p)
{
    for (const auto& [event, name] : {std::pair<uint32_t, const char*>{CCU_CLEAN_COLOR, "C"}, {CCU_CLEAN_DEPTH, "D"},
             {CCU_INVALIDATE_COLOR, "c"}, {CCU_INVALIDATE_DEPTH, "d"}, {CACHE_CLEAN, "U"}, {CACHE_INVALIDATE7, "u"}})
        if (is_event(p, event))
            return name;
    return is_op(p, CP_WAIT_FOR_IDLE) ? "w" : "";
}

// The synchronization packets between the draws of one pass and of the next: clean, invalidate (lower case) and wait.
std::string between(const Words& older, const Words& newer)
{
    std::string text;
    bool behind = false;
    for (const auto& p : packets(older)) {
        if (behind)
            text += sync_name(p);
        behind |= is_op(p, CP_INDIRECT_BUFFER);
    }
    text += "|";
    for (const auto& p : packets(newer)) {
        if (is_op(p, CP_INDIRECT_BUFFER))
            break;
        text += sync_name(p);
    }
    return text;
}
const std::string every = "CDUwuw|CDcdUuw", once = "CDUw|cdUuw", none = "CDUw|";

// Only the headers that stand for the omitted packets may differ from what was encoded.
void same_words(const Words& encoded, const Words& ran, const std::string& what)
{
    bool same = encoded.size() == ran.size();
    auto restored = ran;
    if (same)
        for (const auto& p : packets(ran)) {
            if (!is_op(p, CP_NOP))
                continue;
            const auto at = size_t(p.payload.data() - ran.data()) - 1;
            if (encoded[at] == ran[at])
                continue;
            for (const auto& gone : packets(std::span(encoded).subspan(at, 1 + p.payload.size())))
                same &= !sync_name(gone).empty();
            restored[at] = encoded[at];
        }
    check(same && restored == encoded, what + ": a word outside the omitted synchronization changed");
}

// ---- The passes ----------------------------------------------------------------------------------------------

struct Image {
    RenderBuffer buffer;
    unsigned memory;
    uint64_t offset = 0;
};

struct Pass {
    std::string name;
    RenderCommands commands;
    PassUse use;
    Words encoded; // the primary before any submission, without its time stamps
    uint64_t child = 0;
};

struct Bench {
    explicit Bench(std::span<const uint8_t> library)
        : io(std::make_shared<RetryTransport>()), engine(std::make_unique<DirectRenderEngine>(io, render_aperture)), library(library)
    {
        io->mock.set_record_ibs(true);
        io->record_manifests = true;
        vertices = buffer(*engine, quad);
        for (const auto* name : {"flat_fs", "texel_buffer_fs", "store_fs", "fbf_accum_fs"})
            for (const bool z : {false, true}) {
                auto desc = pipeline(library, std::string_view(name) == "texel_buffer_fs" || std::string_view(name) == "flat_fs" ?
                                     "mesh_vs" : "quad_vs", name, rop::PixelFormat::BGRA8Unorm);
                if (z)
                    desc.formats.depth_format = uint32_t(rop::PixelFormat::Depth32Float);
                programs[name][z] = engine->create_render_pipeline(desc);
            }
    }
    Image image(size_t bytes = 8192) { return {engine->allocate(bytes), memories++}; }
    RenderPass pass(const Image& target) const
    {
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
        pass.colors[0] = color(target.buffer, 256);
        pass.colors[0]->backing.storage.offset = target.offset;
        pass.colors[0]->backing.storage.length = 8192;
        pass.colors[0]->load = tiler::LoadAction::Load;
        return pass;
    }
    Pass draw(std::string name, const RenderPass& pass, std::vector<Image> written, std::vector<Image> sampled = {},
              const char* fragment = nullptr)
    {
        RenderEncoder encoder(pass);
        const bool z = pass.depth.has_value();
        const char* entry = fragment ? fragment : sampled.empty() ? "flat_fs" : "texel_buffer_fs";
        encoder.set_pipeline(programs.at(entry)[z]);
        encoder.vertex().buffers[0] = {vertices};
        if (z)
            encoder.state().depth_stencil = {true, rop::CompareFunction::Less};
        if (fragment)
            encoder.fragment().buffers[4] = {engine->allocate(4096)};
        for (const auto& source : sampled) {
            encoder.set_texture(RenderStage::Fragment, 2, SampledTexelBuffer{{source.buffer, source.offset},
                {.format = tex::Format::rgba32_float, .element_count = 4}});
            encoder.draw({.vertex_count = 3, .instance_count = 1});
        }
        if (sampled.empty())
            encoder.draw({.vertex_count = 3, .instance_count = 1});
        Pass result{std::move(name), engine->encode(encoder), {}, {}};
        for (const auto& image : written) {
            result.use.written.push_back(image.memory);
            result.use.binding += std::to_string(image.buffer.gpu_address() + image.offset) + " ";
        }
        for (const auto& image : sampled)
            result.use.sampled.push_back(image.memory);
        const auto streams = result.commands.streams();
        require(streams.size() == 1, "a pass is one chunk");
        result.encoded = unstamped(streams[0].primary);
        result.child = child_of(result.encoded);
        return result;
    }
    static uint64_t child_of(std::span<const uint32_t> words)
    {
        for (const auto& p : packets(words))
            if (is_op(p, CP_INDIRECT_BUFFER))
                return p.payload[0] | uint64_t(p.payload[1]) << 32;
        return 0;
    }
    // Submits the passes as one queue does and gives the primaries that ran.
    std::vector<Words> run(std::span<const Pass> passes, bool pipelined = true)
    {
        const auto before = io->mock.executed_ibs().size();
        for (const auto& pass : passes)
            if (pipelined)
                engine->submit_pipelined(pass.commands);
            else
                require(engine->submit(pass.commands) != 0, "a job of its own");
        engine->drain();
        auto all = io->mock.executed_ibs();
        all.erase(all.begin(), all.begin() + ptrdiff_t(before));
        return all;
    }

    std::shared_ptr<RetryTransport> io;
    std::unique_ptr<DirectRenderEngine> engine;
    std::span<const uint8_t> library;
    RenderBuffer vertices;
    std::map<std::string, std::array<RenderPipeline, 2>> programs;
    unsigned memories = 1;
};

// Runs a group as one job: the expected packets at each boundary, every child once and in order, no other word changed, and
// no stale line in the model.
std::vector<Words> group(Bench& t, const std::string& name, std::span<const Pass> passes, std::initializer_list<std::string> expected)
{
    const auto jobs = t.io->mock.stats().submitted;
    const auto ran = t.run(passes);
    check(t.io->mock.stats().submitted == jobs + 1 && ran.size() == passes.size(), name + ": one job of all passes");
    if (ran.size() != passes.size())
        return ran;
    std::vector<PassUse> uses;
    for (size_t i = 0; i < ran.size(); ++i) {
        same_words(passes[i].encoded, ran[i], name + " pass " + std::to_string(i));
        check(Bench::child_of(ran[i]) == passes[i].child, name + ": pass " + std::to_string(i) + " runs its own draws");
        uses.push_back(passes[i].use);
    }
    size_t i = 0;
    for (const auto& want : expected) {
        const auto got = between(ran[i], ran[i + 1]);
        std::printf("%-34s %-14s -> %-14s %-15s %s\n", name.c_str(), passes[i].name.c_str(), passes[i + 1].name.c_str(), got.c_str(),
                    got == every ? "all" : got == once ? "one transition" : got == none ? "same attachments" : "other");
        check(got == want, name + ": " + passes[i].name + " -> " + passes[i + 1].name + " has " + got + ", wanted " + want);
        ++i;
    }
    const auto stale = follow(ran, uses);
    check(stale.empty(), name + ": " + stale);
    return ran;
}

// ---- Boundaries by reason ------------------------------------------------------------------------------------

void boundaries(std::span<const uint8_t> library)
{
    Bench t(library);
    const auto a = t.image(), b = t.image(), c = t.image(), wide = t.image(3 * 8192);
    const auto to = [&](const std::string& name, const Image& target, std::vector<Image> sampled = {}, const char* fragment = nullptr) {
        return t.draw(name, t.pass(target), {target}, std::move(sampled), fragment);
    };
    group(t, "independent", std::array{to("a", a), to("b", b), to("a", a), to("c", c)}, {once, once, once});
    group(t, "same attachments", std::array{to("a", a), to("a", a), to("a", a)}, {none, none});
    group(t, "read after write", std::array{to("a", a), to("b from a", b, {a})}, {every});
    group(t, "write after read", std::array{to("b from a", b, {a}), to("a", a)}, {every});
    group(t, "a write read two passes later", std::array{to("a", a), to("c", c), to("b from a", b, {a})}, {once, once});
    group(t, "a write read behind a shared one", std::array{to("a", a), to("c", c), to("c from a", c, {a}), to("b from c", b, {c})},
          {once, none, every});

    // Two windows of one BO may share a tile or a compression block, and an access names the BO, not the window.
    auto left = wide, right = wide;
    right.offset = 2 * 8192;
    group(t, "two windows of one BO", std::array{to("left", left), to("right", right), to("b from left", b, {left})}, {every, every});

    // Compression flags of two images in one BO.
    const auto layout = tex::TextureLayout::create({.format = tex::Format::bgra8_unorm, .mode = tex::LayoutMode::ubwc,
        .width = 256, .height = 256});
    const auto& mip = layout.mips().front();
    require(mip.mode == tex::LayoutMode::ubwc, "a compressed image");
    const auto flags = t.image(1u << 16), ca = t.image(layout.size_bytes()), cb = t.image(layout.size_bytes());
    const auto compressed = [&](const char* name, const Image& target, uint64_t offset) {
        auto pass = t.pass(target);
        pass.width = pass.height = 256;
        pass.colors[0]->backing = {.storage = {target.buffer, mip.offset, mip.slice_bytes}, .row_pitch = mip.row_pitch,
            .layer_stride = layout.layer_stride(0), .tiled = true,
            .flags = SurfaceFlags{{flags.buffer, offset, mip.flag_slice_bytes}, mip.flag_pitch, layout.flag_layer_stride()}};
        return t.draw(name, pass, {target, flags});
    };
    group(t, "flags in one BO", std::array{compressed("a", ca, 0), compressed("b", cb, 1u << 15)}, {every});
    group(t, "flags of the same image", std::array{compressed("a", ca, 0), compressed("a", ca, 0)}, {none});

    // The same pages under two GPU addresses, and different pages.
    const auto import = [&](const HostSpan& span, uint64_t tag, unsigned memory) {
        return Image{t.engine->import(span.span, span.owner, false, tag), memory};
    };
    const HostSpan pages(8192), others(8192);
    const auto first = import(pages, 0x61, 901), second = import(pages, 0x62, 901), other = import(others, 0x63, 902);
    check(first.buffer.gpu_address() != second.buffer.gpu_address(), "the aliases have two addresses");
    group(t, "pages under two addresses", std::array{to("one", first), to("b from two", b, {second}), to("one", first)}, {every, every});
    group(t, "attachments on the same pages", std::array{to("one", first), to("two", second)}, {every});
    group(t, "imports of other pages", std::array{to("one", first), to("b from other", b, {other})}, {once});

    // Depth attachments. A loaded depth has no LRZ; a cleared one has, and a clear is work of its own.
    const auto depth_a = depth(*t.engine, 64, 32), depth_b = depth(*t.engine, 64, 32);
    const auto with_depth = [&](const char* name, const Image& target, Attachment z, unsigned memory, tiler::LoadAction load) {
        auto pass = t.pass(target);
        z.load = load;
        pass.depth = z;
        return t.draw(name, pass, {target, {z.backing.storage.buffer, memory}});
    };
    const auto L = tiler::LoadAction::Load, K = tiler::LoadAction::Clear;
    group(t, "other depth", std::array{with_depth("a z", a, depth_a, 911, L), with_depth("b y", b, depth_b, 912, L)}, {once});
    group(t, "one depth, other colour", std::array{with_depth("a z", a, depth_a, 911, L), with_depth("b z", b, depth_a, 911, L)}, {every});
    {
        const auto ran = group(t, "a cleared depth", std::array{to("c", c), with_depth("a z clear", a, depth_a, 911, K), to("b", b)}, {});
        check(ran.size() == 3 && has_event(ran[1], LRZ_CLEAR) && between(ran[0], ran[1]).starts_with(every) &&
              between(ran[1], ran[2]).ends_with(every), "a pass that clears depth keeps its LRZ and every packet around it: " +
              between(ran[0], ran[1]) + " " + between(ran[1], ran[2]));
    }

    // A shader that writes, reads its own target or needs private memory.
    const auto fetch = to("fetch a", a, {}, "fbf_accum_fs");
    group(t, "a shader write", std::array{to("a", a), to("b stores", b, {}, "store_fs"), to("c", c)}, {every, every});
    group(t, "framebuffer fetch", std::array{to("b", b), fetch, to("c", c)}, {every, every});
    auto cleared = t.pass(b);
    cleared.colors[0]->load = K;
    group(t, "a clear", std::array{to("a", a), t.draw("b clear", cleared, {b}), to("c", c)}, {});
    {
        // One command buffer: the words, the time stamps and the descriptors of its passes lie in one BO.
        std::vector<Pass> passes;
        {
            RenderResidencyScope scope(std::make_shared<int>(0));
            passes.push_back(to("a", a));
            passes.push_back(to("b", b));
            passes.push_back(to("c from a", c, {a}));
        }
        group(t, "one command buffer's arena", passes, {once, once});
    }
    t.engine->drain();
    check(t.io->mock.violations().empty(), "no job outlived its memory");
}

// ---- The model finds a missing packet ------------------------------------------------------------------------

void controls(std::span<const uint8_t> library)
{
    Bench t(library);
    const auto a = t.image(), b = t.image(), c = t.image();
    const std::array passes{t.draw("a", t.pass(a), {a}), t.draw("c", t.pass(c), {c}), t.draw("b from a", t.pass(b), {b}, {a})};
    const auto ran = t.run(passes);
    require(ran.size() == 3, "three passes ran");
    std::vector<PassUse> uses;
    for (const auto& pass : passes)
        uses.push_back(pass.use);
    check(follow(ran, uses).empty(), "the control group is good as it ran");
    const auto without = [&](std::initializer_list<size_t> where, bool behind, std::initializer_list<uint32_t> events, bool wait) {
        auto broken = ran;
        for (const auto pass : where) {
            bool draws = false;
            for (const auto& p : packets(ran[pass])) {
                draws |= is_op(p, CP_INDIRECT_BUFFER);
                const auto at = size_t(p.payload.data() - ran[pass].data()) - 1;
                const bool gone = (wait && is_op(p, CP_WAIT_FOR_IDLE)) ||
                    std::ranges::any_of(events, [&](uint32_t event) { return is_event(p, event); });
                if (draws == behind && gone)
                    broken[pass][at] = pm4_pkt7_hdr(CP_NOP, uint32_t(p.payload.size()));
            }
        }
        return follow(broken, uses);
    };
    struct Control {
        const char* name;
        std::string found;
    };
    // The third pass samples what the first wrote. All that keeps it right is one of each packet at every boundary.
    for (const auto& [name, found] : {
             Control{"the wait of a head", without({2}, false, {}, true)},
             // The first head behind the write counts, the next one repeats it.
             {"UCHE's invalidates", without({1, 2}, false, {CACHE_INVALIDATE7}, false)},
             {"the CCU's invalidate", without({1}, false, {CCU_INVALIDATE_COLOR}, false)},
             {"the clean behind the draws", without({0}, true, {CCU_CLEAN_COLOR}, false)},
             {"the wait behind the draws", without({0}, true, {}, true)},
             {"the last clean of the job", without({2}, true, {CCU_CLEAN_COLOR}, false)}}) {
        std::printf("without %-28s %s\n", name, found.empty() ? "not noticed" : found.c_str());
        check(!found.empty(), std::string("the model must notice the loss of ") + name);
    }
}

// ---- Every order of a few passes -----------------------------------------------------------------------------

void orders(std::span<const uint8_t> library)
{
    Bench t(library);
    const auto a = t.image(), b = t.image(), c = t.image();
    // A pass object may be in a job only once, so each place in the job has its own.
    std::array<std::vector<Pass>, 4> places;
    for (auto& place : places) {
        place.push_back(t.draw("a", t.pass(a), {a}));
        place.push_back(t.draw("b", t.pass(b), {b}));
        place.push_back(t.draw("b from a", t.pass(b), {b}, {a}));
        place.push_back(t.draw("a from b", t.pass(a), {a}, {b}));
        place.push_back(t.draw("c from a", t.pass(c), {c}, {a}));
        place.push_back(t.draw("a stores", t.pass(a), {a}, {}, "store_fs"));
    }
    std::map<std::string, unsigned> counts;
    unsigned jobs = 0;
    const size_t n = places[0].size();
    for (size_t code = 0; code < n * n * n * n; ++code) {
        std::vector<Pass> passes;
        for (size_t i = 0, rest = code; i < places.size(); ++i, rest /= n)
            passes.push_back(places[i][rest % n]);
        const auto ran = t.run(passes);
        std::vector<PassUse> uses;
        for (const auto& pass : passes)
            uses.push_back(pass.use);
        std::string name;
        for (const auto& pass : passes)
            name += pass.name + ", ";
        if (ran.size() != passes.size()) {
            check(false, name + "not every pass ran");
            continue;
        }
        const auto stale = follow(ran, uses);
        check(stale.empty(), name + stale);
        for (size_t i = 0; i < ran.size(); ++i) {
            same_words(passes[i].encoded, ran[i], name);
            if (i)
                ++counts[between(ran[i - 1], ran[i])];
        }
        ++jobs;
    }
    std::printf("orders: %u jobs of four passes;", jobs);
    for (const auto& [text, count] : counts)
        std::printf(" %s x%u", text.c_str(), count);
    std::printf("\n");
}

// ---- Where a job ends, and what a job leaves behind ----------------------------------------------------------

void ends(std::span<const uint8_t> library)
{
    Bench t(library);
    const auto a = t.image(), b = t.image();
    const auto make = [&](unsigned count) {
        std::vector<Pass> passes;
        for (unsigned i = 0; i < count; ++i)
            passes.push_back(i & 1 ? t.draw("b", t.pass(b), {b}) : t.draw("a", t.pass(a), {a}));
        return passes;
    };
    const auto whole = [&](const std::vector<Pass>& passes, const std::vector<Words>& ran, const std::string& what) {
        check(ran.size() == passes.size(), what + ": every pass ran once");
        for (size_t i = 0; i < std::min(ran.size(), passes.size()); ++i)
            check(ran[i] == passes[i].encoded, what + ": pass " + std::to_string(i) + " has every packet");
    };
    const auto once_all = [&](const std::vector<Words>& ran, size_t first, size_t last, const std::string& what) {
        for (size_t i = first; i + 1 < last; ++i)
            check(between(ran[i], ran[i + 1]) == once, what + ": boundary " + std::to_string(i) + " is " + between(ran[i], ran[i + 1]));
    };
    // More passes than one job takes: the boundary between two jobs has every packet.
    {
        const auto passes = make(NativeAdrenoAbiMaxBuffers + 7);
        t.io->manifests.clear();
        const auto ran = t.run(passes);
        check(ran.size() == passes.size() && t.io->manifests.size() >= 2, "a frame past one job takes several");
        size_t at = 0;
        for (const auto& job : t.io->manifests) {
            const size_t end = at + job.buffer_count;
            if (end > ran.size())
                break;
            once_all(ran, at, end, "inside a job");
            if (end < ran.size())
                check(between(ran[end - 1], ran[end]) == every, "between two jobs every packet stays");
            at = end;
        }
        check(at == ran.size(), "the jobs hold every pass once");
        // The same passes again, each in a job of its own, and then as before.
        whole(passes, t.run(passes, false), "a job of its own after a batch");
        const auto again = t.run(passes);
        check(again == ran, "the batch comes out the same a second time");
        for (const auto& pass : passes)
            require(!pass.commands.streams().empty(), "the commands are kept");
    }
    // The kernel's ring has no room for a while: the job goes in whole, later.
    {
        const auto passes = make(6);
        t.io->busy_submits = 3;
        const auto jobs = t.io->mock.stats().submitted;
        const auto ran = t.run(passes);
        check(t.io->busy_submits == 0 && t.io->mock.stats().submitted == jobs + 1 && ran.size() == passes.size(),
              "a refused job is offered again, not split");
        once_all(ran, 0, ran.size(), "after Busy");
        Bench narrow(library);
        narrow.io->ring_words = 64 + 4 * 6;
        const auto x = narrow.image(), y = narrow.image();
        std::vector<Pass> many;
        for (unsigned i = 0; i < 18; ++i) {
            const auto& target = i & 1 ? y : x;
            many.push_back(narrow.draw(i & 1 ? "y" : "x", narrow.pass(target), {target}));
        }
        std::vector<Words> all;
        for (unsigned i = 0; i < 18; i += 6) {
            for (const auto& pass : std::span(many).subspan(i, 6))
                narrow.engine->submit_pipelined(pass.commands);
            narrow.engine->submit_queued();
        }
        narrow.engine->drain();
        all = narrow.io->mock.executed_ibs();
        check(all.size() == 18 && narrow.io->mock.stats().submitted == 3, "a ring of one job takes them in turn");
        for (unsigned i = 0; i + 6 <= all.size(); i += 6) {
            once_all(all, i, i + 6, "in a full ring");
            if (i)
                check(between(all[i - 1], all[i]) == every, "over the ring's turn every packet stays");
        }
    }
    // A copy or a tile pass between two passes: they keep every packet beside it.
    {
        const auto first = make(1), last = make(1);
        const auto before = t.io->mock.executed_ibs().size();
        t.engine->submit_pipelined(first[0].commands);
        const auto source = t.engine->allocate(4096), destination = t.engine->allocate(4096);
        const std::array copies{Blit{.source = {source}, .destination = {destination}, .row_bytes = 256}};
        t.engine->blit(copies);
        t.engine->submit_pipelined(last[0].commands);
        t.engine->drain();
        const auto ran = t.io->mock.executed_ibs();
        check(ran.size() == before + 3 && ran[before] == first[0].encoded && ran[before + 2] == last[0].encoded,
              "a copy between two passes leaves them as encoded");
        auto tiled = t.pass(b);
        tiled.mode = Mode::Gmem;
        const std::array mixed{t.draw("a", t.pass(a), {a}), t.draw("tiles", tiled, {b}), t.draw("a", t.pass(a), {a})};
        const auto tiles = t.run(mixed);
        check(tiles.size() == 3 && tiles[0] == mixed[0].encoded && tiles[1] == mixed[1].encoded && tiles[2] == mixed[2].encoded,
              "a tile pass and its neighbours stay as encoded");
    }
    t.engine->drain();
    check(t.io->mock.violations().empty(), "no job outlived its memory");
}

// ---- What a job tells the kernel about memory ----------------------------------------------------------------

struct JobRecorder final : piano::a830::detail::Transport {
    test::GraphicsMock mock;
    struct Job {
        NativeAdrenoSubmitCommands commands{};
        std::vector<uint64_t> pins;
    };
    std::vector<Job> jobs;
    bool idle = false; // answers a job without running it, for measuring
    uint64_t fence = 1u << 20;

    IOReturn call(unsigned method, const void* in, size_t size, void* out, size_t* used) override
    {
        if (idle && method == NativeAdrenoMethodSubmitJob) {
            static_cast<NativeAdrenoAbiSubmitReply*>(out)->fence = ++fence;
            *used = sizeof(NativeAdrenoAbiSubmitReply);
            return kIOReturnSuccess;
        }
        if (idle && method == NativeAdrenoMethodWaitFence)
            return kIOReturnSuccess;
        if (method == NativeAdrenoMethodSubmitJob) {
            NativeAdrenoAbiSubmitJob head{};
            uint64_t at = 0;
            require(NativeAdrenoSubmitJobLayout(in, size, head, at), "a well-formed record");
            Job job{decode_job(in, size).commands, std::vector<uint64_t>(head.pin_count)};
            std::memcpy(job.pins.data(), static_cast<const std::byte*>(in) + at, job.pins.size() * sizeof(uint64_t));
            jobs.push_back(std::move(job));
        }
        return mock.call(method, in, size, out, used);
    }
    IOReturn map_cpu(unsigned token, bool coherent, uintptr_t& address, size_t& bytes) override
    {
        return mock.map_cpu(token, coherent, address, bytes);
    }
    IOReturn unmap_cpu(unsigned token, uintptr_t address) override { return mock.unmap_cpu(token, address); }
};

// The rule written out plainly from the accesses: writes other work can see first, then every other BO, each once and in
// order; the pins are all BOs but the executed ones.
void manifests()
{
    using namespace piano::a830::render::detail;
    constexpr uint32_t read = NativeAdrenoAccessFlagRead, write = NativeAdrenoAccessFlagWrite;
    constexpr uint32_t capacity = NativeAdrenoAbiMaxAccesses;
    auto io = std::make_shared<JobRecorder>();
    std::vector<uint32_t> words;
    {
        DirectRenderEngine source(io, render_aperture);
        RenderPass pass{.width = 8, .height = 8};
        pass.colors[0] = color(source.allocate(4096), 32);
        words = unstamped(source.encode(RenderEncoder(pass)).streams().front().primary);
    }
    auto device = std::make_shared<Device>(io, render_aperture);
    std::vector<std::shared_ptr<Allocation>> bos;
    for (unsigned i = 0; i < 2 * capacity; ++i)
        bos.push_back(device->allocate(4096 * (1 + i % 3)));
    using Uses = std::vector<std::pair<unsigned, uint32_t>>;
    const auto job = [&](const char* name, const std::vector<Uses>& passes, bool blit = false) {
        std::vector<std::shared_ptr<Commands>> all;
        std::vector<PendingSubmission> retired;
        for (const auto& uses : passes) {
            auto commands = std::make_shared<Commands>();
            commands->device = device;
            auto& chunk = commands->chunks.emplace_back();
            chunk.batchable = true;
            for (const auto& [bo, flags] : uses)
                chunk.accesses.push_back({bos[bo], flags});
            if (blit) {
                commands->blit_writeback = device->take_transient(4, false, true);
                chunk.accesses.push_back({commands->blit_writeback, write});
            }
            device->finish_copy_chunk(*commands, chunk, words);
            all.push_back(commands);
        }
        std::vector<std::array<uint64_t, 3>> want;
        std::set<uint64_t> named, executed, pins;
        bool complete = true;
        for (const auto& commands : all)
            executed.insert(commands->chunks[0].wire.buffers[0].handle);
        for (const bool writes : {true, false})
            for (const auto& commands : all) {
                const auto primary = commands->chunks[0].wire.buffers[0].handle;
                for (const auto& access : commands->chunks[0].accesses) {
                    const auto& bo = *access.allocation;
                    if (bo.handle != primary)
                        pins.insert(bo.handle);
                    const bool seen = (access.flags & write) && bo.handle != primary && access.allocation != commands->blit_writeback;
                    if (seen != writes || named.contains(bo.handle) || (!complete && !writes))
                        continue;
                    if (want.size() == capacity) {
                        complete &= !writes;
                        continue;
                    }
                    named.insert(bo.handle);
                    want.push_back({bo.handle, bo.mapped / 4096 | read | (writes ? write : 0u), bo.tag});
                }
            }
        io->jobs.clear();
        for (const auto& commands : all)
            device->execute(commands, retired, true);
        device->submit_queued(retired);
        require(io->jobs.size() == 1, "one job");
        const auto& got = io->jobs[0];
        bool same = got.commands.access_count == want.size() && got.commands.buffer_count == all.size() &&
            bool(got.commands.manifest_flags & NativeAdrenoManifestFlagComplete) == complete;
        for (uint32_t i = 0; same && i < want.size(); ++i) {
            const auto& entry = got.commands.accesses[i];
            same = entry.handle == want[i][0] && entry.pages_and_flags == want[i][1] && entry.offset_pages == 0;
        }
        const bool pinned = got.pins == std::vector<uint64_t>(pins.begin(), pins.end());
        std::printf("manifest %-32s %2zu passes, %3zu of %3zu BOs named, %zu pins%s\n", name, all.size(), want.size(),
                    pins.size() + executed.size(), got.pins.size(), complete ? "" : ", incomplete");
        check(same, std::string(name) + ": the record names the writes first, then the reads");
        check(pinned, std::string(name) + ": the pins are every BO the job does not execute");
        device->drain_pending(retired);
    };
    const auto many = [&](unsigned first, unsigned count, uint32_t flags) {
        Uses uses;
        for (unsigned i = 0; i < count; ++i)
            uses.push_back({first + i, flags});
        return uses;
    };
    const auto rw = read | write;
    job("reads and writes", {{{0, rw}, {1, read}, {2, read}}, {{3, rw}, {0, read}, {4, read}}, {{5, rw}, {3, read}}});
    job("a read that is written later", {{{1, read}, {0, rw}}, {{0, read}, {1, rw}}, {{1, rw}, {0, rw}}});
    job("one BO twice in a pass", {{{0, read}, {0, rw}, {1, read}}, {{1, read}, {1, read}}});
    job("reads that do not all fit", {many(0, 30, read), many(20, 50, read), many(70, 3, rw)});
    job("as many writes as entries", {many(0, 30, rw), many(30, 30, rw), many(60, 9, read)});
    job("one write too many", {many(0, 30, rw), many(30, 31, rw), many(61, 3, read)});
    job("copies with their private word", {{{0, read}, {1, rw}}, {{1, read}, {2, rw}}}, true);
}

// ---- Cost ----------------------------------------------------------------------------------------------------

uint64_t instructions()
{
    rusage_info_v4 usage{};
    require(proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&usage)) == 0, "this process's counters");
    return usage.ri_instructions;
}

// Instructions of this process to put one job of 48 passes together, over a kernel that answers at once.
void bench(std::span<const uint8_t> library)
{
    for (const auto& [name, targets, sources] : {std::tuple{"other targets, 4 textures", 6u, 4u}, {"other targets, 16 textures", 6u, 16u},
                                                {"one target, 4 textures", 1u, 4u}}) {
        auto io = std::make_shared<JobRecorder>();
        DirectRenderEngine engine(io, render_aperture);
        const auto vertices = buffer(engine, quad);
        const auto program = engine.create_render_pipeline(pipeline(library, "mesh_vs", "texel_buffer_fs", rop::PixelFormat::BGRA8Unorm));
        std::vector<RenderBuffer> images, textures;
        for (unsigned i = 0; i < targets; ++i)
            images.push_back(engine.allocate(8192));
        for (unsigned i = 0; i < 48; ++i)
            textures.push_back(engine.allocate(4096));
        const auto encode = [&] {
            RenderResidencyScope scope(std::make_shared<int>(0));
            std::vector<RenderCommands> passes;
            for (unsigned i = 0; i < 48; ++i) {
                RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
                pass.colors[0] = color(images[i % targets], 256);
                pass.colors[0]->load = tiler::LoadAction::Load;
                RenderEncoder encoder(pass);
                encoder.set_pipeline(program);
                encoder.vertex().buffers[0] = {vertices};
                for (unsigned k = 0; k < sources; ++k) {
                    encoder.set_texture(RenderStage::Fragment, 2, SampledTexelBuffer{{textures[(i + k) % textures.size()]},
                        {.format = tex::Format::rgba32_float, .element_count = 4}});
                    encoder.draw({.vertex_count = 3, .instance_count = 1});
                }
                passes.push_back(engine.encode(encoder));
            }
            return passes;
        };
        for (unsigned i = 0; i < 4; ++i)
            (void)encode();
        io->idle = true;
        std::vector<uint64_t> encoding, sending;
        for (unsigned round = 0; round < 60; ++round) {
            const auto start = instructions();
            const auto passes = encode();
            const auto encoded = instructions();
            for (const auto& commands : passes)
                engine.submit_pipelined(commands);
            const auto queued = instructions();
            engine.submit_queued();
            sending.push_back(instructions() - queued);
            encoding.push_back(encoded - start);
            engine.drain();
        }
        std::ranges::sort(encoding);
        std::ranges::sort(sending);
        std::printf("bench %-28s encode %8llu, job %7llu instructions (median of 60; job min %llu, max %llu)\n", name,
                    encoding[30], sending[30], sending.front(), sending.back());
        io->idle = false;
    }
}

} // namespace

int main(int argc, char** argv)
{
    @autoreleasepool {
        try {
            require(argc >= 2, "usage: edges DirectRenderTests.metallib [bench]");
            const auto library = read_file(argv[1]);
            if (argc > 2) {
                bench(library);
                return 0;
            }
            boundaries(library);
            controls(library);
            orders(library);
            ends(library);
            manifests();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "FAIL %s\n", error.what());
            return 1;
        }
    }
    std::printf("edges: %d wrong\n", failures);
    return failures != 0;
}
