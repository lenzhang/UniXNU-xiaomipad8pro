/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-24, W-133, fix-v6-kernel-ool-submit-1224): how AGXDeviceUserClient::externalMethod routes one call's structure
 * input, and the Submit entry's counters (machdep.piano_adreno_submit_entry). Pure code: the kernel entry and the host tests run the
 * same functions (tests/test_entry.cpp; the c179 bundle host's interposer models the kernel with them).
 *
 * XNU's is_io_connect_method (iokit/Kernel/IOUserClient.cpp, k27 tree ~5135-5225) hands a structure input over in one of two forms:
 *   in band (IOKitLib sends inputStructCnt <= sizeof(io_struct_inband_t), 4096 bytes): structureInput is the MIG copy, structureInputSize
 *     its bytes, structureInputDescriptor NULL;
 *   out of line (more than 4096 bytes): structureInputDescriptor is a kIODirectionOut | kIOMemoryMapCopyOnWrite descriptor of the
 *     caller's range, and structureInput is STILL the MIG in-band buffer (non-NULL) with structureInputSize 0.
 * Only the descriptor says "out of line". KC 678a9098 keyed its out-of-line path on a NULL structureInput, which XNU never passes: every
 * out-of-line SubmitJob fell through to the selector table and was answered kIOReturnUnsupported with no line and no job (W-133, pad1
 * 12-23: 3814 of 3974 WindowServer command buffers). */
#ifndef NATIVE_ADRENO_ENTRY_H
#define NATIVE_ADRENO_ENTRY_H
#include "NativeAdrenoABI.h"
#include <stdint.h>
#include <string.h>

enum : uint32_t {
    NativeAdrenoTunnelMagic = 0x4e544e4c,   /* 'NTNL': {magic, ABI method, payload...} on any admitted selector */
    NativeAdrenoTunnelProbe = 0xffffffffu,  /* the method that only proves its selector was admitted */
    NativeAdrenoTunnelHeaderBytes = 8
};
enum NativeAdrenoEntryRoute : uint8_t {
    NativeAdrenoRouteTable,       /* in band, no tunnel header: the selector table (exact record sizes) */
    NativeAdrenoRouteProbe,       /* in band, the tunnel probe */
    NativeAdrenoRouteTunnel,      /* in band, tunneled: the method in the header, the payload after it */
    NativeAdrenoRouteSubmit,      /* in band on selector 23 itself: the record from byte 0 */
    NativeAdrenoRouteOutOfLine    /* the structure input descriptor (NativeAdrenoEntrySpan) */
};
/* The in-band decision reads nothing but the in-band bytes XNU already copied: no allocation, no mapping, no lock. */
static inline NativeAdrenoEntryRoute NativeAdrenoEntryRouteOf(uint32_t selector,const void *input,uint64_t input_size,bool descriptor,
    uint32_t *method)
{
    if(descriptor)return NativeAdrenoRouteOutOfLine;
    if(input && input_size>=NativeAdrenoTunnelHeaderBytes) {
        uint32_t header[2];
        memcpy(header,input,sizeof header);
        if(header[0]==NativeAdrenoTunnelMagic) {
            *method=header[1];
            return header[1]==NativeAdrenoTunnelProbe?NativeAdrenoRouteProbe:NativeAdrenoRouteTunnel;
        }
    }
    *method=selector;
    return selector==NativeAdrenoMethodSubmitJob?NativeAdrenoRouteSubmit:NativeAdrenoRouteTable;
}

/* The Submit entry's counters, in machdep.piano_adreno_submit_entry's order. The first three describe accepted arrivals; every other one
 * counts one non-success answer of the entry by its site, so a tablet run names where a Submit stopped (the silent Unsupported is gone:
 * a call with no method at its selector is "selector"). Busy / retry answers are broken down further in machdep.piano_adreno_submit_retry.
 *   inband      SubmitJob records that arrived in band (tunneled or on selector 23)
 *   ool         SubmitJob records that arrived out of line and were handed to the record's copy
 *   ool_max     the largest such record, bytes (without the tunnel header)
 *   selector    no ABI method at the call's selector (kIOReturnUnsupported), any method
 *   ool_size    an out-of-line input shorter than a tunnel header or longer than the largest record the format describes (BadArgument)
 *   ool_method  an out-of-line input that is not a SubmitJob record: nothing else is ever larger than in band (BadArgument)
 *   ool_read    the descriptor could not be wired (prepare) or its header read (BadArgument)
 *   shape       no record, a reply that is not one NativeAdrenoAbiSubmitReply, or scalars on selector 23 in either band (BadArgument)
 *   record      the record's one copy refused it: size not what its counts say, a count past its bound, unreadable bytes (BadArgument)
 *   no_memory   the pin table's storage (NoMemory)
 *   closed      the connection is closing, not ready, lost, or a hand-off connection without a GPU core
 *   busy        Busy or NativeAdrenoSubmitRetry from the submission (per reason: machdep.piano_adreno_submit_retry)
 *   refused     the submission refused a validated record (the console's "submit refused:" line names the check) */
enum NativeAdrenoEntryCounter : uint8_t {
    NativeAdrenoEntryInBand,NativeAdrenoEntryOutOfLine,NativeAdrenoEntryOutOfLineMax,
    NativeAdrenoEntrySelector,NativeAdrenoEntryOolSize,NativeAdrenoEntryOolMethod,NativeAdrenoEntryOolRead,NativeAdrenoEntryShape,
    NativeAdrenoEntryRecord,NativeAdrenoEntryNoMemory,NativeAdrenoEntryClosed,NativeAdrenoEntryBusy,NativeAdrenoEntryRefused,
    NativeAdrenoEntryCounters,
    NativeAdrenoEntryNone=NativeAdrenoEntryCounters   /* an answer that is not a refusal */
};
struct NativeAdrenoSubmitEntryInfo {
    uint64_t counters[NativeAdrenoEntryCounters];
};
static inline const char *NativeAdrenoEntryCounterName(unsigned counter)
{
    static const char *const names[NativeAdrenoEntryCounters]={"inband","ool","ool_max","selector","ool_size","ool_method","ool_read",
        "shape","record","no_memory","closed","busy","refused"};
    static_assert(NativeAdrenoEntryCounters==13,"a new counter needs its sysctl name");
    return counter<NativeAdrenoEntryCounters?names[counter]:nullptr;
}
/* One count, and the out-of-line maximum: relaxed atomics on the counters' array, no lock (the in-band path pays one atomic add). */
static inline void NativeAdrenoEntryNote(uint64_t *counters,NativeAdrenoEntryCounter which)
{
    if(which<NativeAdrenoEntryCounters)__atomic_fetch_add(&counters[which],1,__ATOMIC_RELAXED);
}
static inline void NativeAdrenoEntryNoteBytes(uint64_t *counters,uint64_t bytes)
{
    uint64_t seen=__atomic_load_n(&counters[NativeAdrenoEntryOutOfLineMax],__ATOMIC_RELAXED);
    while(bytes>seen && !__atomic_compare_exchange_n(&counters[NativeAdrenoEntryOutOfLineMax],&seen,bytes,true,__ATOMIC_RELAXED,
        __ATOMIC_RELAXED)) {}
}
/* The publish shell's counters (NativeAdrenoPublish.cpp), for machdep.piano_adreno_submit_entry (board/PianoA830.cpp). */
extern "C" void native_adreno_submit_entry_stats(NativeAdrenoSubmitEntryInfo *out);

/* An out-of-line input's bounds, checked on its length before anything is wired: the tunnel header must be readable, and the whole may
 * be at most a tunnel header and the largest record the format can describe (NativeAdrenoAbiMaxSubmitJobBytes: every count at its ABI
 * ceiling, 135632 bytes; the pins at NativeAdrenoAbiMaxPins, which is every live object of a connection). That is the only ceiling: the
 * record's own counts then fix its exact size (NativeAdrenoPinTable::prepare), so no smaller number refuses a record the format allows. */
static inline bool NativeAdrenoEntryOutOfLineLength(uint64_t length)
{
    return length>=NativeAdrenoTunnelHeaderBytes && length<=NativeAdrenoTunnelHeaderBytes+uint64_t(NativeAdrenoAbiMaxSubmitJobBytes);
}
/* Where an out-of-line record lies in the descriptor: [offset, offset + bytes). */
struct NativeAdrenoOutOfLineSpan {
    uint32_t method;
    uint64_t offset,bytes;
};
/* From the descriptor's first eight bytes (read once): a tunneled record starts after {magic, method}; on selector 23 itself it starts at
 * byte 0 (its first word is buffer_count, at most NativeAdrenoAbiMaxBuffers, never the magic). Only a SubmitJob record is ever larger
 * than in band. Returns the refusal's counter, or NativeAdrenoEntryNone with *out filled. */
static inline NativeAdrenoEntryCounter NativeAdrenoEntrySpan(uint32_t selector,uint64_t length,const uint32_t header[2],
    NativeAdrenoOutOfLineSpan *out)
{
    if(!NativeAdrenoEntryOutOfLineLength(length))return NativeAdrenoEntryOolSize;
    const bool tunneled=header[0]==NativeAdrenoTunnelMagic;
    const uint32_t method=tunneled?header[1]:selector;
    if(method!=NativeAdrenoMethodSubmitJob)return NativeAdrenoEntryOolMethod;
    const uint64_t offset=tunneled?NativeAdrenoTunnelHeaderBytes:0,bytes=length-offset;
    if(bytes<NativeAdrenoAbiSubmitJobHeaderBytes || bytes>NativeAdrenoAbiMaxSubmitJobBytes)return NativeAdrenoEntryOolSize;
    *out={method,offset,bytes};
    return NativeAdrenoEntryNone;
}
#endif
