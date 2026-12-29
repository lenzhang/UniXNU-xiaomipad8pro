/* SPDX-License-Identifier: MIT */
#pragma once

#include <stddef.h>
#include <stdint.h>

inline constexpr uint32_t hostService = 0x1000;
inline constexpr uint32_t hostConnection = 0x2000;
inline constexpr uint32_t scanoutWidth = 128;
inline constexpr uint32_t scanoutHeight = 64;

struct DirectHostStats {
    unsigned openAttempts = 0, opens = 0, closes = 0;
    unsigned icdLoads = 0, legacy = 0, compute = 0, dispatches = 0, renders = 0, blits = 0;
    unsigned waits = 0, busy = 0;
    unsigned boImports = 0, boMaps = 0;
    uint64_t boAllocatedBytes = 0;
    uint64_t liveBOs = 0, liveImports = 0, liveImportBytes = 0;
    unsigned retired = 0, draws = 0, binDraws = 0, tiles = 0, resolves = 0, importedWrites = 0;
    unsigned dependencyBarriers = 0, cachedReadDispatches = 0, pipelinedDispatches = 0;
    unsigned scratchDispatches = 0, scratchChanges = 0;
    uint64_t scratchAddress = 0;
    unsigned inlineBlits = 0, dispatchesAtLastInlineBlit = 0;
    uint64_t waitTimeoutNs = 0;
    unsigned swaps = 0, scanoutSuccess = 0;
    unsigned surfacesCreated = 0; // IOSurfaces made in this process, the test's own among them.
    uint32_t pixel = 0;
    uint64_t order = 0; // Four-bit operation IDs, appended at fence retirement.
    unsigned peakInFlight = 0;
    // renders counts render passes, renderJobs counts jobs with a render
    // primary, and blits counts jobs with a copy. passes counts all graphics
    // primaries and batchedJobs counts jobs that ran several.
    unsigned renderJobs = 0, passes = 0, batchedJobs = 0;
    unsigned retireWaiters = 0, retireWakeups = 0, retirePolls = 0;
    uint32_t fragmentDescriptor[7]{};
    // CPU locks of an IOSurface that waited for a submitted job writing one of its imports.
    unsigned surfaceLockWaits = 0;
    // Linear-to-linear 2D copies the GPU was given (a staged surface's store, dm-129).
    unsigned linearCopies = 0;
    // What the compositor cost gate counts (compositor-cost.sh): every IOKit call into the driver, the BOs the kernel made and
    // freed, the bytes of the ones it holds now and at most, the jobs, their declared temporary bytes (peakTransientBytes:
    // the most that unfinished jobs declared at once), the waits that had to sleep for a job and the BOs whose free was refused because one
    // was unfinished (both only with piano_phase3_host_gpu_timeline); refusedLeft: those of them still there.
    unsigned kernelCalls = 0, boAllocs = 0, boFrees = 0, submits = 0, sleepingWaits = 0, freesRefused = 0;
    uint64_t liveBytes = 0, peakLiveBytes = 0, transientBytes = 0, peakTransientBytes = 0;
    unsigned refusedLeft = 0;
    unsigned joinedComputes = 0; // compute IBs that ran inside a job of the render queue; compute counts jobs of the compute engine
};

struct DirectHostFenceEvent {
    uint64_t fence = 0;
    uint64_t tailFence = 0;
    uint32_t inFlightBefore = 0;
    uint32_t inFlightAfter = 0;
    uint32_t retired = 0;
    uint32_t ibBytes = 0;
    uint64_t ibHash = 0;
    uint8_t isWait = 0;
    uint8_t timedOut = 0;
};

enum class DirectHostMode : unsigned {
    native, scanout, legacy, timeout, hold_fence, single_slot, two_slot, benchmark, no_rt, coherent_benchmark,
    timeout_once, offline, discard_first_compute, stage1_window, retire_event
};
enum class DirectHostOp : unsigned { compute = 1, blit = 2, render = 3 };

