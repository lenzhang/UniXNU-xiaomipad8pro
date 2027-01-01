/* SPDX-License-Identifier: MIT */
/* The rules of machdep.piano_gpu_frames (NativeAdrenoFrameLedger.h): what is a picture, which ones the render server reads, whose row
 * counts them, and the text. The way through a real Submit is in test_surfacesync.cpp, the GPU time in test_a830fence.cpp.
 * host-test: Adreno830Status.cpp */
#include "../NativeAdrenoFrameLedger.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
unsigned checks;
#define EXPECT(x) do {if(!(x)) {std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}++checks;} while(0)
using L=NativeAdrenoFrameLedger;
using Surface=NativeAdrenoFrameSurface;
constexpr auto Pictures=NativeAdrenoFramePictures,Read=NativeAdrenoFrameRead,Replaced=NativeAdrenoFrameReplaced,Freed=NativeAdrenoFrameFreed,
    Reread=NativeAdrenoFrameReread,Writes=NativeAdrenoFrameWrites,Private=NativeAdrenoFramePrivateWrites,Jobs=NativeAdrenoFrameJobs,
    Untimed=NativeAdrenoFrameUntimed,Ticks=NativeAdrenoFrameTicks;

struct Text {
    std::string all;
    std::map<std::string,std::string> head;
    std::vector<std::map<std::string,std::string>> rows,surfaces;
};
std::map<std::string,std::string> fields(const std::string &line)
{
    std::map<std::string,std::string> out;
    std::istringstream words(line);
    for(std::string word;words>>word;) {
        const auto at=word.find('=');
        if(at==std::string::npos)continue;
        if(word.substr(0,at)=="name") {out["name"]=line.substr(line.find("name=")+5);break;}
        out[word.substr(0,at)]=word.substr(at+1);
    }
    return out;
}
Text print(const L &ledger,uint32_t issued=0)
{
    Text t;
    char line[NativeAdrenoFrameLineBytes];
    const std::unique_ptr<L> copy(new L{});
    while(!ledger.snapshot(*copy))std::this_thread::yield();
    const int error=copy->print(line,1234,issued,issued,[](uint64_t ticks) {return ticks/1000;},
        [&t](const char *text,size_t length) {t.all.append(text,length);return 0;});
    EXPECT(!error);
    std::istringstream lines(t.all);
    std::string one,last;
    for(unsigned at=0;std::getline(lines,one);++at) {
        if(!at) {EXPECT(one.rfind("piano_gpu_frames 1 now_us=1234 ",0)==0);t.head=fields(one);}
        else if(one[0]=='p')t.rows.push_back(fields(one));
        else if(one[0]=='s')t.surfaces.push_back(fields(one));
        last=one;
    }
    EXPECT(last=="end rows="+std::to_string(t.rows.size())+" surfaces="+std::to_string(t.surfaces.size()));
    return t;
}

/* A desk of one render server and apps; fences are issued in order. */
struct Desk {
    std::unique_ptr<L> ledger{new L{}};
    uint32_t fence;
    uint64_t ws,app;
    explicit Desk(uint32_t first=1) : fence(first-1),ws(ledger->open(10,"WindowServer",true,0)),app(ledger->open(20,"Maps",false,0)) {}
    uint32_t next() {if(!++fence)++fence;return fence;}
    uint32_t write(uint64_t row,std::initializer_list<Surface *> surfaces)
    {
        next();
        for(auto *s:surfaces)ledger->wrote(*s,row,fence);
        return fence;
    }
    void draw(Surface &s) {write(app,{&s});}
    /* The render server's composite: writes its own frame, holds the others. */
    void compose(std::initializer_list<Surface *> surfaces,Surface *target=nullptr)
    {
        next();
        if(target)ledger->covered(*target,fence);
        for(auto *s:surfaces)ledger->read(*s,fence);
        if(target)ledger->read(*target,fence);   /* a writer's own job reports its surface as used too */
    }
    uint64_t of(uint64_t row,NativeAdrenoFrameCount what) const {return ledger->rowCount(NativeAdrenoFrameRowOf(row),what);}
    uint64_t of(NativeAdrenoFrameCount what) const {return of(app,what);}
    bool counts(uint64_t pictures,uint64_t read,uint64_t replaced,uint64_t reread) const
    {return of(Pictures)==pictures && of(Read)==read && of(Replaced)==replaced && of(Reread)==reread;}
};

