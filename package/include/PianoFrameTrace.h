// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/frametrace/FrameTrace.h at 8ba1bacd308cd8c9f370867ffa0f331450a854c4, renamed for
// UniXNU-piano (tooling/benchmarks/FRAME-TRACE.UPSTREAM); the entry layout, the kinds up to 25 and the magic are the donor's. Kinds 26
// through 28, SwapSubmit's b and Shown's bit 3 are Piano's: its display holds (GopDisplayHold.h), cursor-only programming and timed
// presentation's request/decision (GopTimedPresent.h).
// Frame timeline ring shared by the GPU (PianoA830) and display (NativeGopDisplay) drivers and read by tooling/benchmarks.
//
// Off by default. While off, a trace point costs one relaxed load of the ring's `on` word and a predicted branch: no clock read,
// no store, no lock. Root turns a ring on with machdep.piano_trace_<name>_on=1 (the first time allocates the entries, every time
// clears them) and off with 0; machdep.piano_trace_<name> returns an PianoTraceHeader followed by the raw slots. Writers take a
// slot with one atomic add and never wait; a reader turns the ring off and lets in-flight writers finish before it reads.
// Times are mach_absolute_time() ticks, the clock userland reads with mach_absolute_time(); the header carries the timebase.
#pragma once
#include <stdint.h>

#define PIANO_TRACE_MAGIC 0x31525445u  // "ETR1"
#define PIANO_TRACE_VERSION 2u

// Event kinds. a/b/c meaning per kind; 0 when unused.
enum {
  // GPU ring (PianoA830)
  kPianoTraceGpuSubmit = 1,   // a: fence handed out, b: submitting pid, c: queue
  kPianoTraceGpuRetire = 2,   // a: newest completed fence seen by this pass, b: previous one, c: 1 when the pass came from a poll
  kPianoTraceGpuFreq = 3,     // a: MHz, b: busy permille (0 on a vote), c: GMU level | bus level << 8 | (1 << 16 on a vote)
  kPianoTraceGpuIrq = 4,          // a: RBBM_INT_0_STATUS, b: memptrs fence, c: bit0 IFPC, bit1 GX on, [31:16] keep-alive us (all 0: GX off)
  kPianoTraceGpuRetireWork = 5,   // a: completed fence, b: interrupt-to-work us, c: work us
  kPianoTraceGpuSubmitState = 6,  // a: fence, b: phase | IFPC << 4 | DCVS idle << 5 | woke << 6 | RPMh state << 8 | GX clk << 16 | level << 24,
                                  // c: acquire us [19:0] | wptr retries << 20
  kPianoTraceGpuFrame = 7,        // a: MHz, b: us the GPU worked on a frame, c: us it had until the display needed the frame
  // 8..15: free for GPU kinds
  // Display ring (NativeGopDisplay, 16..31)
  kPianoTraceSwapSubmit = 16,   // a: swap id (IOMobileFramebuffer swap_submit, before the family's fence gate), b: the newest display
                                // hold taken by then and not ended (0: none): the swap waits for it and every older one
  kPianoTraceSwapProgram = 17,  // a: swap id, b: the GPU fence it waits for as known now (0: none), c: content (the job's serial, low 32 bits)
  kPianoTraceFenceDone = 18,    // a: content, b: the GPU fence waited for (0: unknown), c: bit0 the GPU finished the frame, bit1 the GPU's
                                // answer covers it, bit2 b is a fence, bit3 refresh job
  kPianoTraceFlipRequest = 19,  // a: content (a PianoDpu call starts)
  kPianoTraceFlipDone = 20,     // a: content, b: PianoDpu result | latched << 16, c: flush-to-latch us (the call returned)
  kPianoTraceShown = 21,        // a: content, b: bit0 latched (else a completed copy), bit1 a new frame, bit2 the pointer changed,
                                // bit3 the pointer's plane is flushed and not latched yet (the next vsync takes it);
                                // c: the refresh period in ticks
  kPianoTraceSwapStart = 22,    // a: swap id, b: return code, c: the swap completed last
  kPianoTraceSwapWait = 23,     // a: swap id, b: return code, c: the swap completed last (low 24 bits) | options << 24
  kPianoTraceVsync = 24,        // at the interrupt. a: the vsyncs told so far, b: us since the one before, c: bit0 vblank armed, bit1 hw active
  kPianoTraceUnfinished = 25,   // a: content, b: fence, c: bit0 refresh | (total << 8)
  kPianoTraceHoldTake = 26,     // a: display hold ticket (WindowServer committed a frame whose GPU work is not submitted yet), b: holds now
  kPianoTraceHoldEnd = 27,      // a: ticket, b: 0 its work was submitted, 1 it failed, 2 its task left, c: the oldest hold left (0: none)
  kPianoTraceSwapPace = 28,     // a: swap id, b: requested presentation's continuous ticks (low 32), c: goptimed::Decision
                                // (0 due, 1 early, 2 needs phase, 3 ordinary unphased, 4 latch escape) | 0x100 when phase was usable
};

typedef struct PianoTraceEntry {
  uint64_t t;
  uint32_t kind, a, b, c;
} PianoTraceEntry;

typedef struct PianoTraceHeader {
  uint32_t magic, version, entryBytes, capacity;
  uint32_t on, numer, denom, reserved;
  uint64_t next;  // slots written since the last clear; slot i lives at index i % capacity
  uint64_t now;   // mach_absolute_time() when the header was read
} PianoTraceHeader;

