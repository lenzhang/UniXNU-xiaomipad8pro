/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PLACES_H
#define NATIVE_ADRENO_PLACES_H
#include <stddef.h>
#include <stdint.h>
/* The GPU address window of one connection. Every connection maps into the one GPU address space (one SMMU context), so the windows never
 * overlap: a GPU page fault names its connection by the faulting address (ARCHITECTURE 4.12.3, 6.2). */
struct NativeAdrenoClientWindow {uint64_t start,bytes;};
/* No place: every one is taken, or an address in no window. */
enum : unsigned {NativeAdrenoNoPlace=UINT32_MAX};
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-12-23, W-091): the connections' places. A place's window follows from its number, so there is no table of them and no
 * number of ours that ends them: they end with the aperture, which is the SMMU's whole input size (48 bits on SM8750, IDR2.UBS).
 *  - Place 0 is WindowServer's (its first connection's): 63.5 GiB at 448 GiB. It imports every window of every app into its own space, so
 *    its window holds the memory budget (NativeAdrenoGpuBudget.h) at least twice: fragmentation cannot refuse an import before memory does.
 *  - Every other place is any process's, 40 GiB each, by the same rule: the window holds the memory budget at least twice (17.25 GiB
 *    with 24 GB of memory), so that memory refuses an app, never the window. Until 2026-12-30 a window was 10 GiB, the size of the
 *    per-process memory cap (piano-gpu-mem-cap-mib=10240) that IMPL-WP5 retired: after it the budget was larger than the window, and
 *    a process that imported a 14.5 GiB model file in 4 GiB pieces ran out of addresses with 9 GiB mapped and the budget not half used.
 *    LowPlaces of them from 8 GiB up to 448 GiB, the rest from 512 GiB on.
 * The lowest free place is taken first, so the first LowPlaces connections stay below 2^39, the input size of the 512 GiB table before
 * this one; a session with more of them (38 at once were seen on the tablet) uses the places from 512 GiB on. There are no places kept back for a class of processes: until then a table of 64 windows kept some for the
 * listed ones and refused the apps (sweep 2026-12-23: 29 refusals in one walk through System Settings). */
class NativeAdrenoPlaceMap final {
    unsigned count_=0;
public:
    static constexpr uint64_t GiB=UINT64_C(1)<<30,RenderStart=448*GiB,RenderBytes=63*GiB+GiB/2,LowStart=8*GiB,HighStart=512*GiB,
        PlaceBytes=40*GiB,TopGuard=8192;                  /* the guard is never mapped: below the aperture's end */
    static constexpr unsigned LowPlaces=11;
    constexpr NativeAdrenoPlaceMap()=default;
    /* aperture_end: DeviceInfo's va_start + va_size. No place at all below 512 GiB. */
    constexpr explicit NativeAdrenoPlaceMap(uint64_t aperture_end):
        count_(aperture_end<HighStart?0:1+LowPlaces+(aperture_end-HighStart<TopGuard?0u:
            unsigned((aperture_end-HighStart-TopGuard)/PlaceBytes))) {}
    /* The connections there can be at once, WindowServer's included. */
    constexpr unsigned count() const {return count_;}
    constexpr NativeAdrenoClientWindow window(unsigned place) const
    {
        if(place>=count_)return {0,0};
        if(!place)return {RenderStart,RenderBytes};
        const uint64_t n=place-1;
        return {n<LowPlaces?LowStart+n*PlaceBytes:HighStart+(n-LowPlaces)*PlaceBytes,PlaceBytes};
    }
    /* The place whose window holds a GPU address. */
    constexpr unsigned at(uint64_t address) const
    {
        if(!count_)return NativeAdrenoNoPlace;
        if(address>=RenderStart && address-RenderStart<RenderBytes)return 0;
        if(address>=HighStart) {
            const uint64_t n=(address-HighStart)/PlaceBytes;
            return n<count_-1-LowPlaces?unsigned(1+LowPlaces+n):NativeAdrenoNoPlace;
        }
        if(address<LowStart || address>=LowStart+LowPlaces*PlaceBytes)return NativeAdrenoNoPlace;
        return unsigned(1+(address-LowStart)/PlaceBytes);
    }
    /* The end (exclusive) of the highest window. */
    constexpr uint64_t windowsEnd() const
    {
        if(!count_)return 0;
        const NativeAdrenoClientWindow last=window(count_-1);
        return count_>1+LowPlaces?last.start+last.bytes:RenderStart+RenderBytes;
    }
    /* The place a new connection takes: 0 for the render server while it is free, else the lowest free one. free(place) is asked in
     * order and must be true for a place nobody ever had. */
    template<class Free> unsigned pick(bool render_server,const char * /*name*/,Free free) const
    {
        for(unsigned place=render_server?0:1;place<count_;++place)if(free(place))return place;
        return NativeAdrenoNoPlace;
    }
};
static_assert(NativeAdrenoPlaceMap::LowStart+NativeAdrenoPlaceMap::LowPlaces*NativeAdrenoPlaceMap::PlaceBytes<=NativeAdrenoPlaceMap::RenderStart &&
              NativeAdrenoPlaceMap::RenderStart+NativeAdrenoPlaceMap::RenderBytes<=NativeAdrenoPlaceMap::HighStart-NativeAdrenoPlaceMap::TopGuard &&
              NativeAdrenoPlaceMap(UINT64_C(1)<<48).count()==6552 && NativeAdrenoPlaceMap(UINT64_C(1)<<39).count()==12 &&
              NativeAdrenoPlaceMap(UINT64_C(1)<<48).windowsEnd()<=(UINT64_C(1)<<48)-NativeAdrenoPlaceMap::TopGuard,"the places' windows");
#endif
#endif