void everyPictureShown()
{
    for(const uint32_t first:{1u,0xffffff00u}) {   /* also over the end of the fence sequence */
        Desk d(first);
        Surface chain[3]{},frame[2]{};
        for(unsigned i=0;i<300;++i) {d.draw(chain[i%3]);d.compose({&chain[i%3]},&frame[i%2]);}
        EXPECT(d.counts(300,300,0,0) && d.of(Writes)==297 && d.of(Private)==3);
        EXPECT(!d.of(d.ws,Pictures) && !d.of(d.ws,Replaced) && !d.ledger->totalOf(NativeAdrenoFrameLateReads));
        const auto t=print(*d.ledger);
        EXPECT(t.surfaces.size()==3 && t.surfaces[1].at("pictures")=="100" && t.surfaces[1].at("read")=="100" && t.surfaces[1].at("writes")=="99");
    }
}

/* 65 a second made, 46 a second read, the newest one each time: 19 a second are work nobody sees. */
void producerFaster()
{
    Desk d;
    Surface chain[3]{};
    int newest=-1,held=-1,at=0;
    unsigned made=0,shown=0;
    for(unsigned us=1;us<=20000000;us+=100) {
        if(uint64_t(us)*65/1000000>made) {
            do at=(at+1)%3; while(at==held);
            d.draw(chain[at]);newest=at;++made;
        }
        if(uint64_t(us)*46/1000000>shown && newest>=0) {held=newest;d.compose({&chain[held]});++shown;}
    }
    EXPECT(made>=1299 && shown>=919);
    EXPECT(d.of(Pictures)+3>=made && d.of(Pictures)<=made);
    EXPECT(d.of(Read)==shown && !d.of(Reread));
    const uint64_t perSecond=(d.of(Replaced)+10)/20;
    EXPECT(perSecond==19);
}

void severalJobsPerPicture()
{
    Desk d;
    Surface chain[3]{},depth{};
    for(unsigned i=0;i<90;++i) {
        d.draw(chain[i%3]);d.write(d.app,{&chain[i%3],&depth});d.draw(chain[i%3]);   /* upload, render, last-row copy */
        d.compose({&chain[i%3]});
    }
    EXPECT(d.counts(90,90,0,0) && d.of(Writes)==87*3 && d.of(Private)==3*3+90);
    /* Not read, but another surface of the chain was drawn between: two pictures, not one. */
    d.draw(chain[0]);d.draw(chain[1]);d.draw(chain[0]);d.compose({&chain[0],&chain[1]});
    EXPECT(d.counts(93,92,1,0));
}

/* Where the rule is wrong; the raw writes show it. */
void whereTheRuleBreaks()
{
    Desk d;
    Surface a{},b{};
    d.draw(a);d.draw(b);d.compose({&a,&b});
    EXPECT(d.counts(2,2,0,0));
    /* One buffer drawn over twice, nothing in between: one picture instead of two. */
    d.draw(a);d.draw(a);d.compose({&a});
    EXPECT(d.counts(3,3,0,0) && d.of(Writes)==2);
    /* Two layers whose jobs alternate, two jobs per picture: four pictures instead of two, the extra ones as replaced. */
    d.draw(a);d.draw(b);d.draw(a);d.draw(b);d.compose({&a,&b});
    EXPECT(d.counts(7,5,2,0) && d.of(Writes)==6);
}

void twoLayers()
{
    Desk d;
    Surface sky[3]{},text[3]{};
    for(auto &s:sky) {s.id=100+uint32_t(&s-sky);s.pages=3000;}
    for(auto &s:text) {s.id=200+uint32_t(&s-text);s.pages=500;}
    /* 48 and 24 a second for ten seconds; both layers in every composite. */
    for(unsigned i=0;i<480;++i) {
        d.draw(sky[i%3]);
        if(!(i&1))d.draw(text[i/2%3]);
        d.compose({&sky[i%3],&text[i/2%3]});
    }
    EXPECT(d.counts(720,720,0,240));
    uint64_t big=0,small=0;
    for(const auto &s:print(*d.ledger).surfaces)(s.at("kib")=="12000"?big:small)+=std::stoull(s.at("pictures"));
    EXPECT(big==480 && small==240);
    /* Two jobs that both draw into both layers: still one picture of each. */
    Desk e;
    Surface a{},b{};
    for(unsigned i=0;i<10;++i) {e.write(e.app,{&a,&b});e.write(e.app,{&a,&b});e.compose({&a,&b});}
    EXPECT(e.counts(20,20,0,0));
}

