/* SPDX-License-Identifier: MIT */
// uremsweep: standalone arm64 offscreen Metal constant integer division/modulo sweep tool.
// Matches pitchsweep's CLI and report format (--out DIR, summary.txt, failures.tsv, DONE line).
//
// Sweeps udiv, umod, idiv, irem (MSL %), and imod (floor-mod) across:
//   - exact pitchsweep eval_fmt reproduction (gpu_hash + 1u + ((h >> 24) % 254u)),
//   - constants 1..1024 and 2^k +/- 1 (plus 2^k, and negative divisors for signed ops),
//   - operand ranges <2^8 (mask, overflowing imul+shr, sext), <2^16, and full 16/32-bit,
//   - 16-bit (ushort/short) and 32-bit (uint/int) types.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mach/mach_time.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

static double now_sec() {
    static mach_timebase_info_data_t tb{};
    if (!tb.denom) mach_timebase_info(&tb);
    return double(mach_absolute_time()) * double(tb.numer) / double(tb.denom) * 1e-9;
}

static uint32_t modinv32(uint32_t a) {
    uint32_t inv = 1u;
    for (int i = 0; i < 5; ++i)
        inv *= 2u - a * inv;
    return inv;
}

static constexpr uint32_t kOddMul32 = 0x297A2D39u;
static constexpr uint16_t kOddMul16 = 0x2D39u;

