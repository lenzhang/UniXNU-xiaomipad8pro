/* SPDX-License-Identifier: MIT */
#ifndef A830_MIRROR_H
#define A830_MIRROR_H
/* W-663: the copies of a mirrored display, which Core Animation asks Apple's scaler for (board/PianoA830Mirror.cpp), drawn by the Adreno's
 * 2D engine. Adapted from yzddmr6/onepluspad-2pro-macos f446e348, drivers/soc/gpu/Sm8750Gpu/adreno830/Adreno830Mirror.h and Adreno830Scale.h
 * (MIT). Ours: what a surface's pixels are follows our Metal driver (SurfacePixels.h), the jobs go through a connection of our ABI, and
 * the surfaces stay imported between two frames (../UPSTREAM). */
#include "A830Regs.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoOwnClient.h"
#include "../../NativeGopDisplay/SurfacePixels.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

class OSObject;

/* macOS 26C91 IOSurfaceAcceleratorTransformSurface, prepareTransformRectangles and prepareTransformBuffersAndOptions.
 * The source is in 16.16 pixels, the destination in whole pixels. An absent rectangle is all zeros. */
struct MirrorRequest {
    uint32_t source,destination;
    uint64_t callback,context,info,options,from[4];
    uint32_t width,height;
    uint64_t swap[2];
    uint32_t to[4],targetWidth,targetHeight;
    struct Event {uint32_t port,pad;uint64_t wait,signal;} events[2];      /* of the source and of the destination */
    uint8_t extra[0xcc-0xa8];
    uint16_t alpha,red,green,blue;                                         /* of a write-only request */
    uint8_t more[0x110-0xd4];
    /* prepareTransformBuffersAndOptions clears both type words of each 0x28 byte entry. */
    struct Color {uint32_t type,data[4],second,more[4];} colors[4];
};
static_assert(sizeof(MirrorRequest)==0x1b0 && __builtin_offsetof(MirrorRequest,from)==0x28 &&
              __builtin_offsetof(MirrorRequest,to)==0x60 && __builtin_offsetof(MirrorRequest,events)==0x78 &&
              __builtin_offsetof(MirrorRequest,alpha)==0xcc && __builtin_offsetof(MirrorRequest,colors)==0x110);

enum : uint64_t {
    MirrorNearest=1ull<<7,
    MirrorWriteOnly=1ull<<49,                          /* the border around a picture of another shape: black, the source is not read */
    /* What a request has besides and changes no pixel here: OptOutBlitClip, the bit of a transform, DitherControl 1, the matrix of a
     * YCbCr destination (15 to 17, from the surface's property; only RGB is drawn), NoCoalesceAsyncIOFenceWrites and
     * DestinationSurfaceDisplayBound. */
    MirrorOther=1ull<<8|1ull<<12|1ull<<13|7ull<<15|1ull<<52|1ull<<53,
};
enum : uint64_t {MirrorMemoryBytes=UINT64_C(256)<<20};                     /* the most one surface's memory has, and its room in the GPU's space */

struct MirrorBox {
    int32_t x,y,w,h;
    bool in(uint32_t width,uint32_t height) const
    {
        return x>=0 && y>=0 && w>0 && h>0 && uint32_t(w)<=width && uint32_t(h)<=height && uint32_t(x)<=width-uint32_t(w) &&
               uint32_t(y)<=height-uint32_t(h);
    }
};

/* What IOSurface.kext says of a surface. */
struct MirrorFacts {
    uint32_t format,planes,compression,elementWidth,elementHeight;
    uint64_t width,height,base,pitch;                                      /* of a surface without planes */
    uint64_t planeOffset,planePitch,planeWidth,planeHeight,elementBytes;   /* of plane 0 */
    uint64_t start,bytes,memoryBytes;                                      /* the surface's part of its memory, and all of that */
};
struct MirrorSurface {
    OSObject *object;                                                      /* with a reference */
    IOMemoryDescriptor *memory;
    uint64_t start,memoryBytes;
    uint32_t id,format;                                                    /* format: of plain rows */
    SurfacePixels pixels;                                                  /* from start on */
};

/* Fills in s.format and s.pixels: nullptr, or why such a surface is not drawn. tiles: what the connection's device information says of the
 * desktop's surfaces. The pixels are where our Metal driver has them, for this kernel's word is the same for both (DirectSurface.inc): a
 * desktop of a display mode's size in UBWC tiles, anything else in the rows IOSurface describes, a lossless format's in its plane 0. */