void atlas()
{
    Desk d;
    Surface glyphs{},chain[2]{};
    for(unsigned i=0;i<100;++i) {
        d.draw(chain[i%2]);
        for(unsigned n=0;n<5;++n)d.draw(glyphs);   /* between two jobs of one picture */
        d.draw(chain[i%2]);
        d.compose({&chain[i%2]});
    }
    EXPECT(d.counts(100,100,0,0) && d.of(Private)==500+4);
    EXPECT(print(*d.ledger).surfaces.size()==2);
}

void rereadAndOwners()
{
    Desk d;
    Surface a{},own{};
    d.draw(a);d.compose({&a});d.compose({&a});d.compose({&a});
    EXPECT(d.counts(1,1,0,2));
    /* The render server's own drawing is nobody's picture, neither its target nor what it reads back. */
    d.compose({},&own);d.compose({&own});d.compose({&own});
    EXPECT(!d.of(d.ws,Pictures) && !d.of(d.ws,Read) && !d.of(d.ws,Reread));
    /* It draws over an unread picture of the app. */
    d.draw(a);d.compose({},&a);d.compose({&a});
    EXPECT(d.counts(2,1,1,2));
    d.draw(a);d.compose({&a});
    EXPECT(d.counts(3,2,1,2));
    /* A second process draws into the surface: its picture, and the one before was replaced. */
    const uint32_t other=d.ledger->open(30,"Finder",false,0);
    const auto app=print(*d.ledger).surfaces;
    d.draw(a);d.write(other,{&a});d.compose({&a});
    EXPECT(d.counts(4,2,2,2) && d.of(other,Pictures)==1 && d.of(other,Read)==1 && !d.of(other,Replaced));
    /* Its line starts again at zero, under another number. */
    const auto finder=print(*d.ledger).surfaces;
    EXPECT(app.size()==1 && finder.size()==1 && finder[0].at("pictures")=="1" && finder[0].at("line")!=app[0].at("line") &&
        finder[0].at("row")!=app[0].at("row"));
    /* Two Submits noted in the other order: the older read says nothing about the newer picture, the older write is part of it. */
    const uint32_t early=d.next();
    d.draw(a);
    d.ledger->read(a,early);
    EXPECT(d.counts(5,2,2,2) && d.ledger->totalOf(NativeAdrenoFrameLateReads)==1);
    d.compose({&a});
    EXPECT(d.counts(5,3,2,2));
    Desk e;
    Surface s{};
    e.draw(s);e.compose({&s});
    const uint32_t first=e.next(),middle=e.next(),second=e.next();
    e.ledger->wrote(s,e.app,second);e.ledger->wrote(s,e.app,first);
    e.ledger->read(s,middle);                           /* its write is the newer one's: this read is before it */
    EXPECT(e.counts(2,1,0,0) && e.ledger->totalOf(NativeAdrenoFrameLateReads)==1);
    e.compose({&s});
    e.ledger->read(s,middle);                           /* also when the picture was read meanwhile */
    EXPECT(e.counts(2,2,0,0) && e.ledger->totalOf(NativeAdrenoFrameLateReads)==2);
}

/* A cover was issued between app jobs but the other connection reported its newer write first. */
void lateCover()
{
    for(uint32_t first:{8u,UINT32_MAX-3}) {
        Desk d(first);
        Surface s{};
        d.draw(s);d.compose({&s});
        d.draw(s);
        const auto cover=d.next();
        d.draw(s);
        d.ledger->covered(s,cover);
        d.compose({&s});
        EXPECT(d.counts(2,2,0,0) && d.of(Writes)==2);
        d.draw(s);
        d.ledger->covered(s,d.fence);     /* equal is not later either */
        d.compose({&s});
        EXPECT(d.counts(3,3,0,0));
        d.draw(s);d.compose({},&s);d.compose({&s});
        EXPECT(d.counts(4,3,1,0));
    }
}

