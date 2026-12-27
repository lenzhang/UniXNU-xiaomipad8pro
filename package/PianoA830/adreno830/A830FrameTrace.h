/* SPDX-License-Identifier: MIT */
#ifndef A830_FRAME_TRACE_H
#define A830_FRAME_TRACE_H
/* The GPU's points of the frame timeline (../../include/PianoFrameTrace.h: machdep.piano_trace_gpu, off by default). The ring is defined
 * and registered in board/PianoA830.cpp. While it is off a point is one relaxed load and a branch, and its arguments are not computed.
 * The host tests run the same points into a830TraceSink. */
#include "../../include/PianoFrameTrace.h"
#include "A830Sched.h"
#ifndef ADRENO830_HOST_TEST
extern "C" PianoTraceRing piano_trace_gpu;
extern "C" int proc_selfpid(void);
static inline uint32_t a830TracePid(void) {return uint32_t(proc_selfpid());}
static inline bool a830TraceOn(void) {return pianoTraceOn(&piano_trace_gpu);}
#define A830_TRACE(kind,a,b,c) PIANO_TRACE(&piano_trace_gpu,(kind),(a),(b),(c))
#else
inline void (*a830TraceSink)(uint32_t kind,uint32_t a,uint32_t b,uint32_t c)=nullptr;
static inline uint32_t a830TracePid(void) {return 100;}
static inline bool a830TraceOn(void) {return a830TraceSink!=nullptr;}
#define A830_TRACE(kind,a,b,c) do {if(a830TraceSink)a830TraceSink((kind),(a),(b),(c));} while(0)
#endif
/* The start of a span an entry tells: read only while the ring is on (0: it was off). */
static inline uint64_t a830TraceClock(void) {return a830TraceOn()?a830Now():0;}
static inline uint32_t a830TraceUs(uint64_t from,uint64_t to)
{
    if(!from || to<=from)return 0;
    const uint64_t us=a830AbsToNs(to-from)/1000;
    return us>0xffff?0xffffu:uint32_t(us);
}
#endif
