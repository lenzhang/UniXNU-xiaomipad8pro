/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-25, W-220): is this surface the display's own right now, so that the display is the reader of what is drawn
 * into it next? A display hold (GopDisplayHold.h) keeps back swaps and nothing else: a frame may be handed over on one only then.
 *
 * The answer is a state, not a history. A compositor turns over a few surfaces (two or three for WindowServer), draws into one that is
 * off the screen, and swaps it. So a surface is the display's own while all of this holds:
 *   - the display driver admitted it for scanout, in the chain it is showing now, at most Turns admissions ago;
 *   - it is not the last one admitted: that one is on the screen, and whoever draws into it now does not draw the next frame;
 *   - what was written into it since is one frame, the newest one drawn for this lane (in one buffer or in several), and only the
 *     process that hands it over wrote.
 * A chain ends with a mode change, the display going off or on, and a surface it did not have before once it has gone round.
 *
 * Portable: the display driver's events and the render server's question, no locks, no pointers kept. NativeAdrenoSurfaceSync.cpp
 * holds the state; the frontend's host model (DirectBundleInterposer.cpp) runs the same code. Zero bytes are the empty state. */
#ifndef NATIVE_ADRENO_SCANOUT_H
#define NATIVE_ADRENO_SCANOUT_H
#include <stdint.h>

/* One surface's part. */
struct NativeAdrenoScanoutUse {
    uint64_t chain,turn;    /* the chain that admitted it last (0: none) and its place there */
    uint64_t frame;         /* the lane's frame drawn into it since, 0: none */
    bool strayed;           /* another process wrote it since */

    /* Without the lock: whether NativeAdrenoScanout::wrote has anything to note. */
    bool used() const {return __atomic_load_n(&chain,__ATOMIC_RELAXED)!=0;}
};

class NativeAdrenoScanout {
public:
    enum : uint32_t {Lanes=4};      /* two displays, each with the desktop and the cursor */
    /* WindowServer's third surface sits out for some frames and comes back, seldom after more than eight (3 of 152 frames on the
     * tablet, 12-24, which then wait). Longer than that, it may as well be nobody's. */
    enum : uint64_t {Turns=8};

    /* The display driver admitted a swap that puts this surface on the lane. nullptr: one no GPU connection imported. */
    void admit(uint32_t lane,NativeAdrenoScanoutUse *use)
    {
        if(lane>=Lanes)return;
        Lane &l=lanes_[lane];
        const bool member=use && l.chain && use->chain==l.chain && use->turn>=l.first;
        if(!member || use->turn!=l.last) {
            if(!l.chain || (!member && l.closed))l={++chains_,l.last,0,0,false};
            if(member && !l.closed) {l.closed=true;l.first=use->turn;}   /* it has gone round: who was not in that round is out */
            ++l.last;
        }
        if(!use)return;
        __atomic_store_n(&use->chain,l.chain,__ATOMIC_RELAXED);
        use->turn=l.last;use->frame=0;use->strayed=false;
    }
    /* A mode change, the display went off or on, the display is gone. */
    void end(uint32_t lane)
    {
        if(lane<Lanes)lanes_[lane].chain=0;
    }
    /* A job that writes the surface was issued. ours: no other process wrote it before. */
    void wrote(NativeAdrenoScanoutUse &use,bool ours)
    {
        Lane *l=laneOf(use);
        if(!ours)use.strayed=true;
        else if(l && !use.frame)use.frame=++l->frame;
    }
    /* The render server hands over what it drew into the surface, before or after the jobs are issued. True: to the display. */
    bool handOver(NativeAdrenoScanoutUse &use)
    {
        Lane *l=laneOf(use);
        if(!l || use.strayed || use.turn<l->first || use.turn==l->last || l->last-use.turn>Turns)return false;
        if(!use.frame)use.frame=++l->frame;
        return use.frame==l->frame;   /* not once another surface of the lane had its turn */
    }

private:
    struct Lane {
        uint64_t chain,last;    /* 0: no chain; the newest turn */
        uint64_t first;         /* the oldest turn that still belongs to the chain */
        uint64_t frame;         /* the newest frame drawn */
        bool closed;            /* a surface came round again: the chain is complete */
    };
    Lane *laneOf(const NativeAdrenoScanoutUse &use)
    {
        for(Lane &l:lanes_)if(use.chain && l.chain==use.chain)return &l;
        return nullptr;
    }
    Lane lanes_[Lanes];
    uint64_t chains_;
};
#endif