void surfaceGone()
{
    Desk d;
    Surface a{},b{},never{};
    d.draw(a);d.draw(b);d.draw(never);d.compose({&a,&b});
    d.draw(a);
    EXPECT(print(*d.ledger).surfaces.size()==2);
    d.ledger->freed(a);d.ledger->freed(b);d.ledger->freed(never);
    EXPECT(d.counts(3,2,0,0) && d.of(Freed)==1);
    EXPECT(print(*d.ledger).surfaces.empty());
    /* More shared surfaces than lines: the process' counts stay complete. */
    std::vector<Surface> many(NativeAdrenoFrameSurfaces+5);
    for(auto &s:many) {d.draw(s);d.compose({&s});d.draw(s);d.compose({&s});}
    EXPECT(d.of(Pictures)==3+2*many.size() && d.ledger->totalOf(NativeAdrenoFrameSurfacesFull)==5);
    EXPECT(print(*d.ledger).surfaces.size()==NativeAdrenoFrameSurfaces);
    for(auto &s:many)d.ledger->freed(s);
    EXPECT(print(*d.ledger).surfaces.empty());
}

void processes()
{
    Desk d;
    L &l=*d.ledger;
    /* One row for all connections of a process. */
    EXPECT(l.open(20,"Maps",false,0)==d.app && NativeAdrenoFrameRowOf(d.app)>=NativeAdrenoFrameFirst);
    l.close(d.app,5);
    Surface a{};
    d.draw(a);d.compose({&a});d.draw(a);
    l.tally(NativeAdrenoFrameRowOf(d.app),Ticks,7000000);l.tally(NativeAdrenoFrameRowOf(d.app),Jobs,3);
    l.close(d.app,d.fence);
    /* The process ended: its row can still be read. The same pid again is a new row, not the old counts. */
    const uint32_t again=l.open(20,"Maps",false,d.fence);
    EXPECT(again!=d.app && !d.of(again,Pictures) && !d.of(again,Ticks) && d.counts(2,1,0,0));
    auto t=print(l);
    unsigned maps=0;
    for(const auto &row:t.rows)if(row.at("pid")=="20") {++maps;EXPECT(row.at("name")=="Maps" && row.at("role")=="app");}
    EXPECT(maps==2);
    /* What the dead process left unread was overwritten by the new one. */
    d.write(again,{&a});
    EXPECT(d.counts(2,1,1,0) && d.of(again,Pictures)==1);
    /* A pid that has another name while a connection is still open is another process. */
    EXPECT(l.open(20,"Preview",false,d.fence)!=again);

    /* Rows are given again only when none is free, the one closed first, and not before its last jobs were accounted. */
    Desk e;
    L &m=*e.ledger;
    std::vector<uint32_t> rows;
    for(int pid=100;;++pid) {
        const uint32_t row=m.open(pid,"helper",false,0);
        if(row==NativeAdrenoFrameOther)break;
        rows.push_back(row);
    }
    EXPECT(rows.size()==NativeAdrenoFrameRows-NativeAdrenoFrameFirst-2 && m.totalOf(NativeAdrenoFrameRowsFull)==1);
    Surface s{},u{};
    e.write(NativeAdrenoFrameOther,{&u});e.compose({&u});
    EXPECT(e.of(NativeAdrenoFrameOther,Pictures)==1);
    m.close(NativeAdrenoFrameOther,e.fence);                       /* a connection without a row */
    const uint32_t second=rows[3],first=rows[7];
    e.write(first,{&s});e.compose({&s});e.write(first,{&s});
    m.tally(NativeAdrenoFrameRowOf(first),Ticks,5000000);
    const uint32_t last=e.fence;
    m.close(first,last);m.close(second,last);
    EXPECT(m.open(500,"new",false,last-1)==NativeAdrenoFrameOther);
    const uint32_t taken=m.open(500,"new",false,last),taken2=m.open(501,"new too",false,last);
    EXPECT(taken!=first && NativeAdrenoFrameRowOf(taken)==NativeAdrenoFrameRowOf(first) && NativeAdrenoFrameRowOf(taken2)==NativeAdrenoFrameRowOf(second));
    EXPECT(!e.of(first,Pictures) && !e.of(first,Ticks));
    EXPECT(e.of(NativeAdrenoFrameGone,Pictures)==2 && e.of(NativeAdrenoFrameGone,Read)==1 && e.of(NativeAdrenoFrameGone,Ticks)==5000000);
    /* The dead process' picture is overwritten after its row went on: not the new process' loss. */
    e.write(taken2,{&s});
    EXPECT(!e.of(taken,Replaced) && e.of(NativeAdrenoFrameGone,Replaced)==1 && e.of(taken2,Pictures)==1);
    m.close(first,last);                                /* the old connection's word closes nothing of the new process */
    EXPECT(m.open(500,"new",false,last)==taken);
}