extern "C" bool dmHostSetup(DirectHostMode mode, unsigned rejectOn, bool loss);
extern "C" bool dmNotifyLoss();
extern "C" bool dmNotifyVmLoss();
extern "C" bool dmReviveVm();
extern "C" bool dmHoldNextFence();
// Fault injection for host cases: on the calling thread, let `skip` C++ allocations succeed and
// throw std::bad_alloc from the next one (skip < 0 disarms). dmAllocationFailureHit answers whether
// the failure was thrown since the arming, and disarms.
extern "C" void dmFailAllocationAfter(int skip);
extern "C" bool dmAllocationFailureHit();

struct DMTrace {
    uint64_t seq, handle, offset, length;
    uint32_t engine, method, tag, kind;
};

enum class DMTraceKind : uint32_t { attempt = 1, acceptance, completion, ib, upload, manifest, layout, slot, limit };
enum DMTraceFlags : uint32_t {
    DMTraceCaptureLimit = 1, DMTraceUnmapped = 2, DMTraceMalformed = 4, DMTraceCycle = 8, DMTraceShortBuffer = 16
};

struct DMTracePayload {
    uint32_t version, headerBytes, flags;
    int32_t status;
    uint64_t logicalID, fence, iova, cpuTag;
    uint64_t parent, parentOffset; // Parent record's one-based index and the referencing packet's byte offset.
    uint64_t capturedBytes;
    uint32_t manifestFlags, pagesAndFlags;
    uint64_t generation, dataAddress, dataHandle, dataOffset, dataBytes;
    uint64_t flagAddress, flagHandle, flagOffset, flagBytes;
    uint32_t root, bind, stage, set, slot, slotKind;
};

// Returns the available payload size (header and copied bytes), or zero at EOF.
// A larger return than capacity signals a short destination. Header flags
// distinguish that from a capture limit or a reference with no live CPU map.
extern "C" size_t dmTrace(size_t index, DMTrace*, void*, size_t capacity);

struct DMLayoutKey {
    uint64_t submission, generation; // Zero submission selects the next attempt.
    uint32_t root, bind, stage, set;  // Bind is zero-based, UINT32_MAX matches every bind.
    bool sentinel;
};
extern "C" void dmExpectLayout(uint32_t root, uint32_t count, const uint8_t* kinds);
extern "C" bool dmExpectLayoutKeyed(const DMLayoutKey*, uint32_t count, const uint8_t* kinds);
inline bool dmExpectLayout(const DMLayoutKey& key, uint32_t count, const uint8_t* kinds)
{
    return dmExpectLayoutKeyed(&key, count, kinds);
}

