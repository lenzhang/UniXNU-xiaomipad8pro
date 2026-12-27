/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_GPU_CONTEXT_H
#define NATIVE_ADRENO_GPU_CONTEXT_H
#include "NativeAdrenoGmuContext.h"

/* The GPU's own SMMU context (ARCHITECTURE 4.5.4 second half, 4.5.5, 4.6): a native4K lower-region (TTBR0) table pool for the
 * GPU's 0..4 GiB space (pagani-gpu-va=2: 0..2 GiB; pagani-gpu-va=16: 0..16 GiB with a 34-bit input, falling back to 4 GiB when the
 * SMMU's IDR2.UBS is below 34 bits or the 32 MiB table pool cannot be had), an empty zeroed TTBR1 guard table (a CP that clears
 * TCR.EPD1 then walks nothing), one context bank programmed and routed through the board's programmer (CB0, ASID 1, SID 0 on slot 0),
 * the LPAC stream (SID 1 on slot 3) added once the bank is enabled, then the kernel buffers the command processor needs at fixed GPU
 * addresses below the 12 MiB GMEM window (UCHE_CCHE_GC_GMEM_RANGE_MIN 0x4000000), which the VM refuses to map, as it refuses
 * null (ARCHITECTURE 4.6.2):
 *   null     0x0       0x100000 paged tables only: one page of zeros all over, read-only (guard_, TTBR1's table). A shader that reads
 *                               a buffer nobody bound has address 0 and gets zeros, as on Apple's GPUs; its writes there still fault
 *   sqe      0x100000  0x1C000  the SQE microcode (gen80000_sqe.fw without its first dword), read + execute, unprivileged readable
 *   aqe      0x180000  0x7000   the AQE microcode, the same attributes
 *   ring     0x200000  0x8000   a ring buffer, aligned to its size, privileged read-only; the other rings' follow it
 *   pwrup    0x301000  0x1000   the power-up register list; privileged read/write
 *   scratch  0x302000  0x1000   the first submissions' scratch; privileged read/write
 *   smmuinfo 0x304000  0x1000   the tables the CP turns to with a ring: always these; privileged read-only
 *   amble    0x305000  0x1000   what the CP runs when it leaves a ring; privileged read-only
 *   memptrs  0x310000  0x1000   msm_rbmemptrs layout: +0 rptr, +4 fence, +8 bv_rptr, +12 bv_fence; privileged read/write; one per ring
 *   probe    0x314000  0x3000   the S8 self-test's V4/V9a/V9b/V9c pages (Adreno830Start.cpp probeMap); never a context buffer
 *   record   0x400000  0xD38000 where the CP keeps a ring while it runs another; privileged read/write; one per ring, every 0xE00000.
 *                               The CP reaches it through the tables, so its pages need not be next to each other
 * Every buffer is GPU non-cacheable outer shareable and CPU write-combined (ARCHITECTURE 4.14.1: barriers only, no cache
 * maintenance; the CPU view `cpu` is the kernel's mapping after its pages became write-combined). Bank, ASID, slots and stream IDs are board inputs. */
enum : uint64_t {
    GpuSqeIova=0x100000, GpuAqeIova=0x180000, GpuRingIova=0x200000, GpuPwrupIova=0x301000, GpuScratchIova=0x302000,
    GpuSmmuInfoIova=0x304000, GpuPostambleIova=0x305000, GpuMemptrsIova=0x310000, GpuRecordIova=0x400000, GpuRecordStride=0xE00000,
    GpuNullBytes=0x100000, GpuGmemIova=0x4000000, GpuGmemBytes=0xC00000,
    GpuApertureBytes=0x100000000, GpuApertureBytes2G=0x80000000, GpuApertureBytes16G=0x400000000, GpuClientBase=0x20000000
};
enum : size_t {GpuSqeBytes=0x1C000, GpuAqeBytes=0x7000, GpuRingBytes=0x8000, GpuPageBytes=0x1000};
enum : unsigned {GpuRings=4};
/* The S8 self-test's three probe pages, right after the four memptrs pages: no context buffer may cover them. */
enum : uint64_t {GpuProbeIova=GpuMemptrsIova+uint64_t(GpuRings)*GpuPageBytes};
enum : size_t {GpuProbeBytes=3*GpuPageBytes};
static_assert(uint64_t(GpuProbeIova)%uint64_t(GpuPageBytes)==0 &&
              uint64_t(GpuProbeIova)>=uint64_t(GpuPostambleIova)+uint64_t(GpuPageBytes) &&
              uint64_t(GpuProbeIova)+uint64_t(GpuProbeBytes)<=uint64_t(GpuRecordIova),
              "the self-test probe pages lie outside the context's buffers");