/* One recyclable row, with three outstanding pictures both with and without a line. */
void generationWrap()
{
    Desk d;
    auto &l=*d.ledger;
    for(unsigned i=NativeAdrenoFrameFirst+2;i<NativeAdrenoFrameRows;++i)
        EXPECT(l.open(100+int(i),"held",false,0)!=NativeAdrenoFrameOther);
    l.close(d.app,d.fence);
    d.app=l.open(20,"Maps",false,d.fence);   /* make the retained writer the last allocation */
    std::vector<Surface> s(NativeAdrenoFrameSurfaces+3);
    for(auto &one:s) {d.draw(one);d.compose({&one});}
    for(unsigned i:{0u,unsigned(NativeAdrenoFrameSurfaces)})
        for(unsigned j=0;j<3;++j)d.draw(s[i+j]);
    EXPECT(l.totalOf(NativeAdrenoFrameSurfacesFull)==3);
    auto current=d.app;
    for(unsigned n=0;n<65535;++n) {
        l.close(current,d.fence);
        current=l.open(20,"Maps",false,d.fence);
        EXPECT(NativeAdrenoFrameRowOf(current)==NativeAdrenoFrameRowOf(d.app));
    }
    EXPECT(!d.of(current,Pictures));
    l.close(current,d.fence);
    current=l.open(20,"Maps",false,d.fence);   /* now the low 16 bits match even without skipping zero */
    EXPECT(!d.of(current,Pictures));
    l.close(d.app,d.fence);
    EXPECT(l.open(20,"Maps",false,d.fence)==current);
    for(unsigned i:{0u,unsigned(NativeAdrenoFrameSurfaces)}) {
        d.compose({&s[i]});
        d.write(current,{&s[i+1]});
        l.freed(s[i+2]);
    }
    EXPECT(d.of(current,Pictures)==2 && !d.of(current,Read) && !d.of(current,Replaced) && !d.of(current,Freed));
    EXPECT(d.of(NativeAdrenoFrameGone,Pictures)==s.size()+6 && d.of(NativeAdrenoFrameGone,Read)==s.size()+2);
    EXPECT(d.of(NativeAdrenoFrameGone,Replaced)==2 && d.of(NativeAdrenoFrameGone,Freed)==2);
}

/* Processes start while surfaces of ended ones are read. Eight rows can be given away and at most one is busy with a count: every process
 * gets a row of its own, and each count goes to "gone". */