extern "C" void piano_phase3_host_setup(DirectHostMode);
extern "C" void piano_phase3_host_stats(DirectHostStats*);
// A GPU that takes time: jobs run one after another in ring order, nsPerJob plus nsPerDraw for each of their draws, and a fence
// passes when its job ends. A zero-time query before that answers kIOReturnTimeout, a wait sleeps until it. Off (0, 0): every
// job is done when it is asked for, so a host never has two frames in flight.
extern "C" void piano_phase3_host_gpu_timeline(uint32_t nsPerJob, uint32_t nsPerDraw);
// What an allocation and a free of a BO over the kernel's chunk ceiling (NativeAdrenoChunkMaxBoBytes: its pages come one by one)
// cost the calling thread, in CPU time. 0, 0: nothing.
extern "C" void piano_phase3_host_large_bo_cost(uint32_t allocNsPerMiB, uint32_t freeNsPerMiB);
// What each draw adds to the GPU's sample counter: 1 unless set.
extern "C" void piano_phase3_host_samples_per_draw(uint64_t samples);
// peakLiveBytes and peakTransientBytes start again from the present state.
extern "C" void piano_phase3_host_reset_peaks();
// Instructions the fake kernel itself has run so far: [0] on the main thread, [1] on every other one.
extern "C" void piano_phase3_host_kernel_instructions(uint64_t output[2]);
// The calling thread's instructions and cycles since it started (libsystem_kernel).
extern "C" int thread_selfcounts(int type, void* buffer, size_t bytes);
extern "C" void piano_phase3_host_offer(const void*, uint64_t, uint64_t, uint32_t);
extern "C" bool piano_phase3_host_second_open_refused();
extern "C" bool piano_phase3_host_wait_for_fence();
// `hook` runs on the calling thread after each fence wait that may block, with none of the host's locks held; it may block
// itself. nullptr: none.
extern "C" void piano_phase3_host_after_fence_wait(void (*hook)());
extern "C" void piano_phase3_host_release_fence();
extern "C" bool piano_phase3_host_release_waiting_fence();
extern "C" bool piano_phase3_host_interrupt_fence_wait(int status);
extern "C" void piano_phase3_host_enable_display_holds();
// The simulated NativeGopDisplay's hold counters, the IOKit calls whose structure input went out of line (over 4096 B), and those
// the kernel's entry refused (NativeAdrenoEntrySpan).
struct DirectHostDisplayHolds { uint64_t taken = 0, ended = 0, failed = 0, outOfLineCalls = 0, outOfLineRefused = 0; };
extern "C" void piano_phase3_host_display_hold_stats(DirectHostDisplayHolds*);
// The PianoA830 entry the simulated kernel runs: descriptor (the fixed one, NativeAdrenoEntry.h; the default) or KC 678a9098's,
// which answered every out-of-line call kIOReturnUnsupported (W-133).
enum class DirectHostKernelEntry { descriptor, kc678a9098 };
extern "C" void piano_phase3_host_kernel_entry(DirectHostKernelEntry);
// Every display hold request answers status, as the kernel does to a process that is not the display's
// (kIOReturnNotPrivileged) or while its table is full (kIOReturnNoResources). kIOReturnSuccess: normal again.
extern "C" void piano_phase3_host_refuse_display_holds(int status);
// The hold requests (take and end) that reached the kernel.
extern "C" unsigned piano_phase3_host_display_hold_requests();
// The display's own surfaces (NativeAdrenoScanout.h, the kernel's code). admit: the display driver admitted a swap with this IOSurface on
// the lane (0: the desktop, 1: the cursor); one that is not imported is unknown to the GPU driver. end: a mode change, or the display went
// off or on. foreign_write: a job of another process wrote the surface.
extern "C" void piano_phase3_host_admit_surface(uint32_t surfaceID, unsigned lane);
extern "C" void piano_phase3_host_end_scanout(unsigned lane);
extern "C" void piano_phase3_host_foreign_write(uint32_t surfaceID);
// Whether the kernel knows shown surfaces (NGP_METHOD_SURFACE_SHOWN). false: a kernel from before W-220, which answers Unsupported.
extern "C" void piano_phase3_host_knows_shown_surfaces(bool);
// The shown-surface requests that reached the kernel.
extern "C" unsigned piano_phase3_host_shown_surface_requests();
extern "C" bool piano_phase3_host_swap_fence(uint64_t* fence, uint64_t timeoutMs);
// As above for a swap submitted at submittedAt (mach time); false also when the swap is dropped.
extern "C" bool piano_phase3_host_swap_fence_at(uint64_t* fence, uint64_t timeoutMs, uint64_t submittedAt);
extern "C" void piano_phase3_host_fail_allocations(unsigned afterBlits);
// Every render/compute submission answers status (kIOReturnSuccess: normal again).
extern "C" void piano_phase3_host_fail_submits(int status);
extern "C" void piano_phase3_host_record_stream(bool);
extern "C" size_t piano_phase3_host_events(DirectHostFenceEvent*, size_t);
// OpenGL's renderer is handed this device by MTLCopyAllDevices (callers inside the renderer image only);
// the second returns how many times it was.
extern "C" void piano_phase3_host_gl_device(void* device);
extern "C" unsigned piano_phase3_host_gl_device_handed();
extern "C" size_t piano_phase3_host_command_stream(uint8_t*, size_t);
// The kernel's GL surface client (type 0 on the accelerator; selectors 20/21/22) as the GL drawable uses it.
struct DirectHostGLBrokerStats {
    unsigned opens = 0, closes = 0, queries = 0, registers = 0, unregisters = 0, removed = 0, badPorts = 0;
};
// SkyLight's bind of a window surface in this task (selector 7 + 9): the size and mode Query answers.
extern "C" void piano_phase3_host_gl_bind(uint32_t sid, uint32_t width, uint32_t height, uint32_t flags);
extern "C" void piano_phase3_host_gl_refuse_open(bool refuse);
// The pair registered for `sid` (IOSurface IDs resolved from the send rights), its generation, and the totals.
extern "C" void piano_phase3_host_gl_broker(uint32_t sid, uint32_t ids[2], uint64_t* generation, bool* inUse,
                                            DirectHostGLBrokerStats* totals);