static inline uint32_t hash_xy(uint32_t x, uint32_t y, uint32_t salt = 0) {
    uint32_t h = (x + 1u) * 0x9E3779B1u ^ (y + 1u) * 0x85EBCA77u ^ (salt * 0xC2B2AE3Du);
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

enum OpKind { OP_UDIV, OP_UMOD, OP_IDIV, OP_IREM, OP_IMOD };
enum RangeKind { R_U8, R_U8_IMUL, R_S8, R_U16, R_FULL };

static const char* op_name(OpKind op) {
    switch (op) {
    case OP_UDIV: return "udiv";
    case OP_UMOD: return "umod";
    case OP_IDIV: return "idiv";
    case OP_IREM: return "irem";
    case OP_IMOD: return "imod";
    }
    return "?";
}

static bool op_is_signed(OpKind op) {
    return op == OP_IDIV || op == OP_IREM || op == OP_IMOD;
}

static const char* range_name(RangeKind r) {
    switch (r) {
    case R_U8:      return "u8";
    case R_U8_IMUL: return "u8_imul";
    case R_S8:      return "s8";
    case R_U16:     return "u16";
    case R_FULL:    return "full";
    }
    return "?";
}

struct RowSpec {
    std::string path;
    OpKind op;
    uint32_t bits;
    RangeKind range;
};

struct FailureRec {
    std::string path;
    std::string op;
    uint32_t bits = 0;
    std::string range;
    int64_t divisor = 0;
    uint32_t inputRaw = 0;
    uint32_t operand = 0;
    uint32_t expected = 0;
    uint32_t actual = 0;
    std::string note;
};

struct PathStats {
    std::string name;
    uint64_t pass = 0, fail = 0, skip = 0;
    double sec = 0.0;
    bool hasFirst = false;
    FailureRec firstFail{};
};

static std::vector<int64_t> build_constants(bool isSigned, uint32_t bits, bool quick) {
    std::vector<int64_t> out;
    const int64_t maxPos = isSigned ? (bits == 16 ? INT16_MAX : INT32_MAX)
                                    : (bits == 16 ? int64_t(UINT16_MAX) : int64_t(UINT32_MAX));
    const int64_t minNeg = isSigned ? (bits == 16 ? INT16_MIN : INT32_MIN) : 1;

    auto push = [&](int64_t v) {
        if (v == 0 || v < minNeg || v > maxPos) return;
        if (std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    };

    if (quick) {
        for (int64_t c : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 15, 16, 17, 31, 32, 33,
                          63, 64, 65, 127, 128, 129, 226, 227, 228, 248, 249, 250,
                          253, 254, 255, 256, 257, 511, 512, 513, 1023, 1024}) {
            push(c);
            if (isSigned) push(-c);
        }
    } else {
        for (int64_t c = 1; c <= 1024; ++c)
            push(c);
    }

    for (uint32_t k = 1; k <= bits; ++k) {
        int64_t p = int64_t(1ULL << k);
        push(p - 1);
        push(p);
        push(p + 1);
    }

    if (isSigned) {
        for (int64_t c = 1; c <= 32; ++c)
            push(-c);
        for (int64_t c : {-63, -64, -65, -127, -128, -129, -254, -255, -256, -257,
                          -511, -512, -513, -1023, -1024})
            push(c);
        for (uint32_t k = 1; k <= bits; ++k) {
            int64_t p = int64_t(1ULL << k);
            push(-(p - 1));
            push(-p);
            push(-(p + 1));
        }
        push(minNeg);
    }
    return out;
}

static uint32_t apply_range_cpu(uint32_t raw, uint32_t bits, RangeKind r) {
    const uint32_t mask = (bits == 16) ? 0xFFFFu : 0xFFFFFFFFu;
    const uint32_t x = raw & mask;
    switch (r) {
    case R_U8:
        return x & 0xFFu;
    case R_U8_IMUL:
        if (bits == 32) {
            uint32_t t = x * kOddMul32;
            uint32_t h = t ^ (t >> 15);
            return h >> 24;
        } else {
            uint16_t t = uint16_t(uint16_t(x) * kOddMul16);
            uint16_t h = uint16_t(t ^ (t >> 9));
            return uint32_t(h >> 8);
        }
    case R_S8:
        return uint32_t(int32_t(int8_t(x & 0xFFu))) & mask;
    case R_U16:
        return x & 0xFFFFu;
    case R_FULL:
        return x;
    }
    return x;
}

static bool eval_ref(OpKind op, uint32_t bits, uint32_t opndBits, int64_t d, uint32_t& out) {
    const uint32_t mask = (bits == 16) ? 0xFFFFu : 0xFFFFFFFFu;
    const int64_t intMin = (bits == 16) ? INT16_MIN : INT32_MIN;
    if (!op_is_signed(op)) {
        uint64_t n = opndBits & mask;
        uint64_t ud = uint64_t(d) & mask;
        if (ud == 0) return false;
        out = uint32_t((op == OP_UDIV) ? (n / ud) : (n % ud)) & mask;
        return true;
    }
    int64_t n = (bits == 16) ? int64_t(int16_t(uint16_t(opndBits))) : int64_t(int32_t(opndBits));
    if (d == 0 || (n == intMin && d == -1)) return false;
    int64_t r = 0;
    if (op == OP_IDIV) {
        r = n / d;
    } else if (op == OP_IREM) {
        r = n % d;
    } else {
        int64_t rem = n % d;
        r = (rem == 0 || ((n >= 0) == (d >= 0))) ? rem : (rem + d);
    }
    out = uint32_t(r) & mask;
    return true;
}

static std::vector<uint32_t> build_inputs(uint32_t bits, RangeKind r,
                                          const std::vector<int64_t>& batchConsts) {
    std::vector<uint32_t> out;
    const uint32_t mask = (bits == 16) ? 0xFFFFu : 0xFFFFFFFFu;
    auto push = [&](uint32_t v) { out.push_back(v & mask); };

    if (r == R_U8 || r == R_S8) {
        for (uint32_t v = 0; v < 256; ++v)
            push(v | (0xABCD0000u & mask));
        return out;
    }
    if (r == R_U8_IMUL) {
        const uint32_t inv32 = modinv32(kOddMul32);
        const uint16_t inv16 = uint16_t(modinv32(kOddMul16));
        for (uint32_t v = 0; v < 256; ++v) {
            if (bits == 32) {
                push((v << 24) * inv32);
                push(((v << 24) | 0x00FFFFFFu) * inv32);
            } else {
                push(uint16_t(uint16_t(v << 8) * inv16));
                push(uint16_t(uint16_t((v << 8) | 0xFFu) * inv16));
            }
        }
        return out;
    }

    const uint32_t fixed[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 7u, 8u, 15u, 16u, 127u, 128u, 129u,
        226u, 227u, 228u, 248u, 249u, 250u, 253u, 254u, 255u, 256u, 257u,
        511u, 512u, 513u, 1023u, 1024u, 1025u,
        0x7FFEu, 0x7FFFu, 0x8000u, 0x8001u, 0xFFFEu, 0xFFFFu,
        0x10000u, 0x10001u, 0x7FFFFFFEu, 0x7FFFFFFFu, 0x80000000u, 0x80000001u,
        0xFFFFFFFEu, 0xFFFFFFFFu,
        uint32_t(-1), uint32_t(-2), uint32_t(-3), uint32_t(-5), uint32_t(-7),
        uint32_t(-127), uint32_t(-128), uint32_t(-254), uint32_t(-255), uint32_t(-256),
        uint32_t(-1023), uint32_t(-1024), uint32_t(-32767), uint32_t(-32768),
    };
    for (uint32_t v : fixed) push(v);
    for (uint32_t k = 1; k < bits; ++k) {
        uint32_t p = 1u << k;
        push(p - 1); push(p); push(p + 1);
    }
    for (size_t i = 0; i < batchConsts.size(); i += 5) {
        int64_t c = batchConsts[i];
        for (int delta = -1; delta <= 1; ++delta) {
            push(uint32_t(c + delta));
            push(uint32_t(-c + delta));
        }
    }
    uint32_t rng = 0x13579BDFu ^ (bits * 31u) ^ (uint32_t(r) * 257u);
    while (out.size() < 512) {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        push(rng);
    }
    if (out.size() > 512) out.resize(512);
    return out;
}

static std::string msl_const_literal(bool isSigned, uint32_t bits, int64_t c) {
    char buf[64];
    if (!isSigned) {
        if (bits == 16)
            snprintf(buf, sizeof(buf), "ushort(%uu)", unsigned(c & 0xFFFF));
        else
            snprintf(buf, sizeof(buf), "%uu", unsigned(c));
    } else if (bits == 16) {
        if (c == INT16_MIN)
            snprintf(buf, sizeof(buf), "short(-32767 - 1)");
        else
            snprintf(buf, sizeof(buf), "short(%d)", int(c));
    } else {
        if (c == INT32_MIN)
            snprintf(buf, sizeof(buf), "int(-2147483647 - 1)");
        else
            snprintf(buf, sizeof(buf), "int(%" PRId64 ")", c);
    }
    return buf;
}

static std::string build_msl_source(const RowSpec& row, const std::vector<int64_t>& allConsts,
                                    uint32_t batchSize, uint32_t& numKernels) {
    const bool isSigned = op_is_signed(row.op);
    const char* ty = (row.bits == 16) ? (isSigned ? "short" : "ushort")
                                      : (isSigned ? "int" : "uint");
    const char* uty = (row.bits == 16) ? "ushort" : "uint";

    std::ostringstream ss;
    ss << "#include <metal_stdlib>\nusing namespace metal;\n\n";

    numKernels = uint32_t((allConsts.size() + batchSize - 1) / batchSize);
    for (uint32_t k = 0; k < numKernels; ++k) {
        const size_t start = size_t(k) * batchSize;
        const size_t end = std::min(allConsts.size(), start + batchSize);
        const size_t cnt = end - start;

        ss << "kernel void k_" << k << "(device const " << uty << "* inp [[buffer(0)]],\n"
           << "                   device " << uty << "* outp [[buffer(1)]],\n"
           << "                   uint tid [[thread_position_in_grid]]) {\n"
           << "    " << uty << " raw = inp[tid];\n";

        if (row.range == R_U8) {
            ss << "    " << ty << " n = " << ty << "(raw & " << uty << "(0xFFu));\n";
        } else if (row.range == R_U8_IMUL) {
            if (row.bits == 32) {
                ss << "    uint t = raw * 0x297A2D39u;\n"
                   << "    uint h = t ^ (t >> 15u);\n"
                   << "    " << ty << " n = " << ty << "(h >> 24u);\n";
            } else {
                ss << "    ushort t = ushort(raw * ushort(0x2D39u));\n"
                   << "    ushort h = ushort(t ^ (t >> ushort(9u)));\n"
                   << "    " << ty << " n = " << ty << "(h >> ushort(8u));\n";
            }
        } else if (row.range == R_S8) {
            ss << "    " << ty << " n = " << ty << "(char(raw & " << uty << "(0xFFu)));\n";
        } else if (row.range == R_U16) {
            ss << "    " << ty << " n = " << ty << "(raw & 0xFFFFu);\n";
        } else {
            ss << "    " << ty << " n = " << ty << "(raw);\n";
        }

        ss << "    uint base = tid * " << cnt << "u;\n";
        for (size_t i = 0; i < cnt; ++i) {
            std::string lit = msl_const_literal(isSigned, row.bits, allConsts[start + i]);
            if (row.op == OP_UDIV || row.op == OP_IDIV) {
                ss << "    outp[base + " << i << "u] = " << uty << "(n / " << lit << ");\n";
            } else if (row.op == OP_UMOD || row.op == OP_IREM) {
                ss << "    outp[base + " << i << "u] = " << uty << "(n % " << lit << ");\n";
            } else { // OP_IMOD: mathematical floor-mod matching SPIR-V OpSMod / NIR nir_op_imod
                ss << "    { " << ty << " d = " << lit << "; "
                   << ty << " r = " << ty << "(n % d); "
                   << "bool same = (n >= " << ty << "(0)) == (d >= " << ty << "(0)); "
                   << "outp[base + " << i << "u] = " << uty
                   << "((r == " << ty << "(0) || same) ? r : " << ty << "(r + d)); }\n";
            }
        }
        ss << "}\n\n";
    }
    return ss.str();
}

static NSString* const kExactPitchsweepMSL = @R"(
#include <metal_stdlib>
using namespace metal;

static inline uint gpu_hash(uint x, uint y, uint salt) {
    uint h = (x + 1u) * 0x9E3779B1u ^ (y + 1u) * 0x85EBCA77u ^ (salt * 0xC2B2AE3Du);
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

kernel void exact_pitchsweep_eval(device uint4* dst [[buffer(0)]],
                                  constant uint& width [[buffer(1)]],
                                  constant uint& salt [[buffer(2)]],
                                  uint tid [[thread_position_in_grid]]) {
    uint x = tid % width;
    uint y = tid / width;
    uint h = gpu_hash(x, y, salt);
    uint r = 1u + (h % 254u);
    uint g = 1u + ((h >> 8) % 254u);
    uint b = 1u + ((h >> 16) % 254u);
    uint a = 1u + ((h >> 24) % 254u);
    dst[tid] = uint4(r, g, b, a);
}
)";

static id<MTLLibrary> compile_msl(id<MTLDevice> dev, const std::string& src, std::string& errOut) {
    MTLCompileOptions* opts = [MTLCompileOptions new];
    opts.languageVersion = MTLLanguageVersion3_1;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    NSError* err = nil;
    NSString* ns = [NSString stringWithUTF8String:src.c_str()];
    id<MTLLibrary> lib = [dev newLibraryWithSource:ns options:opts error:&err];
    if (!lib) {
        errOut = err ? err.localizedDescription.UTF8String : "compile_failed";
    }
    return lib;
}

} // namespace