inline const char *mirrorPlace(MirrorSurface &s,const MirrorFacts &f,uint32_t width,uint32_t height,bool tiles)
{
    s.start=f.start;s.memoryBytes=f.memoryBytes;s.format=f.format;
    if(f.width!=width || f.height!=height || f.planes>1)return "a surface's shape";
    if(!f.bytes || !f.memoryBytes || f.memoryBytes>MirrorMemoryBytes || f.memoryBytes%4096 || f.start>f.memoryBytes ||
       f.bytes>f.memoryBytes-f.start)return "a surface's memory";
    uint64_t pixelBytes=4;
    bool lossless=false;
    switch(f.format) {
    case 0x26424741:s.format=0x42475241;lossless=true;break;               /* '&BGA' */
    case 0x266c3172:s.format=0x6c313072;lossless=true;break;               /* '&l1r' */
    case 0x26773372:s.format=0x77333072;lossless=true;break;               /* '&w3r' */
    case 0x26526841:s.format=0x52476841;lossless=true;pixelBytes=8;break;  /* '&RhA' */
    case 0x42475241:case 0x6c313072:case 0x77333072:break;                 /* 'BGRA', 'l10r', 'w30r' */
    case 0x52476841:pixelBytes=8;break;                                    /* 'RGhA' */
    default:return "a surface's format";
    }
    if(lossless && f.planes!=1)return "a surface's plane";
    if(f.planes && (f.planeWidth!=width || f.planeHeight!=height || f.elementBytes!=pixelBytes || f.elementWidth!=1 || f.elementHeight!=1))
        return "a surface's plane";
    s.pixels=surfacePixels({f.format,f.planes,f.compression,f.planeOffset,width,height,f.elementBytes,f.bytes},tiles,true);
    if(s.pixels.compressed())return f.start%4096?"a surface's start":nullptr;   /* the flags begin on a page */
    const uint64_t at=f.planes?f.planeOffset:f.base,row=f.planes?f.planePitch:f.pitch;
    /* A830Regs.h: base and pitch in 64 bytes, a pitch of at most one full 14-bit row of 'RGhA'. */
    if(row<width*pixelBytes || row>16384*8 || ((f.start+at)|row)&63)return "a surface's rows";
    if(at>=f.bytes || row*height>f.bytes-at)return "a surface's memory";
    s.pixels.offset=at;s.pixels.bytesPerRow=row;s.pixels.bytes=row*height;
    return nullptr;
}

struct MirrorImport;
struct MirrorJob {
    MirrorRequest q;
    MirrorBox source,destination;
    bool fill,nearest;
    uint32_t black;
    MirrorSurface from,to;
    OSObject *events[2];
    /* The engine's (A830Mirror). */
    MirrorImport *held[2];
    uint32_t place;                                                        /* of its words, plus one; 0: none */
    uint64_t fence;
    /* The service's. */
    bool sent;                                                             /* to the GPU, as fence, unless status is an error */
    IOReturn status;
    uint64_t reference[8];                                                 /* OSAsyncReference64: whom to tell when it is done */
    MirrorJob *next;
};

/* What is asked, in j's words: nullptr, or why it is refused. */
inline const char *mirrorGeometry(MirrorJob &j)
{
    const MirrorRequest &q=j.q;
    j.fill=q.options&MirrorWriteOnly;
    j.nearest=q.options&MirrorNearest;
    if(q.options&~(MirrorNearest|MirrorWriteOnly|MirrorOther) || q.swap[0] || q.swap[1])return "options";
    for(const auto &c:q.colors)if(c.type || c.second)return "a colour conversion";
    if(j.fill && (q.red|q.green|q.blue))return "a colour that is not black";
    /* GRAS_A2D_DEST_TL/BR are 14 bits per coordinate; never narrow an unchecked coordinate. */
    const uint32_t sizes[]={q.width,q.height,q.targetWidth,q.targetHeight};
    for(uint32_t v:sizes)if(!v || v>16384)return "a surface's size";
    for(uint64_t v:q.from)if(v>uint64_t(16384)<<16)return "the source's rectangle";
    for(uint32_t v:q.to)if(v>16384)return "the destination's rectangle";
    const auto pixel=[](uint64_t v) {return int32_t((v+32768)>>16);};      /* the engine takes whole ones */
    const int32_t left=pixel(q.from[0]),top=pixel(q.from[1]);
    j.source={left,top,pixel(q.from[0]+q.from[2])-left,pixel(q.from[1]+q.from[3])-top};
    j.destination={int32_t(q.to[0]),int32_t(q.to[1]),int32_t(q.to[2]),int32_t(q.to[3])};
    if(!(q.from[0]|q.from[1]|q.from[2]|q.from[3]))j.source={0,0,int32_t(q.width),int32_t(q.height)};
    if(!(q.to[0]|q.to[1]|q.to[2]|q.to[3]))j.destination={0,0,int32_t(q.targetWidth),int32_t(q.targetHeight)};
    if(!j.fill && !j.source.in(q.width,q.height))return "the source's rectangle";
    return j.destination.in(q.targetWidth,q.targetHeight)?nullptr:"the destination's rectangle";
}