// What the mock found when a submission retired: the submission, a range one of its draws read, and how that was no
// longer as it was at submit (its BO freed, unmapped or remapped in flight; a range left without its BO, or holding other
// bytes). The mock keeps these once a fence is held or the ranges are captured.
struct DirectHostViolation {
    uint32_t fence = 0;
    uint64_t logicalID = 0, handle = 0, iova = 0, bytes = 0;
    char kind[40], reason[48], detail[160];
};
// Snapshot what each submission's draws read, to compare it at retirement.
extern "C" void piano_phase3_host_capture_ranges(bool enabled);
// The verdicts so far: how many, with the first `capacity` copied to `out`. `clear` empties the list.
extern "C" size_t piano_phase3_host_violations(DirectHostViolation* out, size_t capacity, bool clear);

// What the fake kernel was asked to execute, as the mock decodes it: every render draw and compute dispatch of the
// submissions since the last piano_phase3_host_record_kernel(true), each with its submission's ordinal (one count over
// compute, blit and render submissions, in the order they reached the kernel). The mock runs no shaders, so this is
// the output a host content model can read: where a draw may write and what it samples, what a dispatch covers and binds.
struct DirectHostKernelDraw {
    uint64_t target, ordinal;      // colour attachment 0's address; the submission's ordinal
    uint32_t targetPitch, opcode, vertices;
    uint8_t blendReadsDest, writeMask, sampledCount;
    int32_t scissor[4];            // x, y, width, height
    float viewport[4];             // x0, y0, x1, y1 (y runs downward for Metal's upward viewport)
    uint64_t sampled[16];          // fragment texture addresses of bindless set 1
    uint8_t samplerCount;
    uint32_t samplers[16][4];      // the TEX_SAMP_0..3 words of the sampler slots in the bindless heaps
    uint8_t depthFormat, separateStencil, samples; // DEPTH6_* (1: 16 bits, 4: 32), a stencil plane of its own, the pass's samples
};
struct DirectHostKernelDispatch {
    uint64_t ordinal;
    uint32_t groups[3], local[3];
    uint8_t dependencyBarrier, pipelined, imageCount;
    struct { uint64_t address; uint32_t width, height, mips; } images[16];
};
extern "C" void piano_phase3_host_record_kernel(bool enabled);
extern "C" size_t piano_phase3_host_kernel_draws(DirectHostKernelDraw* out, size_t capacity);
extern "C" size_t piano_phase3_host_kernel_dispatches(DirectHostKernelDispatch* out, size_t capacity);

namespace piano::a830::detail { struct MockDispatch; }
using DirectHostCompletion = void (*)(const piano::a830::detail::MockDispatch&);
extern "C" void piano_phase3_host_completion(DirectHostCompletion);
