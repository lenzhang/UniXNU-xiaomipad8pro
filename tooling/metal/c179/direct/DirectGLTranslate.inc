// Part of DirectGLCompiler.inc (inside its anonymous namespace): inputs, the content cache, the translation.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

constexpr uint32_t directGLLimit = 64u << 20;
constexpr NSUInteger directGLCacheEntries = 256;
// The renderer's helper bodies (gld_air.*), linked into a translation that calls any of them.
constexpr char directGLBuiltinsPath[] =
    "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/Resources/GLDBuiltins.bc";

// Translations by content: the SHA-256 of stage, record and plugin data -> AIR and the generator's return data.
// Never destroyed: a translation can outlive the caller that stopped waiting for it.
struct DirectGLCache {
    NSMutableDictionary<NSData*, NSArray*>* entries;
    NSMutableArray<NSData*>* order;
};
[[clang::no_destroy]] static DirectGLCache* const directGLCache =
    new DirectGLCache{[NSMutableDictionary dictionary], [NSMutableArray array]};
// The compiler is used by one translation at a time; a job that outlives its caller keeps the lock until it ends.
[[clang::no_destroy]] static std::timed_mutex directGLLock;

// What one translation produced. Held by the job as well as the caller: a translation that outlives the
// caller's wait writes into its own copy, never into a returned stack frame.
struct DirectGLTranslation {
    NSData* __strong air = nil;
    NSData* __strong info = nil;
    std::string failure;
    std::string difference;
    std::string diagnostic; // what the compiler reported about a record it refused
};

// LLVM's own handling of an error diagnostic ends the process. In a client that would take the application
// down with one bad shader, so every context made here reports through this handler instead and the
// translation is refused.
static thread_local std::string* directGLDiagnostic = nullptr;
static void directGLNoteDiagnostic(void* info, void*)
{
    auto& a = directGLAPIs();
    if (getenv("PIANO_GL_DEBUG")) fprintf(stderr, "gl-debug: diagnostic handler called\n");
    char* text = a.LLVMGetDiagInfoDescription(info);
    if (text) {
        if (directGLDiagnostic) {
            if (!directGLDiagnostic->empty())
                *directGLDiagnostic += "; ";
            *directGLDiagnostic += text;
        }
        a.LLVMDisposeMessage(text);
    }
}

// The renderer's 16-bit input records describe shader values. Vertex buffer offsets, strides and formats
// arrive later on MTLRenderPipelineDescriptor.vertexDescriptor. Compares them with the AIR's own
// air.vertex_input / air.fragment_input (user(slotN)) types: 0 when they agree or the description is empty, 1
// when they differ (the AIR metadata carries the layout the function was generated for, so that is what the
// pipeline is built from), -1 when either side cannot be read. A difference is written for the log.
static int directGLCompareInputs(void* module, const char* stage, NSData* description, std::string& difference)
{
    auto& a = directGLAPIs();
    difference.clear();
    if (!description.length)
        return 0;
    auto children = [&](void* node) {
        std::vector<void*> values;
        if (node && a.LLVMIsAMDNode(node)) {
            const auto n = a.LLVMGetMDNodeNumOperands(node);
            if (n && n <= 65536) {
                values.resize(n);
                a.LLVMGetMDNodeOperands(node, values.data());
            }
        }
        return values;
    };
    auto text = [&](void* value) -> std::string {
        unsigned n = 0;
        const char* p = value && a.LLVMIsAMDString(value) ? a.LLVMGetMDString(value, &n) : nullptr;
        return p ? std::string(p, n) : std::string();
    };
    void* entry = nullptr;
    a.LLVMGetNamedMetadataOperands(module, stage, &entry);
    const auto fields = children(entry);
    if (fields.size() < 3) {
        difference = std::string("the AIR ") + stage + " metadata has no input list";
        return -1;
    }
    std::string slotTypes[64];
    for (void* argument : children(fields[2])) {
        const auto parts = children(argument);
        if (parts.size() < 2)
            continue;
        const auto role = text(parts[1]);
        if (role != "air.vertex_input" && role != "air.fragment_input")
            continue;
        unsigned long long slot = 64;
        std::string name;
        for (size_t i = 2; i < parts.size(); ++i) {
            const auto key = text(parts[i]);
            if (key == "air.arg_type_name" && i + 1 < parts.size())
                name = text(parts[i + 1]);
            if (role == "air.vertex_input" && key == "air.location_index" && i + 1 < parts.size() &&
                a.LLVMIsAConstantInt(parts[i + 1]))
                slot = a.LLVMConstIntGetZExtValue(parts[i + 1]);
            if (role == "air.fragment_input" && key.compare(0, 9, "user(slot") == 0) {
                unsigned n;
                int consumed = 0;
                if (sscanf(key.c_str(), "user(slot%u)%n", &n, &consumed) == 1 && consumed == (int)key.size())
                    slot = n;
            }
        }
        if (slot < 64)
            slotTypes[slot] = name;
    }
    uint16_t count;
    const auto* data = static_cast<const uint8_t*>(description.bytes);
    if (description.length < 2) {
        difference = "the input description holds " + std::to_string(description.length) +
                     " byte(s); its count alone needs 2";
        return -1;
    }
    memcpy(&count, data, 2);
    if (description.length != 2u + 2u * count) {
        difference = "the input description is " + std::to_string(description.length) + " bytes for a count of " +
                     std::to_string(count) + " (2 + 2 x count expected)";
        return -1;
    }
    struct Scalar {
        unsigned first;
        const char* name;
    };
    static const Scalar scalars[] = {
        {MTLDataTypeFloat, "float"}, {MTLDataTypeHalf, "half"},   {MTLDataTypeInt, "int"},
        {MTLDataTypeUInt, "uint"},   {MTLDataTypeShort, "short"}, {MTLDataTypeUShort, "ushort"},
        {MTLDataTypeChar, "char"},   {MTLDataTypeUChar, "uchar"}, {MTLDataTypeBool, "bool"}};
    unsigned differing = 0;
    for (unsigned i = 0; i < count; ++i) {
        uint16_t record;
        memcpy(&record, data + 2 + 2 * i, 2);
        if (record & 3)
            continue; // system semantics are carried by the AIR builtin roles
        const unsigned type = (record >> 2) & 63, slot = (record >> 8) & 63;
        std::string renderer = "type " + std::to_string(type);
        for (auto scalar : scalars)
            if (type >= scalar.first && type < scalar.first + 4) {
                renderer = scalar.name;
                if (type > scalar.first)
                    renderer += std::to_string(type - scalar.first + 1);
                break;
            }
        if (renderer == slotTypes[slot])
            continue;
        if (++differing <= 8) {
            if (differing > 1)
                difference += "; ";
            difference += "slot " + std::to_string(slot) + ": renderer " + renderer + ", AIR " +
                          (slotTypes[slot].empty() ? std::string("none") : slotTypes[slot]);
        }
    }
    if (differing > 8)
        difference += "; and " + std::to_string(differing - 8) + " more";
    return differing ? 1 : 0;
}

#include "DirectGLConvert.inc"
