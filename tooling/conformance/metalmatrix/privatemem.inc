// SPDX-License-Identifier: GPL-2.0-or-later
// privatemem: thread-private arrays under full GPU occupancy, one family of the metalmatrix probe.
// The cases use mtlmatrix.m's helpers; mtlmatrix.m includes this file after famIOSurface and calls famPrivateMemory()
// from build():
//
//   #include "privatemem.inc"           (after famIOSurface)
//   famPrivateMemory();                 (in build())
//
//   priv.occupancy.scalar.<bytes>  each thread fills an array of 32-bit words with a pattern of its own thread index, then
//                                  re-reads and rewrites it at data-dependent places while the other threads do the same,
//                                  and at the end checks every word. A word that holds another value was written by another
//                                  thread. On the A830 these are single dword accesses: the per-wave layout, whose memory
//                                  must be twice as large (Mesa QCTDD10982019, direct-a830/pm4.cpp private_memory_layout).
//   priv.occupancy.vector.<bytes>  the same with 128-bit elements: the per-fiber layout, as the control.
//
// The readback of a good run is {threads, runs, wrong threads = 0, wrong words = 0}, equal on every device. A bad run is an
// error row with the counts, the first wrong word, and the thread whose pattern it holds.
//
// Occupancy: the A830 holds 6 x 4096 = 24576 threads, so a run of 98304 threads fills it four times. Each run is its own
// command buffer and moves at most 1.2 GB of private memory (at most 20 ms on an M5 Pro), far from the 2 s without
// progress that the tablet's kernel calls a hang.

static NSString *const PRIV_SRC =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Result { uint wrong, index, value, pad; };\n"
     "static uint pattern(uint id, uint i) { return id * 0x9E3779B1u + i * 0x85EBCA6Bu + 1u; }\n"
     "#ifdef VECTOR\n"
     "typedef uint4 Word;\n"
     "static Word word(uint id, uint i) { return Word(pattern(id, 4*i), pattern(id, 4*i+1), pattern(id, 4*i+2), pattern(id, 4*i+3)); }\n"
     "static void check(thread Result& r, Word got, uint id, uint i) {\n"
     "  Word want = word(id, i);\n"
     "  for (uint c = 0; c < 4; c++) if (got[c] != want[c]) { if (!r.wrong) { r.index = 4*i+c; r.value = got[c]; } r.wrong++; } }\n"
     "#else\n"
     "typedef uint Word;\n"
     "static Word word(uint id, uint i) { return pattern(id, i); }\n"
     "static void check(thread Result& r, Word got, uint id, uint i) {\n"
     "  if (got != word(id, i)) { if (!r.wrong) { r.index = i; r.value = got; } r.wrong++; } }\n"
     "#endif\n"
     // `count` is COUNT at run time: the compiler cannot keep the array in registers or drop the accesses.
     "kernel void occupancy(device Result* out [[buffer(0)]], constant uint2& u [[buffer(1)]],\n"
     "                      uint id [[thread_position_in_grid]]) {\n"
     "  Word a[COUNT];\n"
     "  const uint count = u.x, rounds = u.y;\n"
     "  Result r = {0, 0, 0, 0};\n"
     "  for (uint i = 0; i < count; i++) a[i] = word(id, i);\n"
     "  uint at = id;\n"
     "  for (uint n = 0; n < rounds; n++) {\n"
     "    at = at * 1664525u + 1013904223u;\n"
     "    const uint i = (at >> 8) % count;\n"
     "    check(r, a[i], id, i);\n"
     "    a[i] = word(id, i);\n"
     "  }\n"
     "  for (uint i = 0; i < count; i++) check(r, a[i], id, i);\n"
     "  out[id] = r;\n"
     "}\n";

static void famPrivateMemory(void) {
  static const int SIZES[] = {960, 1984, 3968};   // 1, 2 and 4 KiB per thread; the A830 compiler keeps 448 in registers
  for (int vec = 0; vec < 2; vec++) {
    for (int si = 0; si < 3; si++) {
      const int bytes = SIZES[si];
      add([NSString stringWithFormat:@"priv.occupancy.%s.%d", vec ? "vector" : "scalar", bytes], ^NSString * {
        const uint32_t threads = 98304, count = (uint32_t)bytes / (vec ? 16 : 4), runs = 6;
        MTLCompileOptions *o = [MTLCompileOptions new];
        o.preprocessorMacros = vec ? @{@"COUNT" : @(count), @"VECTOR" : @1} : @{@"COUNT" : @(count)};
        NSError *e = nil;
        id<MTLLibrary> lib = [D newLibraryWithSource:PRIV_SRC options:o error:&e];
        if (!lib) return [NSString stringWithFormat:@"library: %@", e.localizedDescription];
        id<MTLComputePipelineState> ps = [D newComputePipelineStateWithFunction:[lib newFunctionWithName:@"occupancy"] error:&e];
        if (!ps) return [NSString stringWithFormat:@"pipeline: %@", e.localizedDescription];
        typedef struct { uint32_t wrong, index, value, pad; } Result;
        id<MTLBuffer> out = [D newBufferWithLength:threads * sizeof(Result) options:MTLResourceStorageModeShared];
        if (!out) return @"no result buffer";
        const uint32_t u[2] = {count, vec ? 128 : 512};    // 2 KiB re-read and 2 KiB rewritten per thread
        uint32_t wrongThreads = 0, firstRun = 0, firstThread = 0;
        uint64_t wrongWords = 0;
        Result first = {0};
        for (uint32_t run = 0; run < runs; run++) {
          memset(out.contents, 0xA5, out.length);         // a thread that never ran counts as wrong
          id<MTLCommandBuffer> cb = [Q commandBuffer];
          id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
          [ce setComputePipelineState:ps];
          [ce setBuffer:out offset:0 atIndex:0];
          [ce setBytes:u length:sizeof u atIndex:1];
          [ce dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
          [ce endEncoding];
          NSString *err = finish(cb);
          if (err) return [NSString stringWithFormat:@"run %u: %@", run, err];
          fprintf(stderr, "priv.occupancy.%s.%d run %u: gpu %.1f ms\n", vec ? "vector" : "scalar", bytes, run,
                  (cb.GPUEndTime - cb.GPUStartTime) * 1e3);
          const Result *r = out.contents;
          for (uint32_t t = 0; t < threads; t++) {
            if (!r[t].wrong) continue;
            if (!wrongThreads++) { first = r[t]; firstRun = run; firstThread = t; }
            wrongWords += r[t].wrong;
          }
        }
        if (wrongThreads) {
          // The pattern is linear in the thread index with an odd factor, so the value names the thread that wrote it.
          uint32_t inverse = 0x9E3779B1u;
          for (int i = 0; i < 5; i++) inverse *= 2 - 0x9E3779B1u * inverse;
          const uint32_t writer = (first.value - 1 - first.index * 0x85EBCA6Bu) * inverse;
          return [NSString stringWithFormat:@"%llu wrong words in %u of %u threads (%u runs); first: run %u thread %u word %u"
                                             " = 0x%08x, %@", wrongWords, wrongThreads, threads * runs, runs, firstRun, firstThread,
                                            first.index, first.value,
                                            writer < threads ? [NSString stringWithFormat:@"the pattern of thread %u", writer]
                                                             : @"no thread's pattern for that word"];
        }
        const uint32_t good[4] = {threads, runs, 0, 0};
        [gRaw appendBytes:good length:sizeof good];
        gW = 1;
        gH = 1;
        return nil;
      });
    }
  }
}
