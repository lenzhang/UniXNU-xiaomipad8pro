/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PLACE_REGISTRY_H
#define NATIVE_ADRENO_PLACE_REGISTRY_H
#include "NativeAdrenoBlocks.h"
#include "NativeAdrenoPublish.h"   /* NativeAdrenoPlaceMap */
/* UniXNU-piano (2026-12-23, W-091): who holds which place of the GPU address space (NativeAdrenoPlaceMap). It was an array of 64; now it
 * grows a block at a time, up to the places the map has, and that end is the hardware's: the SMMU's input size.
 * A place holds a live connection, or an orphan (the core of a closed one whose jobs or mappings still drain), or nothing. It is taken
 * by connect(), and free again after disconnect() without an orphan or after reaped(). The registry's lock (the publish shell's g.lock)
 * serialises every call; Record, what the shell keeps about a place across its connections, never moves and is never given back, so a
 * reader that brings its own ordering may read it without the lock (at()). */
template<class Connection,class Box,class Record> class NativeAdrenoPlaceRegistry final {
public:
    struct Place : Record {Connection *connection;Box *orphan;};
private:
    NativeAdrenoPlaceMap map_;
    NativeAdrenoBlocks<Place,64,false> places_;
    uint32_t live_=0,orphans_=0,peak_=0,refused_=0;
public:
    /* The map's directory and the first block, charged to budget (null: none). False without memory or budget, or for a map without
     * a place. */
    bool prepare(const NativeAdrenoPlaceMap &map,NativeAdrenoTableBudget *budget=nullptr)
    {
        if(!places_.chargeTo(budget) || !places_.prepare(map.count()))return false;
        if(!places_.reach(1)) {places_.release();return false;}
        map_=map;
        return true;
    }
    bool prepared() const {return places_.prepared();}
    const NativeAdrenoPlaceMap &map() const {return map_;}
    /* The places that have memory (every connection's is among them), and theirs. */
    unsigned reached() const {const uint32_t n=places_.reached(),most=map_.count();return n<most?n:most;}
    size_t bytes() const {return places_.bytes();}
    /* Null for a place that has no memory yet. */
    Place *at(unsigned place) const {return place<reached()?&places_[place]:nullptr;}
    Connection *connection(unsigned place) const {const Place *p=at(place);return p?p->connection:nullptr;}
    Box *orphan(unsigned place) const {const Place *p=at(place);return p?p->orphan:nullptr;}
    /* The place for a new connection of process name; NativeAdrenoNoPlace when every place it may have is taken. */
    unsigned pick(bool render_server,const char *name) const
    {
        return map_.pick(render_server,name,[this](unsigned place) {return !connection(place) && !orphan(place);});
    }
    /* Memory up to the picked place. False: none, or the budget refused (overBudget); what exists stays. */
    bool reach(unsigned place) {return place<map_.count() && places_.reach(place+1);}
    bool overBudget() const {return places_.overBudget();}
    void connect(unsigned place,Connection *connection)
    {
        places_[place].connection=connection;
        if(++live_>peak_)peak_=live_;
    }
    /* The connection is gone; orphan: its core, while that still holds objects. */
    void disconnect(unsigned place,Box *orphan)
    {
        places_[place].connection=nullptr;--live_;
        if(orphan) {places_[place].orphan=orphan;++orphans_;}
    }
    /* The orphan's core released everything: the place is free. */
    void reaped(unsigned place) {places_[place].orphan=nullptr;--orphans_;}
    void refuse() {++refused_;}
    uint32_t live() const {return live_;}
    uint32_t orphans() const {return orphans_;}
    uint32_t peak() const {return peak_;}         /* the most live at once */
    uint32_t refused() const {return refused_;}   /* opens that found every place taken */
    /* f(place number, Place &) for every place that is not free. */
    template<class F> void each(F f) const
    {
        for(unsigned place=0,end=reached();place<end;++place) {
            Place &p=places_[place];
            if(p.connection || p.orphan)f(place,p);
        }
    }
    void release() {places_.release();map_=NativeAdrenoPlaceMap();live_=orphans_=0;}
};
#endif
