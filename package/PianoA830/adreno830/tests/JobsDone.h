/* SPDX-License-Identifier: MIT */
/* The rings of A830FakeCp.h under a test that says itself which jobs the GPU has finished. */
#ifndef JOBS_DONE_H
#define JOBS_DONE_H
#include "A830FakeCp.h"
#include "NativeAdrenoSubmit.h"

/* Every job up to this fence is over, on whatever ring it is; those behind them get the rings. Nobody has retired them yet.
 * False: one is left that only a retirement ends, for it was given up in line. */
[[nodiscard]] inline bool jobsDone(FakeCp &cp,NativeAdrenoSubmit &submit,uint32_t fence)
{
    const NativeAdrenoFenceLine &line=submit.line();
    for(bool any=true;any;) {
        any=false;
        for(uint32_t at=line.lowWater()+1;int32_t(fence-at)>=0;++at) {
            unsigned ring=0;
            uint32_t number=0;
            if(!at || !line.on(at,&ring,&number))continue;
            const uint32_t last=cp.rings[ring].lastSubmitted();
            cp.finished(ring,last-((last-number)&0x0fffffff));   /* the line keeps 28 bits of it */
            any=true;
        }
        submit.place();
    }
    return int32_t(line.lowWater()-fence)>=0;
}
#endif
