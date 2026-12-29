// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four functions Metal's compiler service calls, and what the Direct driver asks through them. They run in the
// service's sandbox, one compiler per connection, on several threads.
//
// The four functions and their contract are adapted from yzddmr6/onepluspad-2pro-macos
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/metal/compiler/plugin.cpp, Copyright (c) 2026 yzddMr6 and
// contributors. The compiler behind them is Direct's own.
#include "DirectTargetCodec.hpp"
#include "DirectTargetService.h"

#include <cstdlib>
#include <memory>
#include <mutex>

#define EXPORT extern "C" __attribute__((visibility("default")))

namespace {

using namespace piano::a830::target;

struct Refusal : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Captures {
    std::vector<piano_target_capture> rows;
    std::vector<std::array<std::string, 3>> texts;

    static void add(void* context, const piano_target_capture* v)
    {
        auto& self = *static_cast<Captures*>(context);
        self.rows.push_back(*v);
        self.texts.push_back({std::string(v->isa, v->isa_bytes), std::string(v->stats, v->stats_bytes),
                              std::string(v->row, v->row_bytes)});
    }
};

// The client's options, label and Mesa variables, for one compile on this thread.
class Compile {
public:
    explicit Compile(const Client& client) : scope_(client.options)
    {
        // A service process belongs to one client, whose environment does not change: its variables are read once by
        // Mesa and set once here.
        static std::once_flag once;
        std::call_once(once, [&] {
            for (const auto& variable : client.mesa)
                if (const auto at = variable.find('='); at != std::string::npos)
                    ::setenv(variable.substr(0, at).c_str(), variable.c_str() + at + 1, 1);
        });
        scope_.capture = Captures::add;
        scope_.context = &captures;
        previous_ = piano_target_enter(&scope_);
        label_ = piano_direct_set_compile_label(client.label.empty() ? nullptr : client.label.c_str());
        ablate_ = gfx_set_compile_ablate_mask(client.ablate);
    }
    ~Compile()
    {
        gfx_set_compile_ablate_mask(ablate_);
        piano_direct_set_compile_label(label_);
        piano_target_enter(previous_);
    }
    Captures captures;

private:
    piano_target_scope scope_;
    const piano_target_scope* previous_;
    const char* label_;
    uint32_t ablate_;
};

using Error = std::array<char, 2048>;

struct Function {
    explicit Function(Reader& in) : library(in.view()), name(in.name()) {}
    const char* entry() const { return name ? name->c_str() : nullptr; }
    std::span<const uint8_t> library;
    std::optional<std::string> name;
};

Bytes compile(const Bytes& request);

// Whether a compute variant's code reads buffers as textures.
bool uses_isam(const Bytes& reply)
{
    Reader in(reply);
    check_contract(in);
    for (auto count = in.get<uint32_t>(); count; --count) {
        in.get<uint64_t>(), in.get<uint32_t>();
        in.view(), in.view(), in.view();
    }
    if (in.get<Status>() == Status::refused)
        return false;
    Reader body(in.view());
    return body.get<piano::a830::direct_cache_format::FileHeader>().isam_bindings;
}

// The replies to requests the client makes next, each under the name of its request.
void bring(Writer& out, const std::vector<Bytes>& requests, const std::vector<Bytes>& replies)
{
    out.put(uint32_t(requests.size()));
    for (size_t i = 0; i < requests.size(); ++i) {
        out.put(name_of(requests[i]));
        out.array(replies[i].data(), replies[i].size());
    }
}

void info(Reader& in, Writer& out)
{
    const Function function(in);
    const bool raytracing = in.get<uint32_t>();
    const auto constants = get_constants(in);
    const Links links(in);
    const auto max_threads = in.get<uint32_t>();
    const auto caps = in.get<piano_direct_compute_caps>();
    in.finish();
    piano_direct_compute_info result{};
    Error error{};
    if (piano_direct_linked_air_info(function.library.data(), function.library.size(), function.entry(), raytracing,
                                     constants.data(), constants.size(), links.links.data(), links.links.size(),
                                     max_threads, caps, &result, error.data(), error.size()))
        throw Refusal(error.data());
    out.put(result);
}

void compute(Reader& in, const Client& client, Writer& out)
{
    const Function function(in);
    const auto local = in.get<std::array<uint32_t, 3>>();
    const bool raytracing = in.get<uint32_t>();
    const auto constants = get_constants(in);
    const Links links(in);
    const auto caps = in.get<piano_direct_compute_caps>();
    in.finish();
    struct Translation {
        const Client& client;
        const char* metal_entry;
        Writer& out;
        std::exception_ptr failure;
        std::vector<Bytes> requests{};
    } translation{client, function.entry(), out, {}};
    const auto consume = +[](void* context, const uint32_t* words, size_t count, const char* entry,
                             const piano_direct_air_abi* abi) {
        auto& self = *static_cast<Translation*>(context);
        try {
            self.out.array(words, count);
            self.out.text(entry);
            put_abi(self.out, *abi);
            // The engine compiles the whole grid with every binding at once, and without the texture path (mask 0)
            // where the first took it (Engine::compile_program).
            if (auto code = self.client; code.chip_id) {
                if (code.options.dump_isa)
                    code.label = self.metal_entry;
                for (const uint32_t mask : {UINT32_MAX, 0u})
                    self.requests.push_back(native_request(code, {words, count}, entry, self.metal_entry, abi, mask,
                                                           PIANO_GRID_WHOLE));
            }
            return 0;
        } catch (...) {
            self.failure = std::current_exception();
            return -1;
        }
    };
    Error error{};
    if (piano_direct_translate_linked_air(function.library.data(), function.library.size(), function.entry(),
                                          local.data(), raytracing, constants.data(), constants.size(),
                                          links.links.data(), links.links.size(), caps, consume, &translation,
                                          error.data(), error.size())) {
        if (translation.failure)
            std::rethrow_exception(translation.failure);
        throw Refusal(error.data());
    }
    std::vector<Bytes> replies;
    for (auto& request : translation.requests) {
        replies.push_back(compile(request));
        if (!uses_isam(replies.back()))
            break;
    }
    translation.requests.resize(replies.size());
    bring(out, translation.requests, replies);
}

void native(Reader& in, const Client& client, Writer& out)
{
    const auto words = in.array<uint32_t>();
    const auto entry = in.name(), metal_entry = in.name();
    std::optional<Abi> abi;
    if (in.get<uint32_t>())
        abi.emplace(in);
    const auto allowed_isam = in.get<uint32_t>();
    const auto part = piano_grid_part(in.get<uint32_t>());
    in.finish();
    piano_direct_shader shader{};
    const char* error = nullptr;
    const auto text = [](const std::optional<std::string>& value) { return value ? value->c_str() : nullptr; };
    if (piano_direct_compile_grid_partition_entry(client.chip_id, client.uche_trap, words.data(), words.size(),
                                                  text(entry), text(metal_entry), abi ? &abi->abi : nullptr,
                                                  allowed_isam, part, &shader, &error))
        throw Refusal(error);
    const std::unique_ptr<void, decltype(&std::free)> binary(shader.binary, std::free);
    out.put(piano::a830::direct_cache_format::encode(shader, Name{}));
    out.array(static_cast<const uint8_t*>(shader.binary), shader.binary_bytes);
}

void render(Reader& in, const Client& client, Writer& out)
{
    const Function vertex(in);
    std::optional<Function> fragment;
    if (in.get<uint32_t>())
        fragment.emplace(in);
    gfx_air_options options{};
    options.samples = in.get<uint32_t>();
    const auto colors = in.get<std::array<uint32_t, 8>>();
    std::copy(colors.begin(), colors.end(), options.color_formats);
    const auto rest = in.get<std::array<uint32_t, 3>>();
    options.depth_format = rest[0], options.amplification_max = rest[1], options.amplification_count = rest[2];
    std::optional<gfx_air_tessellation> tessellation;
    if (in.get<uint32_t>())
        options.tessellation = &tessellation.emplace(in.get<gfx_air_tessellation>());
    struct Clear {
        ~Clear() { piano_render_gfx_clear_specialization(); }
    } clear;
    if (in.get<uint32_t>()) {
        const auto vs = get_constants(in);
        const Links vs_links(in);
        const auto fs = get_constants(in);
        const Links fs_links(in);
        if (!piano_render_gfx_specialize(vs.data(), vs.size(), fs.data(), fs.size(), vs_links.links.data(),
                                         vs_links.links.size(), fs_links.links.data(), fs_links.links.size()))
            throw Refusal("invalid Metal graphics function constants or linked libraries");
    }
    in.finish();
    struct Translation {
        const Client& client;
        Writer& out;
        std::exception_ptr failure;
        std::vector<Bytes> requests{};
    } translation{client, out, {}};
    const auto consume = +[](void* context, const gfx_air_stage* const* stages) {
        auto& self = *static_cast<Translation*>(context);
        try {
            put_stages(self.out, stages);
            // The pipeline as written. One whose fragment stage blends asks again with what it blends.
            const gfx_texture_classes ordinary[2]{};
            self.requests.push_back(render_native_request(self.client, stages, ordinary));
            return 0;
        } catch (...) {
            self.failure = std::current_exception();
            return -1;
        }
    };
    Error error{};
    const auto name = [](const std::optional<Function>& f) { return f ? f->entry() : nullptr; };
    if (piano_render_translate_air(vertex.library.data(), vertex.library.size(),
                                   fragment ? fragment->library.data() : nullptr,
                                   fragment ? fragment->library.size() : 0, vertex.entry(), name(fragment), &options,
                                   consume, &translation, error.data(), error.size())) {
        if (translation.failure)
            std::rethrow_exception(translation.failure);
        throw Refusal(error.data());
    }
    bring(out, translation.requests, {compile(translation.requests.front())});
}

void render_native(Reader& in, Writer& out)
{
    const Stages stages(in);
    const auto classes = in.array<gfx_texture_classes>();
    if (classes.size() != 2)
        throw std::runtime_error("a Direct compiler message has not the texture classes of two stages");
    in.finish();
    const char* error = nullptr;
    const auto receive = +[](void* context, const void* bytes, size_t size) {
        const auto* first = static_cast<const uint8_t*>(bytes);
        static_cast<Bytes*>(context)->assign(first, first + size);
    };
    if (!piano_target_pack_native(stages.stages.data(), classes.data(), receive, &out.bytes, &error))
        throw Refusal(error);
}

// One request to one reply. Throws where the answer is not one about the input: another build, no memory.
Bytes compile(const Bytes& request)
{
    Reader in(request);
    check_contract(in);
    const auto kind = in.get<Kind>();
    const auto client = get_client(in);
    Writer body, out;
    std::string refusal;
    auto status = Status::ok;
    Compile scope(client);
    try {
        switch (kind) {
        case Kind::info: info(in, body); break;
        case Kind::compute: compute(in, client, body); break;
        case Kind::native: native(in, client, body); break;
        case Kind::render: render(in, client, body); break;
        case Kind::render_native: render_native(in, body); break;
        default: throw std::runtime_error("the Direct compiler has no request " + std::to_string(uint32_t(kind)));
        }
    } catch (const Refusal& why) {
        status = Status::refused;
        refusal = why.what();
    }
    put_contract(out);
    const auto& captures = scope.captures;
    out.put(uint32_t(captures.rows.size()));
    for (size_t i = 0; i < captures.rows.size(); ++i) {
        out.put(captures.rows[i].key);
        out.put(uint32_t(captures.rows[i].replaces));
        for (const auto& text : captures.texts[i])
            out.text(text);
    }
    out.put(uint32_t(status));
    if (status == Status::refused)
        out.text(refusal);
    else
        out.array(body.bytes.data(), body.bytes.size());
    return std::move(out.bytes);
}

struct Plugin {
    Bytes reply;
    std::string error;
};

} // namespace