#if defined(KERNEL) && defined(__cplusplus)
struct PianoTraceRing {
  volatile uint32_t on;   // bit 0 tracing; above it, twice the writers inside pianoTraceSlow (a stop waits for them)
  uint32_t capacity;  // a power of two
  volatile uint64_t next;
  PianoTraceEntry *volatile entries;
};

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

static inline __attribute__((always_inline)) bool pianoTraceOn(const PianoTraceRing *ring)
{
  return __builtin_expect((__atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u) != 0, 0);
}

// time: when it happened, for an event told later than that (the vsync's interrupt stamp); 0: now.
static __attribute__((noinline, cold)) void pianoTraceSlow(PianoTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b, uint32_t c,
                                                           uint64_t time = 0)
{
  const uint32_t was = __atomic_fetch_add(&ring->on, 2u, __ATOMIC_SEQ_CST);   // one atomic: a stop sees this writer or it sees the stop
  PianoTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (entries && (was & 1u)) {
    const uint64_t index = __atomic_fetch_add(&ring->next, 1, __ATOMIC_RELAXED);
    PianoTraceEntry &e = entries[index & (ring->capacity - 1)];
    e.t = time ? time : mach_absolute_time();
    e.kind = kind;
    e.a = a;
    e.b = b;
    e.c = c;
  }
  __atomic_fetch_sub(&ring->on, 2u, __ATOMIC_RELEASE);
}

static inline __attribute__((always_inline)) void pianoTrace(PianoTraceRing *ring, uint32_t kind, uint32_t a, uint32_t b = 0, uint32_t c = 0)
{
  if (!pianoTraceOn(ring)) return;
  pianoTraceSlow(ring, kind, a, b, c);
}

// Guard argument evaluation (e.g. proc_selfpid()) behind the relaxed `on` check so the disabled hot path executes no calls.
#define PIANO_TRACE(ring, kind, a, b, c)                                       \
  do {                                                                         \
    PianoTraceRing *_piano_r = (ring);                                         \
    if (pianoTraceOn(_piano_r)) pianoTraceSlow(_piano_r, (kind), (a), (b), (c)); \
  } while (0)

// machdep.piano_trace_<name>_on: read 0/1; write 1 clears and starts, 0 stops. Root only (the sysctl layer checks writes).
static inline int pianoTraceControl(PianoTraceRing *ring, struct sysctl_oid *oid, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u);
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_fetch_and(&ring->on, ~1u, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&ring->on, __ATOMIC_ACQUIRE))   // in-flight slot writes finish before the ring is cleared
    IODelay(1);
  if (!value) return 0;
  PianoTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) {
    entries = static_cast<PianoTraceEntry *>(IOMallocZeroData(sizeof(PianoTraceEntry) * ring->capacity));
    if (!entries) return ENOMEM;
    PianoTraceEntry *expected = nullptr;
    if (!__atomic_compare_exchange_n(&ring->entries, &expected, entries, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      IOFreeData(entries, sizeof(PianoTraceEntry) * ring->capacity);
      entries = expected;
      bzero(entries, sizeof(PianoTraceEntry) * ring->capacity);
    }
  } else {
    bzero(entries, sizeof(PianoTraceEntry) * ring->capacity);
  }
  __atomic_store_n(&ring->next, 0ull, __ATOMIC_RELAXED);
  __atomic_fetch_or(&ring->on, 1u, __ATOMIC_RELEASE);
  return 0;
}

// machdep.piano_trace_<name>: the header, then all capacity slots (unwritten ones are zero before the first wrap).
static inline int pianoTraceRead(PianoTraceRing *ring, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  PianoTraceHeader h{};
  mach_timebase_info_data_t tb{};
  clock_timebase_info(&tb);
  h.magic = PIANO_TRACE_MAGIC;
  h.version = PIANO_TRACE_VERSION;
  h.entryBytes = sizeof(PianoTraceEntry);
  h.capacity = ring->capacity;
  h.on = __atomic_load_n(&ring->on, __ATOMIC_RELAXED) & 1u;
  h.numer = tb.numer;
  h.denom = tb.denom;
  h.next = __atomic_load_n(&ring->next, __ATOMIC_ACQUIRE);
  h.now = mach_absolute_time();
  PianoTraceEntry *entries = __atomic_load_n(&ring->entries, __ATOMIC_ACQUIRE);
  if (!entries) h.capacity = 0;
  int error = SYSCTL_OUT(req, &h, sizeof(h));
  if (!error && entries) error = SYSCTL_OUT(req, entries, sizeof(PianoTraceEntry) * ring->capacity);
  return error;
}

// Registers machdep.piano_trace_<name>_on and machdep.piano_trace_<name>. The two oids and their names live as long as the driver.
static inline void pianoTraceRegister(struct sysctl_oid *oids, const char *control, const char *data, int (*controlHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                                      int (*dataHandler)(struct sysctl_oid *, void *, int, struct sysctl_req *))
{
  oids[0].oid_parent = &sysctl__machdep_children;
  oids[0].oid_number = OID_AUTO;
  oids[0].oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[0].oid_name = control;
  oids[0].oid_handler = controlHandler;
  oids[0].oid_fmt = "I";
  oids[0].oid_descr = "frame timeline ring (0/1; 1 clears and starts)";
  oids[0].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[0]);
  oids[1].oid_parent = &sysctl__machdep_children;
  oids[1].oid_number = OID_AUTO;
  oids[1].oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oids[1].oid_name = data;
  oids[1].oid_handler = dataHandler;
  oids[1].oid_fmt = "S,PianoTraceHeader";
  oids[1].oid_descr = "frame timeline ring: header and slots";
  oids[1].oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oids[1]);
}
#endif
