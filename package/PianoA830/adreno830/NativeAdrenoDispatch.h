/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPATCH_H
#define NATIVE_ADRENO_DISPATCH_H

#include <stdint.h>

struct NativeAdrenoDispatchStats {
    uint32_t display=0,ordinary=0,overtakes=0,fair=0,throttled=0;
};

#ifdef ADRENO830_MACOS
bool native_adreno_dispatch_stats(NativeAdrenoDispatchStats &out);
#endif

/* The macOS submit shell serializes this state. Requests live on the calling
 * threads' stacks, with their connections pinned. Only the chosen thread
 * may attempt publication. A parked request has no BO references or fence. */
class NativeAdrenoDispatch {
public:
    struct Request {
        const void *task;
        Request *next=nullptr;
        bool linked=false;
    };
    enum Turn {Wait, WaitFence, Publish};
    static constexpr unsigned DisplayBurst=4;
    constexpr NativeAdrenoDispatch()=default;
    NativeAdrenoDispatch(const NativeAdrenoDispatch &)=delete;
    NativeAdrenoDispatch &operator=(const NativeAdrenoDispatch &)=delete;

    const void *owner() const {return owner_;}
    bool pending() const {return head_!=nullptr;}
    void setOwner(const void *owner)
    {
        if(owner_!=owner) {owner_=owner;display_run_=0;}
    }
    void append(Request &request)
    {
        *tail_=&request;
        tail_=&request.next;
        request.linked=true;
    }
    bool remove(Request &request)
    {
        if(!request.linked)return false;
        Request **link=&head_;
        while(*link!=&request)link=&(*link)->next;
        *link=request.next;
        if(!*link)tail_=link;
        request.next=nullptr;
        request.linked=false;
        if(!head_)display_run_=0;
        return true;
    }

    Turn select(Request &request,uint32_t completed,uint32_t &fence)
    {
        if(active_)return Wait;
        if(ordinary_fence_ && int32_t(completed-ordinary_fence_)>=0)ordinary_fence_=0;
        Request *display=nullptr,*ordinary=nullptr;
        for(Request *p=head_;p;p=p->next) {
            if(owner_ && p->task==owner_) {
                if(!display)display=p;
            } else if(!ordinary)ordinary=p;
            if(ordinary && display)break;
        }
        if(!ordinary)display_run_=0;
        const bool fair=display && ordinary && display_run_>=DisplayBurst;
        const bool prefer_display=display && !fair;
        if(&request!=(prefer_display?display:ordinary))return Wait;
        // Retain at most one published ordinary job once the display has
        // an owner. A display job can still enter immediately behind it.
        if(!prefer_display && owner_ && ordinary_fence_) {
            fence=ordinary_fence_;
            ++stats_.throttled;
            return WaitFence;
        }
        active_=&request;
        active_owner_=owner_;
        active_display_=prefer_display;
        active_contended_=display && ordinary;
        active_overtake_=prefer_display && head_!=display;
        return Publish;
    }
    void finish(uint32_t fence,bool retry)
    {
        if(fence) {
            if(active_display_) {
                ++stats_.display;
                if(active_overtake_)++stats_.overtakes;
                if(active_contended_ && active_owner_==owner_)++display_run_;
            } else {
                ordinary_fence_=fence;
                ++stats_.ordinary;
                if(active_contended_)++stats_.fair;
                display_run_=0;
            }
        }
        if(!retry)remove(*active_);
        active_=nullptr;
    }

    NativeAdrenoDispatchStats stats() const {return stats_;}

private:
    Request *head_=nullptr,**tail_=&head_,*active_=nullptr;
    const void *owner_=nullptr,*active_owner_=nullptr;
    uint32_t ordinary_fence_=0;
    unsigned display_run_=0;
    bool active_display_=false,active_contended_=false,active_overtake_=false;
    NativeAdrenoDispatchStats stats_{};
};
#endif