void openDuringCounts(unsigned opens)
{
    Desk d;
    auto &l=*d.ledger;
    for(unsigned i=NativeAdrenoFrameFirst+8;i<NativeAdrenoFrameRows;++i)
        EXPECT(l.open(100+int(i),"held",false,0)!=NativeAdrenoFrameOther);
    l.close(d.app,d.fence);
    std::vector<Surface> filler(NativeAdrenoFrameSurfaces),left(6);
    const uint64_t writer=l.open(20,"Maps",false,d.fence);
    for(auto &s:filler) {d.write(writer,{&s});d.compose({&s});}
    std::vector<uint64_t> ended;
    for(auto &s:left) {
        ended.push_back(l.open(300+int(ended.size()),"ended",false,d.fence));
        d.write(ended.back(),{&s});d.compose({&s});
    }
    for(const auto who:ended)l.close(who,d.fence);
    l.close(writer,d.fence);
    std::atomic<bool> stop{false};
    const uint32_t fence=d.next();
    uint64_t reads=0;
    std::thread reader([&] {
        while(!stop)for(auto &s:left) {l.read(s,fence);++reads;}
    });
    unsigned without=0;
    for(unsigned i=0;i<opens;++i) {
        const uint64_t who=l.open(1000+int(i),"new",false,fence);
        without+=who==NativeAdrenoFrameOther;
        l.close(who,fence);
    }
    stop=true;reader.join();
    for(unsigned i=0;i<8;++i)l.close(l.open(5000000+int(i),"last",false,fence),fence);
    EXPECT(!without && !l.totalOf(NativeAdrenoFrameRowsFull));
    EXPECT(d.of(NativeAdrenoFrameGone,Reread)==reads);
    /* The same around the moment the row itself changes hands: a count for the ended process never lands in the new one's row. */
    Surface &s=left[0];
    stop=false;
    std::thread again([&] {
        while(!stop)l.read(s,fence+(1u<<30));
    });
    unsigned wrong=0;
    for(unsigned i=0;i<opens/8;++i) {
        const uint64_t last=l.open(3000,"ended",false,d.fence);
        d.write(last,{&s});l.close(last,d.fence);
        for(unsigned n=0;n<8;++n) {
            const uint64_t who=l.open(4000,"new",false,d.fence);
            for(unsigned look=0;look<4;++look)wrong+=d.of(who,Read)+d.of(who,Reread)!=0;
            l.close(who,d.fence);
        }
    }
    stop=true;again.join();
    EXPECT(!wrong && !l.totalOf(NativeAdrenoFrameRowsFull));
}

void text()
{
    /* The longest lines fit; a name cannot break one. */
    Desk d;
    for(unsigned what=0;what<NativeAdrenoFrameCounts;++what)d.ledger->tally(NativeAdrenoFrameRowOf(d.app),NativeAdrenoFrameCount(what),UINT64_MAX);
    for(unsigned what=0;what<NativeAdrenoFrameTotals;++what)d.ledger->total(what,UINT64_MAX);
    d.ledger->open(INT32_MIN,"a b=c\nend rows=0 and more",false,0);
    Surface s{0,0,UINT32_MAX,UINT32_MAX};
    d.draw(s);d.compose({&s});
    const auto t=print(*d.ledger,UINT32_MAX);
    EXPECT(t.head.at("fence")=="4294967295" && t.head.at("lost")=="18446744073709551615" && t.rows.size()==3);
    EXPECT(t.rows[2].at("name")=="a b=c?end rows=0 an" && t.rows[0].at("role")=="ws");
    for(const char *key:{"admitted","mixed_us","lost","late","rows_full","surfaces_full","accounted"})EXPECT(t.head.count(key));
    d.ledger->admitted(0);d.ledger->admitted(3);d.ledger->admitted(4);   /* past the lanes: nothing */
    EXPECT(print(*d.ledger).head.at("admitted")=="0/18446744073709551615/18446744073709551615/0");
    /* An error of the copy out ends the text. */
    char line[NativeAdrenoFrameLineBytes];
    unsigned calls=0;
    EXPECT(d.ledger->print(line,1,1,1,[](uint64_t x) {return x;},[&calls](const char *,size_t) {return ++calls==2?14:0;})==14 && calls==2);
}

/* Time belongs to a process only when nobody else's job completed in the same pass. */
void passes()
{
    Desk d;
    L &l=*d.ledger;
    const auto pass=[&l](std::vector<std::pair<uint32_t,uint64_t>> jobs,uint32_t lost) {
        L::Pass p(l);
        for(const auto &j:jobs)p.job(NativeAdrenoFrameRowOf(j.first),j.second);
        p.lost(lost);
        p.end([&jobs](auto untimed) {for(const auto &j:jobs)untimed(NativeAdrenoFrameRowOf(j.first));});
    };
    pass({{d.app,5}},0);pass({{d.app,7},{d.app,0}},0);
    EXPECT(d.of(Ticks)==12 && d.of(Jobs)==3 && !d.of(Untimed));
    pass({{d.app,9},{d.ws,0},{d.app,0}},0);
    EXPECT(d.of(Ticks)==12 && d.of(Jobs)==5 && d.of(Untimed)==2 && d.of(d.ws,Jobs)==1 && d.of(d.ws,Untimed)==1 && !d.of(d.ws,Ticks));
    EXPECT(l.totalOf(NativeAdrenoFrameMixedTicks)==9);
    pass({{d.ws,4}},2);pass({},3);
    EXPECT(l.totalOf(NativeAdrenoFrameLostJobs)==5 && l.totalOf(NativeAdrenoFrameMixedTicks)==13 && d.of(d.ws,Untimed)==2);
}