int main(int argc, char** argv) {
    @autoreleasepool {
        std::string outDir = ".";
        bool quick = false;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) outDir = argv[++i];
            else if (strcmp(argv[i], "--quick") == 0) quick = true;
        }
        mkdir(outDir.c_str(), 0755);

        const double tStart = now_sec();
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "No Metal device\n");
            return 2;
        }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) {
            fprintf(stderr, "Failed to create command queue\n");
            return 2;
        }

        std::vector<PathStats> stats;
        std::vector<FailureRec> allFailures;
        uint64_t totalPass = 0, totalFail = 0, totalSkip = 0;

        auto recordFail = [&](PathStats& ps, const FailureRec& f) {
            ++ps.fail;
            ++totalFail;
            if (!ps.hasFirst) {
                ps.hasFirst = true;
                ps.firstFail = f;
            }
            if (allFailures.size() < 20000)
                allFailures.push_back(f);
        };

        // 0) Exact pitchsweep eval_fmt reproduction across 16,384 pixels (covers all 256 top bytes ~64x).
        {
            const double t0 = now_sec();
            PathStats ps{};
            ps.name = "exact_pitchsweep";
            std::string cerr;
            id<MTLLibrary> lib = compile_msl(dev, kExactPitchsweepMSL.UTF8String, cerr);
            if (!lib) {
                FailureRec f{}; f.path = ps.name; f.op = "umod"; f.bits = 32; f.range = "pitchsweep";
                f.divisor = 254; f.note = "lib: " + cerr;
                recordFail(ps, f);
            } else {
                id<MTLFunction> fn = [lib newFunctionWithName:@"exact_pitchsweep_eval"];
                NSError* perr = nil;
                id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&perr];
                if (!pso) {
                    FailureRec f{}; f.path = ps.name; f.op = "umod"; f.bits = 32; f.range = "pitchsweep";
                    f.divisor = 254;
                    f.note = std::string("pso: ") + (perr ? perr.localizedDescription.UTF8String : "null");
                    recordFail(ps, f);
                } else {
                    const uint32_t W = 128, H = 128, N = W * H, salt = 0;
                    id<MTLBuffer> dst = [dev newBufferWithLength:size_t(N) * 16
                                                         options:MTLResourceStorageModeShared];
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:dst offset:0 atIndex:0];
                    [enc setBytes:&W length:sizeof(W) atIndex:1];
                    [enc setBytes:&salt length:sizeof(salt) atIndex:2];
                    const NSUInteger tg = std::min<NSUInteger>(64, pso.maxTotalThreadsPerThreadgroup);
                    [enc dispatchThreads:MTLSizeMake(N, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (cb.status != MTLCommandBufferStatusCompleted) {
                        FailureRec f{}; f.path = ps.name; f.op = "umod"; f.bits = 32; f.range = "pitchsweep";
                        f.divisor = 254; f.note = "cmdbuf_failed";
                        recordFail(ps, f);
                    } else {
                        const uint32_t* got = static_cast<const uint32_t*>(dst.contents);
                        for (uint32_t i = 0; i < N; ++i) {
                            uint32_t x = i % W, y = i / W;
                            uint32_t h = hash_xy(x, y, salt);
                            uint32_t exp[4] = {
                                1u + (h % 254u),
                                1u + ((h >> 8) % 254u),
                                1u + ((h >> 16) % 254u),
                                1u + ((h >> 24) % 254u),
                            };
                            bool ok = true;
                            for (int c = 0; c < 4; ++c) {
                                if (got[i * 4 + c] != exp[c]) {
                                    ok = false;
                                    FailureRec f{};
                                    f.path = ps.name; f.op = "umod"; f.bits = 32;
                                    f.range = (c == 3) ? "h>>24" : (c == 2 ? "h>>16" : (c == 1 ? "h>>8" : "h"));
                                    f.divisor = 254;
                                    f.inputRaw = h;
                                    f.operand = h >> (c * 8);
                                    f.expected = exp[c];
                                    f.actual = got[i * 4 + c];
                                    char nb[64];
                                    snprintf(nb, sizeof(nb), "px=(%u,%u) ch=%d", x, y, c);
                                    f.note = nb;
                                    recordFail(ps, f);
                                    break;
                                }
                            }
                            if (ok) { ++ps.pass; ++totalPass; }
                        }
                    }
                }
            }
            ps.sec = now_sec() - t0;
            stats.push_back(ps);
        }

        // Full constant division/modulo table matching the host NIR sweep.
        const std::vector<RowSpec> rows = {
            // 32-bit unsigned
            {"udiv32_u8",      OP_UDIV, 32, R_U8},
            {"udiv32_u8_imul", OP_UDIV, 32, R_U8_IMUL},
            {"udiv32_u16",     OP_UDIV, 32, R_U16},
            {"udiv32_full",    OP_UDIV, 32, R_FULL},
            {"umod32_u8",      OP_UMOD, 32, R_U8},
            {"umod32_u8_imul", OP_UMOD, 32, R_U8_IMUL},
            {"umod32_u16",     OP_UMOD, 32, R_U16},
            {"umod32_full",    OP_UMOD, 32, R_FULL},
            // 32-bit signed
            {"idiv32_u8",      OP_IDIV, 32, R_U8},
            {"idiv32_s8",      OP_IDIV, 32, R_S8},
            {"idiv32_u16",     OP_IDIV, 32, R_U16},
            {"idiv32_full",    OP_IDIV, 32, R_FULL},
            {"irem32_u8",      OP_IREM, 32, R_U8},
            {"irem32_s8",      OP_IREM, 32, R_S8},
            {"irem32_u16",     OP_IREM, 32, R_U16},
            {"irem32_full",    OP_IREM, 32, R_FULL},
            {"imod32_s8",      OP_IMOD, 32, R_S8},
            {"imod32_full",    OP_IMOD, 32, R_FULL},
            // 16-bit unsigned
            {"udiv16_u8",      OP_UDIV, 16, R_U8},
            {"udiv16_u8_imul", OP_UDIV, 16, R_U8_IMUL},
            {"udiv16_full",    OP_UDIV, 16, R_FULL},
            {"umod16_u8",      OP_UMOD, 16, R_U8},
            {"umod16_u8_imul", OP_UMOD, 16, R_U8_IMUL},
            {"umod16_full",    OP_UMOD, 16, R_FULL},
            // 16-bit signed
            {"idiv16_u8",      OP_IDIV, 16, R_U8},
            {"idiv16_s8",      OP_IDIV, 16, R_S8},
            {"idiv16_full",    OP_IDIV, 16, R_FULL},
            {"irem16_u8",      OP_IREM, 16, R_U8},
            {"irem16_s8",      OP_IREM, 16, R_S8},
            {"irem16_full",    OP_IREM, 16, R_FULL},
            {"imod16_s8",      OP_IMOD, 16, R_S8},
            {"imod16_full",    OP_IMOD, 16, R_FULL},
        };

        const uint32_t kBatchSize = 128;

        for (const auto& row : rows) {
            @autoreleasepool {
                const double t0 = now_sec();
                PathStats ps{};
                ps.name = row.path;

                std::vector<int64_t> consts = build_constants(op_is_signed(row.op), row.bits, quick);
                uint32_t numKernels = 0;
                std::string msl = build_msl_source(row, consts, kBatchSize, numKernels);
                std::string cerr;
                id<MTLLibrary> lib = compile_msl(dev, msl, cerr);
                if (!lib) {
                    FailureRec f{};
                    f.path = row.path; f.op = op_name(row.op); f.bits = row.bits;
                    f.range = range_name(row.range); f.note = "lib: " + cerr;
                    recordFail(ps, f);
                    ps.sec = now_sec() - t0;
                    stats.push_back(ps);
                    continue;
                }

                const size_t elemBytes = row.bits / 8;
                for (uint32_t k = 0; k < numKernels; ++k) {
                    const size_t start = size_t(k) * kBatchSize;
                    const size_t end = std::min(consts.size(), start + kBatchSize);
                    const size_t cnt = end - start;
                    std::vector<int64_t> batchConsts(consts.begin() + start, consts.begin() + end);
                    std::vector<uint32_t> inputs = build_inputs(row.bits, row.range, batchConsts);
                    const size_t nIn = inputs.size();

                    NSString* fnName = [NSString stringWithFormat:@"k_%u", k];
                    id<MTLFunction> fn = [lib newFunctionWithName:fnName];
                    NSError* perr = nil;
                    id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&perr];
                    if (!pso) {
                        FailureRec f{};
                        f.path = row.path; f.op = op_name(row.op); f.bits = row.bits;
                        f.range = range_name(row.range); f.divisor = batchConsts[0];
                        f.note = std::string("pso: ") + (perr ? perr.localizedDescription.UTF8String : "null");
                        recordFail(ps, f);
                        continue;
                    }

                    id<MTLBuffer> inBuf = [dev newBufferWithLength:nIn * elemBytes
                                                           options:MTLResourceStorageModeShared];
                    id<MTLBuffer> outBuf = [dev newBufferWithLength:nIn * cnt * elemBytes
                                                            options:MTLResourceStorageModeShared];
                    if (row.bits == 16) {
                        uint16_t* dst16 = static_cast<uint16_t*>(inBuf.contents);
                        for (size_t j = 0; j < nIn; ++j) dst16[j] = uint16_t(inputs[j]);
                    } else {
                        memcpy(inBuf.contents, inputs.data(), nIn * 4);
                    }

                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:inBuf offset:0 atIndex:0];
                    [enc setBuffer:outBuf offset:0 atIndex:1];
                    const NSUInteger tg = std::min<NSUInteger>(64, pso.maxTotalThreadsPerThreadgroup);
                    [enc dispatchThreads:MTLSizeMake(nIn, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    if (cb.status != MTLCommandBufferStatusCompleted) {
                        FailureRec f{};
                        f.path = row.path; f.op = op_name(row.op); f.bits = row.bits;
                        f.range = range_name(row.range); f.divisor = batchConsts[0];
                        f.note = "cmdbuf_failed";
                        recordFail(ps, f);
                        continue;
                    }

                    const uint16_t* out16 = static_cast<const uint16_t*>(outBuf.contents);
                    const uint32_t* out32 = static_cast<const uint32_t*>(outBuf.contents);

                    // Record one pass/fail verdict per constant (checking all nIn inputs).
                    for (size_t i = 0; i < cnt; ++i) {
                        const int64_t d = batchConsts[i];
                        bool constOk = true;
                        for (size_t j = 0; j < nIn; ++j) {
                            const uint32_t opnd = apply_range_cpu(inputs[j], row.bits, row.range);
                            uint32_t exp = 0;
                            if (!eval_ref(row.op, row.bits, opnd, d, exp)) continue;
                            const uint32_t act = (row.bits == 16)
                                ? uint32_t(out16[j * cnt + i])
                                : out32[j * cnt + i];
                            if (act != exp) {
                                constOk = false;
                                FailureRec f{};
                                f.path = row.path;
                                f.op = op_name(row.op);
                                f.bits = row.bits;
                                f.range = range_name(row.range);
                                f.divisor = d;
                                f.inputRaw = inputs[j];
                                f.operand = opnd;
                                f.expected = exp;
                                f.actual = act;
                                f.note = "mismatch";
                                recordFail(ps, f);
                                break;
                            }
                        }
                        if (constOk) { ++ps.pass; ++totalPass; }
                    }
                }

                ps.sec = now_sec() - t0;
                stats.push_back(ps);
            }
        }

        const double totalSec = now_sec() - tStart;

        {
            std::string fp = outDir + "/failures.tsv";
            FILE* ff = fopen(fp.c_str(), "w");
            if (ff) {
                fprintf(ff, "path\top\tbits\trange\tconst\tinput_raw\toperand\texpected\tactual\tnote\n");
                for (const auto& f : allFailures) {
                    fprintf(ff, "%s\t%s\t%u\t%s\t%" PRId64 "\t0x%x\t0x%x\t0x%x\t0x%x\t%s\n",
                            f.path.c_str(), f.op.c_str(), f.bits, f.range.c_str(),
                            f.divisor, f.inputRaw, f.operand, f.expected, f.actual, f.note.c_str());
                }
                fclose(ff);
            }
        }

        {
            std::string sp = outDir + "/summary.txt";
            FILE* sf = fopen(sp.c_str(), "w");
            if (sf) {
                fprintf(sf, "device: %s\n", dev.name.UTF8String);
                fprintf(sf, "elapsed_sec: %.2f\n", totalSec);
                fprintf(sf, "total_pass: %llu\ntotal_fail: %llu\ntotal_skip: %llu\n\n",
                        (unsigned long long)totalPass,
                        (unsigned long long)totalFail,
                        (unsigned long long)totalSkip);
                fprintf(sf, "%-20s %8s %8s %8s %7s\n", "path", "pass", "fail", "skip", "sec");
                for (const auto& ps : stats) {
                    fprintf(sf, "%-20s %8llu %8llu %8llu %7.2f\n",
                            ps.name.c_str(), (unsigned long long)ps.pass,
                            (unsigned long long)ps.fail, (unsigned long long)ps.skip, ps.sec);
                }
                if (!allFailures.empty()) {
                    fprintf(sf, "\nFirst failure per failing path:\n");
                    for (const auto& ps : stats) {
                        if (!ps.hasFirst) continue;
                        const auto& f = ps.firstFail;
                        fprintf(sf, "  %s [%s%u %s] d=%" PRId64 " raw=0x%x opnd=0x%x exp=0x%x act=0x%x %s\n",
                                f.path.c_str(), f.op.c_str(), f.bits, f.range.c_str(),
                                f.divisor, f.inputRaw, f.operand, f.expected, f.actual, f.note.c_str());
                    }
                }
                fclose(sf);
            }
        }

        printf("DONE device=%s pass=%llu fail=%llu skip=%llu elapsed=%.2fs\n",
               dev.name.UTF8String,
               (unsigned long long)totalPass,
               (unsigned long long)totalFail,
               (unsigned long long)totalSkip,
               totalSec);
        return totalFail == 0 ? 0 : 1;
    }
}