/* The surfaces were looked up, a write-only request has no source. */
inline const char *mirrorFormats(MirrorJob &j)
{
    constexpr uint32_t extended=0x77333072;                                /* 'w30r' */
    /* GopCompose.h: black and white of 'w30r' are 384 and 894 of 1023; 0x3602 is that black as a half float. */
    j.black=j.to.format==extended?0x3602:0;
    if(j.fill)return nullptr;
    if(j.from.object==j.to.object || j.from.memory==j.to.memory)return "one memory for both";
    /* The engine scales the codes and does not move them to another range. */
    return (j.from.format==extended)==(j.to.format==extended)?nullptr:"the two formats' ranges";
}

/* A8XX_TPL1_A2D_SRC_TEXTURE_INFO's and A8XX_RB_A2D_DEST_BUFFER_INFO's format. Of tiles the order is red first, whatever the surface's format
 * says (SurfacePixels.h). */
inline uint32_t mirrorFormat(const MirrorSurface &s,bool destination)
{
    if(s.pixels.compressed())return A8XX_FMT6_8_8_8_8_UNORM|A8XX_A2D_BUFFER_UBWC;
    switch(s.format) {
    case 0x42475241:return A8XX_FMT6_8_8_8_8_UNORM|A8XX_A2D_BUFFER_BGRA;
    case 0x52476841:return A8XX_FMT6_16_16_16_16_FLOAT;
    default:return (destination?A8XX_FMT6_10_10_10_2_UNORM_DEST:A8XX_FMT6_10_10_10_2_UNORM)|A8XX_A2D_BUFFER_BGRA;
    }
}
/* What Turnip's vkCmdBlitImage gives the 2D engine (tu_clear_blit.cc: r2d_setup_common, r2d_src, r2d_dst, r2d_run). The filter works on the
 * encoded values: the engine is told of no sRGB curve to undo. from, to: the GPU addresses the surfaces start at. Returns the number of
 * words. */