EXPORT void* MTLCompilerCreate(const void*, size_t) { return new Plugin; }
EXPORT void MTLCompilerDelete(void* plugin) { delete static_cast<Plugin*>(plugin); }

// The request is the pipeline's key. The bitcode beside it is the driver's carrier function, the same for every request.
EXPORT int MTLCompilerBuildRequestWithSerializedBitcode(void* opaque, const void* key, size_t key_bytes, uint32_t,
                                                        const void*, size_t, const void** binary, size_t* binary_bytes,
                                                        const void** statistics, size_t* statistics_bytes,
                                                        const void** compile_time, size_t* compile_time_bytes,
                                                        const char** error)
{
    auto& plugin = *static_cast<Plugin*>(opaque);
    *binary = *statistics = *compile_time = nullptr;
    *binary_bytes = *statistics_bytes = *compile_time_bytes = 0;
    try {
        const auto* first = static_cast<const uint8_t*>(key);
        plugin.reply = compile(Bytes(first, first + key_bytes));
    } catch (const std::exception& failure) {
        plugin.error = failure.what();
        return *error = plugin.error.c_str(), 1;
    }
    *binary = plugin.reply.data();
    *binary_bytes = plugin.reply.size();
    *error = nullptr;
    return 0;
}

// Called once the reply is on its way.
EXPORT void MTLCompilerReleaseReply(void* plugin) { static_cast<Plugin*>(plugin)->reply = {}; }
