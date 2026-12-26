/* SPDX-License-Identifier: MIT */
#pragma once

// Process-wide driver counters that the frontend's on-demand statistics dump reads
// (docs/drivers/gpu-userspace.md, "Direct statistics on demand"). Every update is one
// relaxed atomic add (a CAS loop only for a new maximum); none takes a lock, and none
// sits on the per-draw path.

#include <atomic>
#include <cstdint>

namespace piano::a830::driver_stats {

// Kernel jobs PianoA830 accepted through SubmitPins (render, blit and compute alike), process-wide.
void note_submit_job() noexcept;
uint64_t submit_jobs() noexcept;

// While a JobAttribution is open on a thread, each job that thread submits is also added to its
// counter: the frontend opens one around a command buffer's run on the device worker, so jobs
// other threads submit meanwhile (a caller's synchronous replaceRegion / getBytes) are not its.
// Scopes nest; the innermost one counts.
class JobAttribution {
public:
    explicit JobAttribution(std::atomic<uint32_t>& counter) noexcept;
    ~JobAttribution();
    JobAttribution(const JobAttribution&) = delete;
    JobAttribution& operator=(const JobAttribution&) = delete;

private:
    std::atomic<uint32_t>* previous_;
};

// CPU copies by cause (W-108). The causes the frontend names are whole transfer_texture
// calls; staging is the engine's own CPU half of a UBWC transfer (rows to or from the
// linear staging plane), which is also part of the calling cause's time.
enum class CpuCopy : unsigned {
    replace,       // replaceRegion: client bytes into a texture
    get_bytes,     // getBytes: a texture into client bytes
    blit_upload,   // blit copyFromBuffer:toTexture: that is not a GPU row copy
    blit_readback, // blit copyFromTexture:toBuffer: that is not a GPU row copy
    texture_copy,  // blit copyFromTexture:toTexture: through a CPU buffer
    mipmap,        // generateMipmaps on the CPU (per level read or write)
    staging,       // UBWC transfer rows through the staging plane (engine)
    count
};
const char* cpu_copy_name(CpuCopy cause) noexcept;
struct CpuCopyCounters {
    uint64_t calls = 0, bytes = 0, ticks = 0, max_ticks = 0; // ticks: mach_absolute_time units
};
void note_cpu_copy(CpuCopy cause, uint64_t bytes, uint64_t ticks) noexcept;
CpuCopyCounters cpu_copy(CpuCopy cause) noexcept;

// A shader's slot without a resource: it reads zeros, as Metal's does, and nothing reports it (W-247).
enum class ZeroRead : unsigned {
    kernel_texture, // a kernel's texture slot, per dispatch
    draw_texture,   // a stage's texture slot, per state of the stage's bindings
    draw_buffer,    // a stage's buffer slot, likewise (a kernel without its buffer is refused)
    count
};
void note_zero_read(ZeroRead what) noexcept;
uint64_t zero_reads(ZeroRead what) noexcept;

// Graphics pipeline key material (W-109): the bytes a key builder holds before hashing,
// summed over the builders alive at once, and its peak. Weather's 6 GB (W-021) was this.
void note_key_material(int64_t delta) noexcept;
uint64_t key_material_bytes() noexcept;
uint64_t key_material_peak_bytes() noexcept;

// Times one CPU copy into its cause; the destructor records it.
class CpuCopyScope {
public:
    CpuCopyScope(CpuCopy cause, uint64_t bytes) noexcept;
    ~CpuCopyScope();
    CpuCopyScope(const CpuCopyScope&) = delete;
    CpuCopyScope& operator=(const CpuCopyScope&) = delete;

private:
    CpuCopy cause_;
    uint64_t bytes_, begin_;
};

} // namespace piano::a830::driver_stats