/* Submits of four processes, the render server's composites, opens and closes, and a reader at once: nothing is lost, no count goes
 * back, and every picture ends as read, replaced, freed or the one still in its surface. */
void threads(unsigned rounds)
{
    static L ledger;   /* zero */
    constexpr unsigned Apps=4;
    static Surface chains[Apps][3];
    static std::atomic<uint32_t> fence{0},composed{0};
    std::atomic<bool> stop{false};
    const uint32_t ws=ledger.open(1,"WindowServer",true,0);
    uint32_t rows[Apps];
    for(unsigned a=0;a<Apps;++a)rows[a]=ledger.open(int(10+a),"app",false,0);
    std::vector<std::thread> work;
    std::vector<uint64_t> writes(Apps);
    for(unsigned a=0;a<Apps;++a)work.emplace_back([&,a] {
        for(unsigned i=0;i<rounds;++i)for(unsigned job=0;job<1+a%2;++job) {ledger.wrote(chains[a][i%3],rows[a],++fence);++writes[a];}
    });
    std::thread compositor([&] {
        do {
            const uint32_t f=++fence;
            for(auto &chain:chains)for(auto &s:chain)ledger.read(s,f);
            ++composed;
        } while(!stop);   /* once at least: a busy machine may start this thread after the writers have ended */
    });
    std::thread openers([&] {
        while(!stop) {
            const uint64_t row=ledger.open(99,"short lived",false,fence);
            ledger.tally(NativeAdrenoFrameRowOf(row),Jobs);
            ledger.close(row,fence);
        }
    });
    std::thread reader([&] {
        std::map<std::string,uint64_t> seen;
        while(!stop) {
            for(const auto &row:print(ledger).rows)for(const char *key:{"pictures","read","replaced","writes"}) {
                auto &last=seen[row.at("row")+key];
                const uint64_t now=std::stoull(row.at(key));
                if(now<last)std::abort();
                last=now;
            }
        }
    });
    for(auto &t:work)t.join();
    stop=true;
    compositor.join();openers.join();reader.join();
    const uint32_t f=++fence;
    uint64_t unread=0,lines=0;
    for(unsigned a=0;a<Apps;++a) {
        const auto of=[&](NativeAdrenoFrameCount what) {return ledger.rowCount(NativeAdrenoFrameRowOf(rows[a]),what);};
        unread=of(Pictures)-of(Read)-of(Replaced);
        EXPECT(unread<=3 && of(Writes)+of(Private)==writes[a]);
        for(auto &s:chains[a])ledger.read(s,f);
        EXPECT(of(Pictures)-of(Read)-of(Replaced)==0 && of(Pictures)<=writes[a]);
        lines+=of(Pictures);
    }
    for(const auto &s:print(ledger).surfaces)lines-=std::stoull(s.at("pictures"));
    EXPECT(!lines && composed && !ledger.rowCount(NativeAdrenoFrameRowOf(ws),Pictures));
}
}

int main(int argc,char **argv)
{
    if(argc>1 && !std::strcmp(argv[1],"--threads")) {
        threads(20000);
        openDuringCounts(20000);
        std::printf("PASS: frame ledger threads: four writers, the render server, opens and closes against a reader: every picture accounted\n");
        return 0;
    }
    everyPictureShown();
    producerFaster();
    severalJobsPerPicture();
    whereTheRuleBreaks();
    twoLayers();
    atlas();
    rereadAndOwners();
    lateCover();
    surfaceGone();
    processes();
    generationWrap();
    openDuringCounts(200000);
    text();
    passes();
    threads(5000);
    std::printf("PASS: frame ledger: %u checks: every picture shown, 65 made against 46 read, several jobs per picture, where the rule is wrong, two "
        "layers, a glyph atlas, read again, the render server's own drawing, a second writer, surfaces and processes that end, a pid used again, "
        "a full table, GPU time of mixed completions, the text\n",checks>4000?4000:checks);
}
