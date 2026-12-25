/* SPDX-License-Identifier: MIT */
// The front-end record format (PFR1): what a process asks of the Direct Metal front end, as text lines, without
// payload bytes, app strings or machine identifiers. The recorder (DirectFrontRecord.inc) writes it; the replay host
// (FrontendReplayHost.mm) feeds it back through the same front end and engine over the host's fake PianoA830;
// recordings/*.pfr are synthetic recordings written by hand from tablet analyses.
//
// One event per line, space-separated tokens, '#' starts a comment line. Object ids are small integers the
// recorder assigns in order of first sight (never pointers, never IOSurface or registry ids). Numbers are decimal.
// Enum values are the numeric Metal values (MTLPixelFormat, MTLLoadAction, MTLStoreAction, MTLPrimitiveType, ...).
//
//   pfr 1 program=NAME [seconds=N] [source=record|synthetic] [swaps=named|inferred]
//                                                                  header, first line; swaps: it has `swap` lines, written
//                                                                  by a synthetic recording or by annotate_scanout.py
//   queue Q
//   buf ID LEN OPTIONS                                             newBuffer*: length and MTLResourceOptions
//   tex ID TYPE FORMAT W H D MIPS ARRAY SAMPLES USAGE STORAGE IOS  IOS=1: an IOSurface-backed texture
//   heap ID SIZE STORAGE TYPE
//   hbuf ID HEAP LEN OPTIONS / htex ID HEAP ... (as tex)            heap placements
//   fence ID
//   event ID SHARED
//   rpso ID SAMPLES DEPTH STENCIL C0 [C1 ...]                     render pipeline: sample count and attachment formats
//   cpso ID
//   free ID                                                        the app released its last reference
//   cb CB Q                                                        a command buffer of queue Q
//   render E CB W H [cN=TEX,LOAD,STORE[,RESOLVE]]... [d=TEX,LOAD,STORE[,RESOLVE]] [s=...] [vis=BUF]
//   blit E CB
//   compute E CB DISPATCHTYPE
//   E pso RPSO | E vb SLOT BUF OFF | E fb SLOT BUF OFF | E vbytes SLOT LEN | E fbytes SLOT LEN
//   E vt SLOT TEX | E ft SLOT TEX | E draw PRIM START COUNT INSTANCES
//   E drawi PRIM COUNT INDEXTYPE IBUF IOFF INSTANCES
//   E ufence FENCE STAGES | E wfence FENCE STAGES | E use RES USAGE | E useheap HEAP
//   E fill BUF OFF LEN | E cbb SRC SOFF DST DOFF LEN | E ctt SRC DST [W H] | E cbt BUF TEX [OFF PITCH W H]
//   E ctb TEX BUF [OFF PITCH W H] | E mips TEX                     (blit fences carry STAGES 0)
//   E cpso CPSO | E cbuf SLOT BUF OFF | E ctex SLOT TEX | E cbytes SLOT LEN | E dispatch GX GY GZ TX TY TZ
//   E end
//   signal CB EVENT VALUE | wait CB EVENT VALUE                    encodeSignalEvent / encodeWaitForEvent
//   present CB                                                     presentDrawable / presentDrawable:atTime:
//   commit CB SYNC T                                               SYNC=1 commitAndWaitUntilSubmitted (a display hold
//                                                                  or a wait); T = microseconds since
//                                                                  the recording started
//   swap CB TEX                                                    after CB's commit the display showed TEX. The recorder
//                                                                  never sees a swap and writes none
//   waitdone CB | waitsched CB
//   evset EVENT VALUE                                              CPU setSignaledValue
//   eof LINES [truncated=1] [error=1]                              last line: truncated at the cap; error: the recorder
//                                                                  hit an exception or a write failure and stopped
#pragma once

#include <cstdint>

namespace piano::direct::record {
constexpr int kVersion = 1;
// The default and hard caps of one recording file (the trigger's max_mb, clamped). The recorder stops at the cap and
// writes `eof ... truncated=1`.
constexpr uint64_t kDefaultMaxBytes = 32ull << 20;
constexpr uint64_t kMaxBytes = 256ull << 20;
constexpr unsigned kDefaultSeconds = 10;
constexpr unsigned kMaxSeconds = 120;
// All recordings of one directory born since boot: no capture starts beyond it, the last one is cut to it.
constexpr uint64_t kBootBudgetBytes = 512ull << 20;
}