enum NativeAdrenoGpuBufferIndex : unsigned {
    GpuBufferSqe,GpuBufferAqe,GpuBufferPwrup,GpuBufferScratch,GpuBufferSmmuInfo,GpuBufferPostamble,
    GpuBufferRing,GpuBufferMemptrs=GpuBufferRing+GpuRings,GpuBufferRecord=GpuBufferMemptrs+GpuRings,   /* one per ring each */
    GpuBufferCount=GpuBufferRecord+GpuRings
};
struct NativeAdrenoGpuBuffer {uint64_t physical,bytes,iova;volatile void *cpu;};
struct NativeAdrenoGpuContextConfig {
    const NativeAdrenoSmmuProgrammer *programmer;
    unsigned bank,asid;             /* CB0, 1 */
    unsigned slot,lpac_slot;        /* the surveyed GPU and LPAC slots (preferred 0 and 3) */
    uint16_t sid,lpac_sid;          /* 0, 1 */
    unsigned output_bits;           /* 0: from the programmer's IDR2 (capped at 40) */
    uint32_t aperture_gib;          /* without paged: 16 (pagani-gpu-va; 8209 table pages, a 34-bit input; else 4), 4 (2053) or 2 (1027) */
    /* UniXNU-piano: on-demand TTBR0 tables with one record per mapping, and with them the SMMU's whole input range (IDR2.UBS: 48 bits on
     * SM8750, as Linux gives the GPU) as the aperture: an address costs table pages only where something is mapped. */
    bool paged=false;
};
class NativeAdrenoGpuContext final {
    NativeAdrenoMemory tables_,guard_,buffers_[GpuBufferCount];
    uint64_t handles_[GpuBufferCount]{};
    NativeAdrenoSmmuContext smmu_;
    NativeAdrenoVm vm_;
    /* The flat table's alias checks sort here; a paged space has its per-page index and never allocates it. One entry per range of the
     * smaller compared side, which is never more than the VM's 262144 table ranges: AliasScratchEntries whatever the aperture (half
     * the 4 GiB aperture's leaves, an eighth of the 16 GiB one's). */
    uint32_t *alias_scratch_=nullptr;
    uint64_t aperture_=0;
    unsigned output_bits_=0,input_bits_=0;
    bool ready_=false,used_=false,paged_=false;
public:
    enum Step : uint32_t {Allocate=1,Prepare,Program,Attach,Lpac,VmAttach,Map,Ready};
    /* 4 GiB with a 32-bit input: 1 L1 + 4 L2 + 2048 L3 pages; 2 GiB: 1 + 2 + 1024; 16 GiB with a 34-bit input: 1 + 16 + 8192, 32 MiB
     * (ARCHITECTURE 4.6.1). The alias scratch holds one entry per range of the smaller compared side: never more than the VM's
     * 262144 table ranges, whatever the aperture. */
    enum : size_t {TablePages=2053,TablePages2G=1027,TablePages16G=8209,AliasScratchEntries=size_t(1)<<19};
    NativeAdrenoGpuContext()=default;
    NativeAdrenoGpuContext(const NativeAdrenoGpuContext &)=delete;
    NativeAdrenoGpuContext &operator=(const NativeAdrenoGpuContext &)=delete;
    /* One attempt per object. progress (may be null) is called before each step. The report's streams counts both routes. */
    IOReturn bringUp(const NativeAdrenoGpuContextConfig &config,void (*progress)(uint32_t step),NativeAdrenoGmuContextReport *report);
    bool ready() const {return ready_;}
    const NativeAdrenoMemory &buffer(unsigned index) const {return buffers_[index];}
    /* physical, bytes, iova and the CPU (write-combined) view of every kernel buffer, only after Ready. */
    IOReturn buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const;
    NativeAdrenoVm *vm() {return ready_?&vm_:nullptr;}
    NativeAdrenoSmmuContext &smmu() {return smmu_;}
    uint64_t ttbr0() const {return smmu_.programReport()->want.ttbr0;}   /* what the context bank has, with the ASID */
    uint64_t apertureBytes() const {return aperture_;}
    /* The input size the context was prepared with: the SMMU's in paged mode, else 34 bits for the 16 GiB aperture and 32 (the publish
     * shell's input_bits). */
    unsigned inputBits() const {return input_bits_;}
    uint64_t guardTable() const {return guard_.spanCount()?guard_.spans()[0].physical:0;}
    unsigned outputBits() const {return output_bits_;}
    bool paged() const {return paged_;}             /* UniXNU-piano: GPU-PAGED P1 */
    /* The client window of the aperture: [GpuClientBase, aperture end) (ARCHITECTURE 6.2). */
    uint64_t clientEnd() const {return aperture_;}
};
/* The context that last reached Ready (the board's; null before): its VM and its buffers for the publish shell. */
extern "C" IOReturn NativeAdrenoGpuContextBuffers(NativeAdrenoGpuBuffer out[GpuBufferCount]);
extern "C" NativeAdrenoVm *NativeAdrenoGpuContextVm();
#endif