enum : size_t {MirrorWords=128};                                           /* room for all of it */
inline size_t mirrorWords(const MirrorJob &j,uint64_t from,uint64_t to,uint32_t *out)
{
    const SurfacePixels &in=j.from.pixels,&made=j.to.pixels;
    const uint32_t format=mirrorFormat(j.to,true);
    const bool eight=(format&0xff)==A8XX_FMT6_8_8_8_8_UNORM;               /* a colour: as they are; any other format through half floats */
    const uint32_t control=A8XX_A2D_BLT_CNTL(format,eight?A8XX_R2D_UNORM8:A8XX_R2D_FLOAT16)|(j.fill?A8XX_A2D_BLT_CNTL_SOLID:0);
    const uint32_t how=j.fill?control:control&~A8XX_A2D_BLT_CNTL_SOLID;
    size_t count=0;
    const auto packet=[&](auto header,uint32_t what,auto... words) {
        const uint32_t all[]={0,uint32_t(words)...};
        header(what,uint32_t(sizeof...(words)),&out[count]);
        for(size_t i=1;i<=sizeof...(words);++i)out[count+i]=all[i];
        count+=1+sizeof...(words);
    };
    const auto op=[&](uint32_t opcode,auto... payload) {packet(AdrenoPM4Type7,opcode,payload...);};
    const auto reg=[&](uint32_t first,auto... values) {packet(AdrenoPM4Type4,first,values...);};
    const auto flags=[&](uint32_t first,uint64_t start,const SurfacePixels &p) {
        const uint64_t at=p.compressed()?start+p.flagsOffset:0;
        reg(first,at,at>>32,p.flagsBytesPerRow>>6|uint32_t(p.flagsBytes>>9)<<11);
    };
    op(A8XX_PM4_CP_THREAD_CONTROL,A8XX_CP_THREAD_SYNC|A8XX_CP_THREAD_BR);
    op(A8XX_PM4_CP_EVENT_WRITE7,A8XX_EVENT_CCU_CLEAN_COLOR);
    op(A8XX_PM4_CP_EVENT_WRITE7,A8XX_EVENT_CCU_INVALIDATE_COLOR);
    op(A8XX_PM4_CP_WAIT_FOR_IDLE);
    reg(A8XX_RB_CCU_CACHE_CNTL,A830_RB_CCU_CACHE_CNTL_SYSMEM);
    reg(A8XX_RB_A2D_PIXEL_CNTL,0);
    reg(A8XX_TPL1_A2D_BLT_CNTL,A8XX_TPL1_A2D_BLT_CNTL_TYPE(A8XX_TEX_2D));
    reg(A8XX_SP_A2D_OUTPUT_INFO,
        A8XX_SP_A2D_OUTPUT_INFO_VALUE(A8XX_OUTPUT_IFMT_2D_FLOAT,eight?A8XX_FMT6_8_8_8_8_UNORM:A8XX_FMT6_16_16_16_16_FLOAT));
    const uint64_t source=from+in.offset,target=to+made.offset;
    reg(A8XX_RB_A2D_DEST_BUFFER_INFO,format,target,target>>32,made.bytesPerRow>>6);
    flags(A8XX_RB_A2D_DEST_FLAG_BUFFER_BASE,to,made);
    if(j.fill)reg(A8XX_RB_A2D_CLEAR_COLOR_DW0,j.black,j.black,j.black,eight?0xff:0x3c00);
    else {
        /* Past the edge the sampler clamps, as every linear filter at a picture's border relies on. */
        reg(A8XX_TPL1_A2D_SRC_TEXTURE_INFO,(j.nearest?A8XX_A2D_SRC_NEAREST:A8XX_A2D_SRC_LINEAR)|mirrorFormat(j.from,false),
            j.q.width|j.q.height<<15,source,source>>32,in.bytesPerRow<<3);
        flags(A8XX_TPL1_A2D_SRC_FLAG_BASE,from,in);
        const MirrorBox &s=j.source;
        reg(A8XX_GRAS_A2D_SRC_XMIN,s.x<<8,(s.x+s.w-1)<<8,s.y<<8,(s.y+s.h-1)<<8);
    }
    const MirrorBox &d=j.destination;
    reg(A8XX_RB_A2D_BLT_CNTL,how);
    reg(A8XX_GRAS_A2D_BLT_CNTL,how);
    reg(A8XX_GRAS_A2D_DEST_TL,A8XX_REG_XY(d.x,d.y),A8XX_REG_XY(d.x+d.w-1,d.y+d.h-1));
    op(A8XX_PM4_CP_WAIT_FOR_IDLE);
    op(A8XX_PM4_CP_BLIT,A8XX_CP_BLIT_OP_SCALE);
    op(A8XX_PM4_CP_WAIT_FOR_IDLE);
    op(A8XX_PM4_CP_EVENT_WRITE7,A8XX_EVENT_CCU_CLEAN_COLOR);
    return count;
}

/* One surface's memory in the GPU's space, kept between two frames: wiring and mapping 27 MB for each would be WindowServer's time. */
struct MirrorImport {
    OSObject *object;                                                      /* with a reference; null: free */
    IOMemoryDescriptor *memory;
    uint64_t handle,iova,used;                                             /* used: the job that had it last, by number */
    uint32_t jobs;                                                         /* in line that use it */
    bool written;
};

/* The one who copies is a client of the GPU like any program. Its jobs go to the desktop's ring, behind the compositor's. Calls are made one
 * at a time, but for finish() and close(). */
class A830Mirror final {
public:
    static constexpr uint32_t Jobs=8,Imports=2*Jobs+2;                     /* in line at a time; surfaces kept */
private:
    static constexpr uint64_t JobBytes=MirrorWords*4,Keep=32;              /* Keep: a surface no job of so many used goes */
    NativeAdrenoOwnClient *client_=nullptr;
    IOBufferMemoryDescriptor *words_=nullptr;
    uint64_t words_handle_=0,base_=0,jobs_=0;
    bool tiles_=false,busy_[Jobs]={};
    MirrorImport imports_[Imports]={};
    static_assert(Jobs*JobBytes==4096);

    IOReturn import(IOMemoryDescriptor *memory,uint64_t bytes,uint32_t surface,uint64_t iova,bool written,uint64_t *handle)
    {
        const NativeAdrenoAbiBoImport request{0,bytes,surface};
        NativeAdrenoAbiBoAllocReply made{};
        IOReturn status=native_adreno_own_import(client_,memory,&request,&made);
        if(status)return status;
        /* ArmSmmu4KRead, and ArmSmmu4KWrite for a destination. */
        const NativeAdrenoAbiBoMap map{made.handle,iova,written?3u:1u,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        status=native_adreno_own_call(client_,NativeAdrenoMethodBoMap,&map,sizeof map,&mapped,sizeof mapped);
        if(status)(void)unimport(made.handle);
        else *handle=made.handle;
        return status;
    }
    IOReturn unimport(uint64_t handle)
    {
        const NativeAdrenoAbiBoFree request{handle};
        return native_adreno_own_call(client_,NativeAdrenoMethodBoFree,&request,sizeof request,nullptr,0);
    }
    /* Whether the place is free now: a BO a finished job still holds stays for the next try. */
    bool drop(MirrorImport &one)
    {
        if(!one.object)return true;
        if(one.jobs || unimport(one.handle))return false;
        one.object->release();
        one.object=nullptr;
        return true;
    }
    IOReturn hold(const MirrorSurface &s,bool written,MirrorImport **out)
    {
        MirrorImport *room=nullptr;
        for(auto &one:imports_) {
            if(one.object==s.object && one.memory==s.memory && one.written==written) {*out=&one;return kIOReturnSuccess;}
            if(!one.jobs && (!room || (room->object && (!one.object || one.used<room->used))))room=&one;
        }
        if(!room || !drop(*room))return kIOReturnBusy;
        const uint64_t iova=base_+(1+uint64_t(room-imports_))*MirrorMemoryBytes;
        uint64_t handle=0;
        const IOReturn status=import(s.memory,s.memoryBytes,s.id,iova,written,&handle);
        if(status)return status;
        s.object->retain();
        *room={s.object,s.memory,handle,iova,jobs_,0,written};
        *out=room;
        return kIOReturnSuccess;
    }
public:
    bool ready() const {return client_;}
    /* Whether this desktop's surfaces are tiles. */
    bool tiles() const {return tiles_;}
    /* Whether send() has words for one more job. */
    bool room() const {return !client_ || !busy_[jobs_%Jobs];}
    IOReturn start(IOService *provider,task_t owner)
    {
        IOReturn status=native_adreno_own_open(provider,owner,&client_);
        if(status) {client_=nullptr;return status;}
        NativeAdrenoAbiDeviceInfo info{};
        status=native_adreno_own_call(client_,NativeAdrenoMethodGetDeviceInfo,nullptr,0,&info,sizeof info);
        if(!status) {
            tiles_=info.flags&NativeAdrenoDeviceDesktopTiles;
            base_=(info.va_start+MirrorMemoryBytes-1)/MirrorMemoryBytes*MirrorMemoryBytes;
            if(info.va_size<(Imports+2)*MirrorMemoryBytes)status=kIOReturnNoResources;
        }
        if(!status && !(words_=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut,Jobs*JobBytes,4096)))
            status=kIOReturnNoMemory;
        if(!status)status=import(words_,Jobs*JobBytes,0,base_,false,&words_handle_);
        if(status)stop();
        return status;
    }
    /* Whoever waits in finish() or submits returns. Any thread, more than once. */
    void close() {if(client_)native_adreno_own_close(client_);}
    /* After the last call of the others. */
    void stop()
    {
        if(client_) {
            native_adreno_own_close(client_);
            native_adreno_own_release(client_);
            client_=nullptr;
        }
        for(auto &one:imports_)if(one.object) {one.object->release();one.object=nullptr;}
        if(words_) {words_->release();words_=nullptr;}
    }
    /* Puts the job in line: whoever asks for the destination from now on gets the picture. done() is due whatever the answer. */
    IOReturn send(MirrorJob &j)
    {
        const uint32_t place=uint32_t(jobs_%Jobs);
        if(busy_[place])return kIOReturnNoResources;
        IOReturn status=kIOReturnSuccess;
        const auto take=[&](const MirrorSurface &s,unsigned i) {
            if(!status && !(status=hold(s,i,&j.held[i])))++j.held[i]->jobs;
        };
        if(!j.fill)take(j.from,0);
        take(j.to,1);
        if(status)return status;
        auto *const words=reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(words_->getBytesNoCopy())+place*JobBytes);
        const size_t count=mirrorWords(j,j.fill?0:j.held[0]->iova+j.from.start,j.held[1]->iova+j.to.start,words);
        status=NativeAdrenoMaintainOwnedPages(words_->getBytesNoCopy(),Jobs*JobBytes,NativeAdrenoClean);
        if(status)return status;
        /* NativeAdrenoAbiSubmitJob with its three lists: the words, what each surface is for, and the surfaces again. */
        struct {
            NativeAdrenoAbiSubmitJob job;
            NativeAdrenoAbiSubmitBuffer words;
            uint8_t lists[2*(sizeof(NativeAdrenoAbiSubmitAccess)+sizeof(uint64_t))];
        } request{};
        const uint32_t uses=j.fill?1:2;
        request.job.buffer_count=1;request.job.access_count=request.job.pin_count=uses;
        request.job.manifest_flags=NativeAdrenoManifestFlagHasManifest|NativeAdrenoManifestFlagComplete;
        request.words={words_handle_,base_+place*JobBytes,count*4|NativeAdrenoSubmitBufferBegins};
        for(uint32_t i=0;i<uses;++i) {
            const MirrorImport &one=*j.held[2-uses+i];
            const uint64_t bytes=one.written?j.to.memoryBytes:j.from.memoryBytes;
            const NativeAdrenoAbiSubmitAccess access{one.handle,0,
                uint32_t(bytes>>12)|(one.written?NativeAdrenoAccessFlagWrite:NativeAdrenoAccessFlagRead),0};
            memcpy(request.lists+i*sizeof access,&access,sizeof access);
            memcpy(request.lists+uses*sizeof access+i*sizeof one.handle,&one.handle,sizeof one.handle);
        }
        NativeAdrenoAbiSubmitReply reply{};
        status=native_adreno_own_call(client_,NativeAdrenoMethodSubmitJob,&request,NativeAdrenoAbiSubmitJobBytes(1,uses,uses),&reply,sizeof reply);
        if(status)return status;
        j.fence=reply.fence;j.place=place+1;
        busy_[place]=true;
        ++jobs_;
        for(MirrorImport *one:j.held)if(one)one->used=jobs_;
        return kIOReturnSuccess;
    }
    /* Until the GPU is done with a job that was sent: without the others' lock. */
    IOReturn finish(const MirrorJob &j) const
    {
        const NativeAdrenoAbiWaitFence wait{j.fence,UINT64_C(1000000000)};
        IOReturn status;
        do status=native_adreno_own_call(client_,NativeAdrenoMethodWaitFence,&wait,sizeof wait,nullptr,0);
        while(status==kIOReturnTimeout);                                   /* a hang is the recovery's to end */
        return status==NativeAdrenoAbiFenceDiscarded?kIOReturnIOError:status;
    }
    /* After finish(), or after a send() that was refused. */
    void done(MirrorJob &j)
    {
        for(MirrorImport *&one:j.held)if(one) {--one->jobs;one=nullptr;}
        if(j.place)busy_[j.place-1]=false;
        j.place=0;
        for(auto &one:imports_)if(one.object && !one.jobs && jobs_-one.used>=Keep)(void)drop(one);
    }
    /* Nothing is mirrored any more: the surfaces' memory goes. False while some of it has to stay. */
    bool rest()
    {
        bool all=true;
        for(auto &one:imports_)all&=drop(one);
        return all;
    }
};

/* The rest of an accepted request. The events' next values are due whatever became of the picture: others wait for them. */
template<class Wait,class Send,class Finish,class Signal> IOReturn mirrorRun(MirrorJob &j,Wait wait,Send send,Finish finish,Signal signal)
{
    if(!j.sent) {
        for(int i=0;i<2;++i)if(j.events[i])wait(j.events[i],j.q.events[i].wait);
        send(j);
    }
    const IOReturn status=j.status?j.status:finish(j);
    for(int i=0;i<2;++i)if(j.events[i])signal(j.events[i],j.q.events[i].signal);
    return status;
}

inline void mirrorDone(MirrorJob *j)
{
    OSObject *const held[]={j->from.object,j->to.object,j->events[0],j->events[1]};
    for(OSObject *o:held)if(o)o->release();
    delete j;
}
#endif
