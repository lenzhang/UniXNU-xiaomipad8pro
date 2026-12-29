/* SPDX-License-Identifier: MIT */
#include "ArmSmmu4KLive.h"
#define PAGE UINT64_C(4096)
#define PA_MASK UINT64_C(0x0000fffffffff000)

static int output_width(unsigned bits)
{return bits==32 || bits==36 || bits==40 || bits==42 || bits==44 || bits==48;}
static ArmSmmu4KStatus layout(const ArmSmmu4KLiveArena *a,ArmSmmu4KResult *out)
{
    if(!a || !a->mapping || ((uintptr_t)a->mapping&4095) || a->upper_region>1 ||
        a->config.input_bits<32 || a->config.input_bits>48 ||
        !output_width(a->config.output_bits) || !a->config.leaf_budget ||
        !a->capacity_pages || a->capacity_pages>SIZE_MAX/4096 ||
        a->capacity_pages*4096>UINTPTR_MAX-(uintptr_t)a->mapping)return ArmSmmu4KArgument;
    uint64_t limit=UINT64_C(1)<<a->config.input_bits;
    uint64_t physical_limit=UINT64_C(1)<<a->config.output_bits;
    if(!a->bytes || ((a->iova|a->bytes|a->config.table_physical)&4095) ||
        (a->upper_region ? a->iova<UINT64_MAX-limit+1 : a->iova>=limit) ||
        a->bytes>limit-(a->iova&(limit-1)) ||
        a->config.table_physical>=physical_limit ||
        a->capacity_pages*PAGE>physical_limit-a->config.table_physical)return ArmSmmu4KBadRange;
    if(a->bytes/PAGE>a->config.leaf_budget)return ArmSmmu4KBudget;
    unsigned start=4-(a->config.input_bits-12+8)/9;
    uint64_t low=a->iova&(limit-1),high=low+a->bytes-1;
    size_t pages=1;
    for(unsigned level=start;level<3;++level) {
        unsigned shift=39-9*level;
        uint64_t extra=(high>>shift)-(low>>shift)+1;
        if(extra>SIZE_MAX-pages)return ArmSmmu4KCapacity;
        pages+=(size_t)extra;
    }
    if(pages>a->capacity_pages)return ArmSmmu4KCapacity;
    *out=(ArmSmmu4KResult){a->config.table_physical,0xff44,pages,0,start,a->upper_region};
    return ArmSmmu4KSuccess;
}
static uint64_t range_attrs(const ArmSmmu4KRange *r)
{
    uint64_t attrs=(1u<<11)|(1u<<10)|((uint64_t)r->shareability<<8);
    if(!(r->permissions&ArmSmmu4KExecute))attrs|=UINT64_C(3)<<53;
    if(!(r->permissions&ArmSmmu4KPrivileged))attrs|=1u<<6;
    if(!(r->permissions&ArmSmmu4KWrite))attrs|=1u<<7;
    if(r->writeback)attrs|=1u<<2;
    return attrs;
}
static uint64_t descriptor(const ArmSmmu4KRange *r,uint64_t iova)
{
    uint64_t attrs=range_attrs(r)|3u;
    /* The same hint ArmSmmu4KBuild writes: every leaf of an aligned, physically contiguous 64 KiB block inside the range
     * carries it, so the walk's verify and the expected descriptor agree (both call this). */
    if(ArmSmmu4KHintLeaf(r->iova,r->physical,r->bytes,iova))attrs|=ArmSmmu4KContiguous;
    return (r->physical+(iova-r->iova))|attrs;
}
/* A whole aligned 2 MiB block of one range whose physical start is 2 MiB aligned: emits a level-2 block descriptor. */
static int range_block_at(const ArmSmmu4KRange *r,uint64_t va)
{
    return r && !(va&(ArmSmmu4KBlockBytes-1)) && va>=r->iova && va-r->iova<=r->bytes &&
        r->bytes-(va-r->iova)>=ArmSmmu4KBlockBytes &&
        !((r->physical+(va-r->iova))&(ArmSmmu4KBlockBytes-1));
}
static uint64_t block_descriptor(const ArmSmmu4KRange *r,uint64_t va)
{
    return ((r->physical+(va-r->iova))&ArmSmmu4KBlockPA)|(range_attrs(r)&~UINT64_C(3))|1u;
}
static uint64_t leaf_attrs(uint64_t entry) {return entry&~(UINT64_C(0x0000fffffffff000)|ArmSmmu4KContiguous|3u);}
static int block_ok(const ArmSmmu4KLiveArena *a,uint64_t entry)
{
    if((entry&3u)!=1u || (entry&ArmSmmu4KBlockLow) || (entry&ArmSmmu4KContiguous))return 0;
    if(entry&~(ArmSmmu4KBlockPA|UINT64_C(0xFFC)|(UINT64_C(3)<<53)|1u))return 0;
    const uint64_t physical=entry&ArmSmmu4KBlockPA,limit=UINT64_C(1)<<a->config.output_bits;
    return physical<=limit-ArmSmmu4KBlockBytes && !(physical&(ArmSmmu4KBlockBytes-1));
}
static const ArmSmmu4KRange *find(const ArmSmmu4KRange *ranges,size_t count,uint64_t iova)
{
    size_t low=0,high=count;
    while(low<high) {
        size_t mid=low+(high-low)/2;
        const ArmSmmu4KRange *r=&ranges[mid];
        if(iova<r->iova)high=mid;
        else if(iova-r->iova>=r->bytes)low=mid+1;
        else return r;
    }
    return 0;
}
/* The walk visits addresses in ascending order, so one cursor per range list replaces a binary search for every leaf: lower_bound once per
 * leaf page, then forward. A range is behind the address when the address lies past its end (written as a difference: native addresses
 * may end at 2^64). */
static size_t first_not_behind(const ArmSmmu4KRange *ranges,size_t count,uint64_t va)
{
    size_t low=0,high=count;
    while(low<high) {
        size_t mid=low+(high-low)/2;
        if(va>=ranges[mid].iova && va-ranges[mid].iova>=ranges[mid].bytes)low=mid+1;
        else high=mid;
    }
    return low;
}
static const ArmSmmu4KRange *scan(const ArmSmmu4KRange *ranges,size_t count,size_t *cursor,uint64_t va)
{
    while(*cursor<count && va>=ranges[*cursor].iova && va-ranges[*cursor].iova>=ranges[*cursor].bytes)++*cursor;
    if(*cursor<count && va>=ranges[*cursor].iova && va-ranges[*cursor].iova<ranges[*cursor].bytes)return &ranges[*cursor];
    return 0;
}
static uint64_t expected(const ArmSmmu4KRange *ranges,size_t count,uint64_t iova)
{
    const ArmSmmu4KRange *r=find(ranges,count,iova);
    return r?descriptor(r,iova):0;
}
static int overlaps_changes(const ArmSmmu4KRange *ranges,size_t count,uint64_t lo,uint64_t hi)
{
    size_t low=0,high=count;
    while(low<high) {
        size_t mid=low+(high-low)/2;
        const ArmSmmu4KRange *r=&ranges[mid];
        if(r->iova+r->bytes<=lo)low=mid+1;else high=mid;
    }
    return low<count && ranges[low].iova<hi;
}
/* The leaf descriptor expected after the change: the source range (a mapped change, or the range for an unchanged page),
 * with the contiguous hint only while its 64 KiB block is whole inside that source and no unmap/map change touches the block
 * (a partial teardown clears bit [52] on every sibling). */
static uint64_t expected_leaf_from(const ArmSmmu4KRange *c,const ArmSmmu4KRange *r0,
    const ArmSmmu4KRange *changes,size_t changed,unsigned map,uint64_t va)
{
    const ArmSmmu4KRange *source=c?(map?c:0):r0;
    if(!source)return 0;
    const uint64_t group=va&~(ArmSmmu4KHintBytes-1);
    int hint=group>=source->iova && source->bytes-(group-source->iova)>=ArmSmmu4KHintBytes &&
        !((source->physical+(group-source->iova))&(ArmSmmu4KHintBytes-1));
    if(hint && !c && overlaps_changes(changes,changed,group,group+ArmSmmu4KHintBytes))hint=0;
    return (source->physical+(va-source->iova))|range_attrs(source)|3u|(hint?ArmSmmu4KContiguous:0);
}
static uint64_t expected_block(const ArmSmmu4KRange *ranges,size_t count,const ArmSmmu4KRange *changes,size_t changed,
    unsigned map,uint64_t va)
{
    if(map) {
        const ArmSmmu4KRange *c=find(changes,changed,va);
        return c&&range_block_at(c,va)?block_descriptor(c,va):0;
    }
    const ArmSmmu4KRange *r=find(ranges,count,va);
    if(!r || !range_block_at(r,va))return 0;
    if(overlaps_changes(changes,changed,va,va+ArmSmmu4KBlockBytes))return 0;
    return block_descriptor(r,va);
}
static ArmSmmu4KStatus validate_range(const ArmSmmu4KLiveArena *a,const ArmSmmu4KRange *r)
{
    uint64_t physical_limit=UINT64_C(1)<<a->config.output_bits;
    uint64_t pool=a->config.table_physical,pool_bytes=a->capacity_pages*PAGE;
    if(!r || !r->bytes || ((r->iova|r->physical|r->bytes)&4095) ||
        !(r->permissions&ArmSmmu4KRead) || (r->permissions&~15u) ||
        r->writeback>1 || (r->shareability!=2 && r->shareability!=3) ||
        r->physical>=physical_limit || r->bytes>physical_limit-r->physical ||
        r->iova<a->iova || r->iova-a->iova>=a->bytes ||
        r->bytes>a->bytes-(r->iova-a->iova))return ArmSmmu4KBadRange;
    if(r->physical<pool+pool_bytes && pool<r->physical+r->bytes)return ArmSmmu4KOverlap;
    return ArmSmmu4KSuccess;
}
static int conflicting_alias(const ArmSmmu4KRange *a,const ArmSmmu4KRange *b)
{
    return (a->writeback!=b->writeback || a->shareability!=b->shareability ||
        ((a->permissions^b->permissions)&ArmSmmu4KPrivileged)) &&
        a->physical<b->physical+b->bytes && b->physical<a->physical+a->bytes;
}
/* Only ranges of different cache/shareability/privilege classes can alias in conflict, and of two conflicting ranges at most one
 * is in the class most ranges of both sets have. So for every other class k, the members of class k in one set are compared with
 * the members of other classes in the other set, both ways. Each such comparison sorts the smaller side by physical address in
 * the arena's scratch and looks every range of the larger side up in it: a scattered buffer is one range per physical page, and
 * with coherent imports (write-back) beside the GPU's own non-cacheable buffers a pairwise loop over both was some 2.4 billion
 * comparisons per map (int-144: 368 ms per map on average, 8 s at worst). Without scratch, or a side larger than it, the
 * comparison is the pairwise loop. */
static unsigned alias_class(const ArmSmmu4KRange *r)
{return (r->writeback&1u)|((r->shareability&3u)<<1)|((r->permissions&ArmSmmu4KPrivileged)?8u:0u);}
typedef struct {
    const ArmSmmu4KRange *ranges;size_t count;
    unsigned cls;int same;   /* members: class == cls (same) or class != cls */
} AliasSide;
static int alias_member(const AliasSide *s,size_t i)
{return (alias_class(&s->ranges[i])==s->cls)==(s->same!=0);}
static void sift(const ArmSmmu4KRange *r,uint32_t *h,size_t root,size_t n)
{
    for(;;) {
        size_t child=2*root+1;
        if(child>=n)return;
        if(child+1<n && r[h[child+1]].physical>r[h[child]].physical)++child;
        if(r[h[root]].physical>=r[h[child]].physical)return;
        uint32_t t=h[root];h[root]=h[child];h[child]=t;root=child;
    }
}
/* np and nq: the members of each side, from the caller's one count per class (counting them here walked both sides again in every
 * pass, four extra walks of the whole range list per buffer map). */
static int alias_pass(const ArmSmmu4KLiveArena *arena,const AliasSide *p,const AliasSide *q,size_t np,size_t nq)
{
    if(!np || !nq)return 0;
    const AliasSide *sorted=np<=nq?p:q,*probe=np<=nq?q:p;
    const size_t n=np<=nq?np:nq;
    uint32_t *h=arena?arena->alias_scratch:0;
    if(!h || n>arena->alias_scratch_entries || sorted->count>UINT32_MAX) {
        for(size_t i=0;i<p->count;++i)if(alias_member(p,i))
            for(size_t j=0;j<q->count;++j)if(alias_member(q,j) && conflicting_alias(&p->ranges[i],&q->ranges[j]))return 1;
        return 0;
    }
    const ArmSmmu4KRange *r=sorted->ranges;
    size_t k=0;
    for(size_t i=0;i<sorted->count;++i)if(alias_member(sorted,i)) {
        h[k++]=(uint32_t)i;
    }
    for(size_t i=n/2;i-->0;)sift(r,h,i,n);
    for(size_t end=n;end>1;) {--end;uint32_t t=h[0];h[0]=h[end];h[end]=t;sift(r,h,0,end);}
    /* Drop intervals contained by an earlier interval. Both starts and ends of
     * the retained indices are now monotonic, even with nested/duplicate runs.
     * A distant long run cannot force gap queries to scan short runs backward.
     * Every compared pair belongs to different classes by AliasSide's filter. */
    size_t kept=0;
    for(size_t i=0;i<n;++i) {
        uint32_t index=h[i];
        if(!kept || r[index].physical+r[index].bytes>r[h[kept-1]].physical+r[h[kept-1]].bytes)h[kept++]=index;
    }
    for(size_t j=0;j<probe->count;++j) {
        if(!alias_member(probe,j))continue;
        const ArmSmmu4KRange *y=&probe->ranges[j];
        size_t lo=0,hi=kept;   /* first interval ending after y's start */
        while(lo<hi) {size_t mid=lo+(hi-lo)/2;if(r[h[mid]].physical+r[h[mid]].bytes<=y->physical)lo=mid+1;else hi=mid;}
        if(lo<kept && r[h[lo]].physical<y->physical+y->bytes)return 1;
    }
    return 0;
}
static __attribute__((noinline)) int compare_classes(const ArmSmmu4KLiveArena *arena,
    const ArmSmmu4KRange *a,size_t na,const ArmSmmu4KRange *b,size_t nb,const size_t *ma,const size_t *mb,unsigned reference)
{
    const int self=a==b && na==nb;
    for(unsigned k=0;k<16;++k) {
        if(k==reference || (!ma[k] && !mb[k]))continue;
        const AliasSide ak={a,na,k,1},bo={b,nb,k,0};
        if(alias_pass(arena,&ak,&bo,ma[k],nb-mb[k]))return 1;
        if(self)continue;
        const AliasSide bk={b,nb,k,1},ao={a,na,k,0};
        if(alias_pass(arena,&bk,&ao,mb[k],na-ma[k]))return 1;
    }
    return 0;
}
static int any_conflicting_alias(const ArmSmmu4KLiveArena *arena,const ArmSmmu4KRange *a,size_t na,
    const ArmSmmu4KRange *b,size_t nb)
{
    if(!na || !nb)return 0;
    size_t ma[16]={0},mb[16]={0};
    for(size_t i=0;i<na;++i)++ma[alias_class(&a[i])];
    const int self=a==b && na==nb;
    if(self)for(unsigned k=0;k<16;++k)mb[k]=ma[k];else for(size_t j=0;j<nb;++j)++mb[alias_class(&b[j])];
    unsigned reference=0;
    for(unsigned k=1;k<16;++k)if(ma[k]+mb[k]>ma[reference]+mb[reference])reference=k;
    return compare_classes(arena,a,na,b,nb,ma,mb,reference);
}
static ArmSmmu4KStatus validate_ranges_checked(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KRange *ranges,size_t count,size_t *leaves,int aliases);
static ArmSmmu4KStatus validate_ranges(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KRange *ranges,size_t count,size_t *leaves)
{return validate_ranges_checked(a,ranges,count,leaves,1);}
static ArmSmmu4KStatus validate_ranges_checked(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KRange *ranges,size_t count,size_t *leaves,int aliases)
{
    *leaves=0;
    if((count && !ranges) || count>a->config.leaf_budget ||
        count>SIZE_MAX/sizeof(*ranges))return ArmSmmu4KArgument;
    for(size_t i=0;i<count;++i) {
        ArmSmmu4KStatus status=validate_range(a,&ranges[i]);
        if(status!=ArmSmmu4KSuccess)return status;
        if(i && ranges[i].iova<=ranges[i-1].iova+(ranges[i-1].bytes-1))return ArmSmmu4KOverlap;
        size_t pages=(size_t)(ranges[i].bytes/PAGE);
        if(pages>a->config.leaf_budget-*leaves)return ArmSmmu4KBudget;
        *leaves+=pages;
    }
    return aliases && any_conflicting_alias(a,ranges,count,ranges,count)?ArmSmmu4KOverlap:ArmSmmu4KSuccess;
}
/* The fixed topology's page numbering (preorder over the reserved tables), so a block split or block map can find the existing
 * level-3 table page of its 2 MiB slot and the level-2 table page holding the slot. */
static int reserved_slots(const ArmSmmu4KLiveArena *a,unsigned level,uint64_t begin,uint64_t *first,uint64_t *last)
{
    const uint64_t limit=UINT64_C(1)<<a->config.input_bits;
    const uint64_t low=a->iova&(limit-1),high=low+a->bytes-1;
    const uint64_t span=UINT64_C(1)<<(39-9*level),end=begin+span*512;
    if(high<begin || low>=end)return 0;
    const uint64_t f=low<=begin?0:(low-begin)/span;
    const uint64_t l=(high-begin)/span,lc=l>511?511:l;
    if(f>lc || f>=512)return 0;
    *first=f;*last=lc;return 1;
}
static size_t table_reserved_entries(const ArmSmmu4KLiveArena *a,unsigned level,uint64_t begin)
{
    uint64_t first=0,last=0;
    return reserved_slots(a,level,begin,&first,&last)?(size_t)(last-first+1):0;
}
/* Table pages in the child subtree of one reserved slot at slot_level (including the child table page itself). */
static size_t slot_subtree(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,unsigned slot_level,uint64_t begin)
{
    (void)shape;
    size_t pages=1;
    const unsigned child=slot_level+1;
    if(child==2)pages+=table_reserved_entries(a,2,begin);
    else if(child==1) {
        uint64_t first=0,last=0;
        if(reserved_slots(a,1,begin,&first,&last)) {
            const uint64_t span=UINT64_C(1)<<30;
            for(uint64_t slot=first;slot<=last;++slot)pages+=1+table_reserved_entries(a,2,begin+slot*span);
        }
    }
    return pages;
}
static size_t topology_page(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,unsigned target_level,uint64_t va)
{
    const uint64_t limit=UINT64_C(1)<<a->config.input_bits;
    const uint64_t v=va&(limit-1),low=a->iova&(limit-1),high=low+a->bytes-1;
    size_t next=1;
    uint64_t prefix=0;
    for(unsigned level=shape->start_level;level<target_level;++level) {
        const unsigned shift=39-9*level,width=level==shape->start_level?a->config.input_bits-shift:9;
        const uint64_t n=UINT64_C(1)<<width,span=UINT64_C(1)<<shift;
        const unsigned target=(unsigned)((v>>shift)&(n-1));
        for(unsigned slot=0;slot<target;++slot) {
            const uint64_t begin=prefix+((uint64_t)slot<<shift);
            if(begin<=high && low<begin+span)next+=slot_subtree(a,shape,level,begin);
        }
        const uint64_t begin=prefix+((uint64_t)target<<shift);
        if(begin>high || low>=begin+span)return SIZE_MAX;
        if(level+1==target_level)return next;
        ++next;prefix=begin;
    }
    return SIZE_MAX;
}
/* Traverse the actual fixed topology, never generate/copy a reference table.
 * A fixed owned aperture reserves empty intermediate tables; every other slot
 * must be zero. Resource expectations are metadata, not translated page tables. */
static ArmSmmu4KStatus walk(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,
    unsigned level,size_t page,uint64_t prefix,size_t *next,unsigned build,
    const ArmSmmu4KRange *ranges,size_t count,const ArmSmmu4KRange *changes,size_t changed,
    unsigned map,ArmSmmu4KLiveResult *r)
{
    uint64_t limit=UINT64_C(1)<<a->config.input_bits;
    uint64_t low=a->iova&(limit-1),high=low+a->bytes-1;
    unsigned shift=39-9*level;
    unsigned width=level==shape->start_level?a->config.input_bits-shift:9;
    size_t range_cursor=0,change_cursor=0;
    if(level==3) {
        uint64_t first=a->upper_region ? prefix|~(limit-1) : prefix;
        range_cursor=first_not_behind(ranges,count,first);change_cursor=first_not_behind(changes,changed,first);
    }
    for(unsigned slot=0;slot<512;++slot) {
        uint64_t begin=prefix+((uint64_t)slot<<shift),value=0;
        int reserved=slot<(1u<<width) && begin<=high && low<begin+(UINT64_C(1)<<shift);
        size_t child=0;
        int block_entry=0;
        if(level<3 && reserved) {
            child=(*next)++;
            if(child>=shape->table_pages)return ArmSmmu4KStateMismatch;
            value=(a->config.table_physical+child*PAGE)|3u;
            if(level==2 && !build) {
                const uint64_t va=a->upper_region ? begin|~(limit-1) : begin;
                const uint64_t block=expected_block(ranges,count,changes,changed,map,va);
                if(block) {value=block;block_entry=1;}
            }
        } else if(level==3 && reserved && !build) {
            uint64_t va=a->upper_region ? begin|~(limit-1) : begin;
            const ArmSmmu4KRange *c=scan(changes,changed,&change_cursor,va);
            const ArmSmmu4KRange *r0=c?0:scan(ranges,count,&range_cursor,va);
            value=expected_leaf_from(c,r0,changes,changed,map,va);
        }
        size_t index=page*512+slot;
        if(build)a->mapping[index]=value;
        else {++r->descriptor_reads;if(a->mapping[index]!=value)return ArmSmmu4KStateMismatch;}
        if(level<3 && reserved && !block_entry) {
            ArmSmmu4KStatus status=walk(a,shape,level+1,child,begin,next,build,ranges,count,changes,changed,map,r);
            if(status!=ArmSmmu4KSuccess)return status;
        }
    }
    return ArmSmmu4KSuccess;
}
/* Intermediate descriptors stay fixed during each pass of a serialized update.
 * Start each pass with a fresh cursor so its first walk still validates the path. */
struct leaf_cursor {
    uint64_t block;
    size_t page;
    int valid;
};
static ArmSmmu4KStatus leaf_index(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KResult *shape,uint64_t va,struct leaf_cursor *cursor,size_t *index,ArmSmmu4KLiveResult *r);
/* The changed leaves alone, through the table path each one's address takes: before the store (after=0) each holds what the
 * operation replaces (nothing for a map, its range's descriptor for an unmap), after it what the operation wrote. A 2 MiB
 * block map writes one level-2 block descriptor; before it, its 512 leaves must be invalid; an unmap inside a block reads the
 * still-empty level-3 table (the split rewrites it during the stores). */
static __attribute__((noinline)) ArmSmmu4KStatus verify_changed(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,
    const ArmSmmu4KRange *ranges,size_t count,
    const ArmSmmu4KRange *changes,size_t changed,unsigned map,unsigned after,ArmSmmu4KLiveResult *r)
{
    struct leaf_cursor cursor={0};
    for(size_t i=0;i<changed;++i)for(uint64_t offset=0;offset<changes[i].bytes;) {
        const uint64_t va=changes[i].iova+offset;
        if(map && range_block_at(&changes[i],va)) {
            if(after) {
                const size_t l2=topology_page(a,shape,2,va);
                const unsigned slot=(unsigned)((va>>21)&511);
                if(l2==SIZE_MAX || l2>=shape->table_pages)return ArmSmmu4KStateMismatch;
                ++r->descriptor_reads;
                if(a->mapping[l2*512+slot]!=block_descriptor(&changes[i],va))return ArmSmmu4KStateMismatch;
            } else {
                for(unsigned k=0;k<512;++k) {
                    size_t index;
                    ArmSmmu4KStatus status=leaf_index(a,shape,va+(uint64_t)k*PAGE,&cursor,&index,r);
                    if(status!=ArmSmmu4KSuccess)return status;
                    ++r->descriptor_reads;
                    if(a->mapping[index])return ArmSmmu4KStateMismatch;
                }
            }
            offset+=ArmSmmu4KBlockBytes;
            continue;
        }
        size_t index;
        ArmSmmu4KStatus status=leaf_index(a,shape,va,&cursor,&index,r);
        if(status!=ArmSmmu4KSuccess)return status;
        uint64_t want=(map==after)?descriptor(&changes[i],va):0;
        if(!map && !after) {
            const ArmSmmu4KRange *r0=find(ranges,count,va);
            if(r0)want=descriptor(r0,va);
        }
        ++r->descriptor_reads;
        if(a->mapping[index]!=want) {
            if(!map && !after) {   /* a level-2 block descriptor covers the old leaf */
                const size_t l2=topology_page(a,shape,2,va);
                const unsigned slot=(unsigned)((va>>21)&511);
                const uint64_t block=l2==SIZE_MAX?0:expected_block(ranges,count,0,0,0,va&~(ArmSmmu4KBlockBytes-1));
                if(l2==SIZE_MAX || l2>=shape->table_pages || !block ||
                   (a->mapping[l2*512+slot]&3u)!=1u || a->mapping[l2*512+slot]!=block)
                    return ArmSmmu4KStateMismatch;
            } else return ArmSmmu4KStateMismatch;
        }
        offset+=PAGE;
    }
    return ArmSmmu4KSuccess;
}
static ArmSmmu4KStatus verify(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,
    const ArmSmmu4KRange *ranges,size_t count,const ArmSmmu4KRange *changes,size_t changed,
    unsigned map,ArmSmmu4KLiveResult *r)
{
    size_t next=1;
    ArmSmmu4KStatus status=walk(a,shape,shape->start_level,0,0,&next,0,ranges,count,changes,changed,map,r);
    return status==ArmSmmu4KSuccess && next!=shape->table_pages?ArmSmmu4KStateMismatch:status;
}
ArmSmmu4KStatus ArmSmmu4KLivePrepare(const ArmSmmu4KLiveArena *a,ArmSmmu4KLiveState *state)
{
    if(!state || state->prepared || state->poisoned)return ArmSmmu4KArgument;
    ArmSmmu4KResult shape;
    ArmSmmu4KStatus status=layout(a,&shape);
    if(status!=ArmSmmu4KSuccess)return status;
    size_t next=1;
    status=walk(a,&shape,shape.start_level,0,0,&next,1,0,0,0,0,0,0);
    if(status!=ArmSmmu4KSuccess || next!=shape.table_pages) {state->poisoned=1;return ArmSmmu4KStateMismatch;}
    state->tables=shape;state->generation=0;state->prepared=1;state->context_offset=0;
    return ArmSmmu4KSuccess;
}
static int same_config(const ArmSmmu4KConfig *a,const ArmSmmu4KConfig *b)
{
    return a && b && a->input_bits==b->input_bits && a->output_bits==b->output_bits &&
        a->table_physical==b->table_physical && a->leaf_budget==b->leaf_budget;
}
ArmSmmu4KStatus ArmSmmu4KLiveAudit(const ArmSmmu4KLiveArena *a,const ArmSmmu4KLiveState *state,
    const ArmSmmu4KRange *ranges,size_t count,ArmSmmu4KLiveResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(ArmSmmu4KLiveResult){0};r->must_retain_resources=1;
    if(!state || !state->prepared || state->poisoned)return ArmSmmu4KArgument;
    ArmSmmu4KResult shape;
    ArmSmmu4KStatus status=layout(a,&shape);
    if(status!=ArmSmmu4KSuccess)return status;
    if(state->tables.root_physical!=shape.root_physical || state->tables.mair!=shape.mair ||
        state->tables.table_pages!=shape.table_pages || state->tables.start_level!=shape.start_level ||
        state->tables.upper_region!=shape.upper_region)return ArmSmmu4KArgument;
    size_t leaves=0;
    status=validate_ranges(a,ranges,count,&leaves);if(status!=ArmSmmu4KSuccess)return status;
    if(leaves!=state->tables.leaf_pages)return ArmSmmu4KArgument;
    status=verify(a,&shape,ranges,count,0,0,0,r);
    r->complete=status==ArmSmmu4KSuccess;return status;
}
static ArmSmmu4KStatus leaf_index(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KResult *shape,uint64_t va,struct leaf_cursor *cursor,size_t *index,ArmSmmu4KLiveResult *r)
{
    const uint64_t block=va>>21;   /* One leaf table covers 2 MiB. */
    if(!cursor->valid || cursor->block!=block) {
        size_t page=0;
        for(unsigned level=shape->start_level;level<3;++level) {
            unsigned shift=39-9*level,width=level==shape->start_level?a->config.input_bits-shift:9;
            uint64_t entry=a->mapping[page*512+((va>>shift)&((1u<<width)-1))];++r->descriptor_reads;
            if(level==2 && (entry&3u)==1u) {
                if(!block_ok(a,entry))return ArmSmmu4KStateMismatch;
                page=topology_page(a,shape,3,va);
                if(page==SIZE_MAX || page>=shape->table_pages)return ArmSmmu4KStateMismatch;
                break;
            }
            uint64_t physical=entry&PA_MASK;
            if(entry!=(physical|3u) || physical<a->config.table_physical ||
                physical-a->config.table_physical>=shape->table_pages*PAGE)return ArmSmmu4KStateMismatch;
            page=(size_t)((physical-a->config.table_physical)/PAGE);
        }
        *cursor=(struct leaf_cursor){block,page,1};
    }
    *index=cursor->page*512+((va>>12)&511);
    return ArmSmmu4KSuccess;
}
static int overlaps(uint64_t a,uint64_t abytes,uint64_t b,uint64_t bbytes)
{return a<b+bbytes && b<a+abytes;}
static int touches_pool(const ArmSmmu4KRange *r,const ArmSmmu4KLiveArena *a)
{return overlaps(r->physical,r->bytes,a->config.table_physical,a->capacity_pages*PAGE);}
/* aliases=0 (an update that is not its region's whole-verification one) trusts the existing ranges: each was checked as a change when it
 * was added (valid, disjoint from the others by the empty leaves it replaced, clear of both pools, in budget) and only those updates
 * modified the list. Scanning every range in each of the update's five metadata passes cost about 1 ms per buffer map at 52609 ranges
 * (i567: 15831 maps spent 15.5 s in the update, and the compositor dropped to 5-25 fps while it mapped). */
static ArmSmmu4KStatus region_metadata(const ArmSmmu4KLiveRegion *region,
    const ArmSmmu4KConfig *config,const ArmSmmu4KResult *root,unsigned upper,int aliases)
{
    if(!region)return (!config && !root)?ArmSmmu4KSuccess:ArmSmmu4KArgument;
    if(!region->arena || !region->state || region->arena->upper_region!=upper ||
        root!=&region->state->tables || !same_config(config,&region->arena->config) ||
        !region->state->prepared || region->state->poisoned)return ArmSmmu4KArgument;
    ArmSmmu4KResult shape;
    ArmSmmu4KStatus status=layout(region->arena,&shape);if(status)return status;
    const ArmSmmu4KResult *r=&region->state->tables;
    if(r->root_physical!=shape.root_physical || r->mair!=shape.mair || r->table_pages!=shape.table_pages ||
        r->start_level!=shape.start_level || r->upper_region!=shape.upper_region)return ArmSmmu4KArgument;
    if(!aliases)return (region->count && !region->ranges) || region->count>r->leaf_pages?ArmSmmu4KArgument:ArmSmmu4KSuccess;
    size_t leaves=0;
    status=validate_ranges_checked(region->arena,region->ranges,region->count,&leaves,aliases);if(status)return status;
    return leaves==r->leaf_pages?ArmSmmu4KSuccess:ArmSmmu4KArgument;
}
/* aliases=0 (an update that is not its region's whole-verification one) skips the existing ranges' alias and pool checks against each
 * other and across the regions: each range was checked against all of them when it was mapped. */
static ArmSmmu4KStatus context_metadata(const ArmSmmu4KContextConfig *context,
    const ArmSmmu4KLiveRegion *lower,const ArmSmmu4KLiveRegion *upper,int aliases)
{
    if(!context || (!lower && !upper))return ArmSmmu4KArgument;
    ArmSmmu4KStatus status=region_metadata(lower,context->lower,context->lower_tables,0,aliases);if(status)return status;
    status=region_metadata(upper,context->upper,context->upper_tables,1,aliases);if(status)return status;
    if(lower && upper) {
        const ArmSmmu4KLiveArena *a=lower->arena,*b=upper->arena;
        if(lower->state==upper->state || a->config.output_bits!=b->config.output_bits ||
            overlaps(a->config.table_physical,a->capacity_pages*PAGE,b->config.table_physical,b->capacity_pages*PAGE) ||
            overlaps((uintptr_t)a->mapping,a->capacity_pages*PAGE,(uintptr_t)b->mapping,b->capacity_pages*PAGE))
            return ArmSmmu4KOverlap;
        if(!aliases)return ArmSmmu4KSuccess;
        for(size_t i=0;i<lower->count;++i)if(touches_pool(&lower->ranges[i],b))return ArmSmmu4KOverlap;
        for(size_t i=0;i<upper->count;++i)if(touches_pool(&upper->ranges[i],a))return ArmSmmu4KOverlap;
        if(any_conflicting_alias(lower->arena,lower->ranges,lower->count,upper->ranges,upper->count))return ArmSmmu4KOverlap;
    }
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus ArmSmmu4KLiveAuditContext(const ArmSmmu4KContextConfig *context,
    const ArmSmmu4KLiveRegion *lower,const ArmSmmu4KLiveRegion *upper,ArmSmmu4KLiveResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(ArmSmmu4KLiveResult){0};r->must_retain_resources=1;
    ArmSmmu4KStatus status=context_metadata(context,lower,upper,1);if(status)return status;
    const ArmSmmu4KLiveRegion *regions[]={lower,upper};
    for(unsigned i=0;i<2;++i)if(regions[i]) {
        const ArmSmmu4KLiveRegion *v=regions[i];
        status=verify(v->arena,&v->state->tables,v->ranges,v->count,0,0,0,r);if(status)return status;
    }
    r->complete=1;return ArmSmmu4KSuccess;
}
static __attribute__((noinline)) ArmSmmu4KStatus check_peer(const ArmSmmu4KLiveArena *a,
    ArmSmmu4KLiveState *state,const ArmSmmu4KRange *before,size_t count,
    const ArmSmmu4KLiveRegion *peer,const ArmSmmu4KContextConfig *context,int whole)
{
    ArmSmmu4KLiveRegion target={a,state,before,count};
    return context_metadata(context,a->upper_region?peer:&target,a->upper_region?&target:peer,whole);
}
static __attribute__((noinline)) ArmSmmu4KStatus recheck_context(const ArmSmmu4KIo *io,unsigned bank,
    const ArmSmmu4KContextConfig *context,const ArmSmmu4KProgramResult *expected)
{
    ArmSmmu4KProgramResult after;
    ArmSmmu4KStatus status=ArmSmmu4KObserveOwnedContext(io,bank,context,&after);
    if(status!=ArmSmmu4KSuccess)return status;
    if(after.id0!=expected->id0 || after.id1!=expected->id1 || after.id2!=expected->id2 ||
        after.context_offset!=expected->context_offset)return ArmSmmu4KStateMismatch;
    return ArmSmmu4KSuccess;
}
static int live_l2_slot(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,uint64_t va,size_t *page,unsigned *slot)
{
    const size_t l2=topology_page(a,shape,2,va);
    if(l2==SIZE_MAX || l2>=shape->table_pages)return 0;
    *page=l2;*slot=(unsigned)((va>>21)&511);
    return 1;
}
/* The reserved L3 is unreachable while the block is mapped. Publish it first, then keep the L2 slot
 * invalid until every old translation has been invalidated and the context bank reports completion. */
static __attribute__((noinline)) ArmSmmu4KStatus split_block_live(const ArmSmmu4KLiveArena *a,
    const ArmSmmu4KResult *shape,uint64_t va,size_t l2page,unsigned l2slot,const ArmSmmu4KLiveVisibility *visibility,
    const ArmSmmu4KIo *io,uint64_t cb,unsigned asid,unsigned budget,ArmSmmu4KLiveResult *r)
{
    const uint64_t entry=a->mapping[l2page*512+l2slot];
    if((entry&3u)!=1u || !block_ok(a,entry))return ArmSmmu4KStateMismatch;
    const size_t l3=topology_page(a,shape,3,va);
    if(l3==SIZE_MAX || l3>=shape->table_pages)return ArmSmmu4KStateMismatch;
    const uint64_t pa=entry&ArmSmmu4KBlockPA,attrs=leaf_attrs(entry);
    volatile uint64_t *table=a->mapping+l3*512;
    for(unsigned i=0;i<512;++i) {
        table[i]=(pa+(uint64_t)i*PAGE)|attrs|3u|ArmSmmu4KContiguous;
        ++r->descriptor_writes;
    }
    if(visibility->publish_table_page(visibility->cookie,table,PAGE))return ArmSmmu4KIoError;
    ++r->published_pages;
    volatile uint64_t *parent=a->mapping+l2page*512;
    parent[l2slot]=0;++r->descriptor_writes;
    if(visibility->publish_table_page(visibility->cookie,parent,PAGE))return ArmSmmu4KIoError;
    ++r->published_pages;
    const ArmSmmu4KRange block={va&~(ArmSmmu4KBlockBytes-1),0,ArmSmmu4KBlockBytes,0,0,0};
    ArmSmmu4KStatus status=ArmSmmu4KSyncContextTlbPagesAll(io,cb,asid,&block,1,budget,&r->synchronization);
    if(status)return status;
    parent[l2slot]=(shape->root_physical+l3*PAGE)|3u;++r->descriptor_writes;
    if(visibility->publish_table_page(visibility->cookie,parent,PAGE))return ArmSmmu4KIoError;
    ++r->published_pages;
    return ArmSmmu4KSuccess;
}
/* Only boundary groups can have survivors outside a change. Recover their original hints from the verified
 * pre-update ranges. Merge overlapping/adjacent spans in order, without allocating a range per change on the
 * kernel stack or invalidating the gaps of a sparse batch. Inclusive last bytes also handle the top of TTBR1. */
static __attribute__((noinline)) ArmSmmu4KStatus sync_hinted(const ArmSmmu4KIo *io,uint64_t cb,unsigned asid,
    const ArmSmmu4KRange *before,size_t count,const ArmSmmu4KRange *changes,size_t n,unsigned budget,ArmSmmu4KProgramResult *r)
{
    ArmSmmu4KRange span={0};
    for(size_t i=0;i<n;++i) {
        uint64_t lo=changes[i].iova,hi=lo+(changes[i].bytes-1);
        if(expected(before,count,lo)&ArmSmmu4KContiguous)lo&=~(ArmSmmu4KHintBytes-1);
        if(expected(before,count,hi&~(PAGE-1))&ArmSmmu4KContiguous)hi|=ArmSmmu4KHintBytes-1;
        if(span.bytes && lo-span.iova>span.bytes) {
            ArmSmmu4KStatus status=ArmSmmu4KSyncContextTlbPagesAll(io,cb,asid,&span,1,budget,r);
            if(status)return status;
            span.bytes=0;
        }
        if(!span.bytes)span.iova=lo;
        span.bytes=hi-span.iova+1;
    }
    return ArmSmmu4KSyncContextTlbPagesAll(io,cb,asid,&span,1,budget,r);
}
static __attribute__((noinline)) ArmSmmu4KStatus publish_changes(const ArmSmmu4KLiveArena *a,const ArmSmmu4KResult *shape,
    const ArmSmmu4KLiveVisibility *visibility,const ArmSmmu4KRange *changes,size_t change_count,unsigned map,ArmSmmu4KLiveResult *r)
{
    /* Sorted changes reach table pages in order, so each changed level-3 page is published once; then publish newly mapped blocks.
     * Split parents were already published before their leaf teardown. */
    size_t last_page=SIZE_MAX;
    struct leaf_cursor publishes={0};
    for(size_t i=0;i<change_count;++i)for(uint64_t offset=0;offset<changes[i].bytes;) {
        const uint64_t va=changes[i].iova+offset;
        if(map && range_block_at(&changes[i],va)) {offset+=ArmSmmu4KBlockBytes;continue;}
        size_t index;
        ArmSmmu4KStatus status=leaf_index(a,shape,va,&publishes,&index,r);if(status)return status;
        size_t page=index/512;
        if(page!=last_page) {
            if(visibility->publish_table_page(visibility->cookie,a->mapping+page*512,PAGE)) return ArmSmmu4KIoError;
            ++r->published_pages;last_page=page;
        }
        offset+=PAGE;
    }
    size_t last_l2=SIZE_MAX;
    if(map)for(size_t i=0;i<change_count;++i) {
        const ArmSmmu4KRange *ch=&changes[i];
        for(uint64_t offset=0;offset<ch->bytes;) {
            const uint64_t va=ch->iova+offset;
            if(range_block_at(ch,va)) {
                size_t l2page=0;unsigned l2slot=0;
                if(!live_l2_slot(a,shape,va,&l2page,&l2slot)) return ArmSmmu4KStateMismatch;
                if(l2page!=last_l2) {
                    if(visibility->publish_table_page(visibility->cookie,a->mapping+l2page*512,PAGE))return ArmSmmu4KIoError;
                    ++r->published_pages;last_l2=l2page;
                }
                offset+=ArmSmmu4KBlockBytes;
            } else offset+=PAGE;
        }
    }
    return ArmSmmu4KSuccess;
}
static ArmSmmu4KStatus update(const ArmSmmu4KLiveArena *a,ArmSmmu4KLiveState *state,
    const ArmSmmu4KIo *io,unsigned bank,const ArmSmmu4KContextConfig *context,
    const ArmSmmu4KLiveVisibility *visibility,const ArmSmmu4KRange *before,size_t count,
    const ArmSmmu4KLiveRegion *peer,const ArmSmmu4KRange *changes,size_t change_count,unsigned map,unsigned exclusive,unsigned budget,
    ArmSmmu4KLiveResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(ArmSmmu4KLiveResult){0};r->must_retain_resources=1;
    if(!state || !state->prepared || state->poisoned || !context ||
        !visibility || !visibility->publish_table_page || map>1 || exclusive>map || !change_count ||
        !budget || budget>1048576 || state->generation==UINT64_MAX)return ArmSmmu4KArgument;
    ArmSmmu4KResult shape;
    ArmSmmu4KStatus status=layout(a,&shape);
    if(status!=ArmSmmu4KSuccess)return status;
    const ArmSmmu4KResult *root=a->upper_region?context->upper_tables:context->lower_tables;
    if((!peer && (a->upper_region?(context->lower || context->lower_tables):(context->upper || context->upper_tables))) ||
        !same_config(a->upper_region?context->upper:context->lower,&a->config) ||
        root!=&state->tables || state->tables.root_physical!=shape.root_physical ||
        state->tables.mair!=shape.mair || state->tables.table_pages!=shape.table_pages ||
        state->tables.start_level!=shape.start_level || state->tables.upper_region!=shape.upper_region)
        return ArmSmmu4KArgument;
    /* A region's first update proves the whole region: the existing ranges against each other and every table descriptor before and
     * after. The others prove what they change: each changed leaf holds its old descriptor before the store and its new one after it,
     * the existing ranges are still sorted, disjoint and in budget, and the changes conflict with none of them. The ranges were each
     * checked as changes when they were added, so the tables stay what the first proof and the proved changes made them.
     * A whole-region walk read every descriptor of a 2 GiB aperture four times per update (int-143: 10 ms per buffer map); repeated
     * every 64th update it still stalled the caller 37 ms on a map and 79 ms on an unmap (i557u, 4.8 GiB apertures). */
    const int whole=state->generation==0;
    r->whole_verification=whole?1u:0u;
    /* The others take the leaf count the proved updates kept and the existing ranges as region_metadata() trusts them: a changed page
     * that an existing range covers still refuses below, through the binary search of the sorted list. */
    size_t leaves=state->tables.leaf_pages;
    if(whole) {
        status=validate_ranges_checked(a,before,count,&leaves,1);if(status!=ArmSmmu4KSuccess)return status;
        if(leaves!=state->tables.leaf_pages)return ArmSmmu4KArgument;
    } else if((count && !before) || count>leaves)return ArmSmmu4KArgument;
    /* The changes: sorted, disjoint, each valid; together within the leaf budget. */
    size_t changed=0;
    if(!changes)return ArmSmmu4KBadRange;
    if(change_count>a->config.leaf_budget)return ArmSmmu4KArgument;
    for(size_t i=0;i<change_count;++i) {
        status=validate_range(a,&changes[i]);if(status!=ArmSmmu4KSuccess)return status;
        if(i && changes[i].iova<=changes[i-1].iova+(changes[i-1].bytes-1))return ArmSmmu4KOverlap;
        size_t pages=(size_t)(changes[i].bytes/PAGE);
        if(pages>a->config.leaf_budget-changed)return ArmSmmu4KBudget;
        changed+=pages;
    }
    if(peer) {
        status=check_peer(a,state,before,count,peer,context,whole);
        if(status)return status;
        for(size_t i=0;i<change_count;++i)if(touches_pool(&changes[i],peer->arena))return ArmSmmu4KOverlap;
        if(map && !exclusive && any_conflicting_alias(a,changes,change_count,peer->ranges,peer->count))return ArmSmmu4KOverlap;
    }
    if(map && changed>a->config.leaf_budget-leaves)return ArmSmmu4KBudget;
    if(map && (any_conflicting_alias(a,changes,change_count,changes,change_count) ||
        (!exclusive && any_conflicting_alias(a,changes,change_count,before,count))))return ArmSmmu4KOverlap;
    for(size_t i=0;i<change_count;++i)for(uint64_t offset=0;offset<changes[i].bytes;offset+=PAGE) {
        uint64_t va=changes[i].iova+offset,old=expected(before,count,va);
        /* An unmap compares the mapping's attributes and PA; the contiguous bit may differ on a partial range (cleared on all
         * 16 siblings by the teardown). */
        if(map?old!=0:(old&~ArmSmmu4KContiguous)!=(descriptor(&changes[i],va)&~ArmSmmu4KContiguous))
            return ArmSmmu4KStateMismatch;
    }
    /* The context image and faults are observed around the stores of the whole-verification update only, and remembered there; the
     * caller observes its routes on its own schedule. After it the bank stays the caller's exclusively owned one; each of these
     * reads is a device register access, and an update observed it five times (int-159: 1.1 ms of a 1.7 ms buffer map). */
    const int observed=whole || !state->context_offset;
    if(observed) {
        status=ArmSmmu4KObserveOwnedContext(io,bank,context,&r->synchronization);
        if(status!=ArmSmmu4KSuccess)goto poisoned;
    }
    if(whole) {
        status=verify(a,&shape,before,count,0,0,0,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
        if(peer) {
            status=verify(peer->arena,&peer->state->tables,peer->ranges,peer->count,0,0,0,r);
            if(status)goto poisoned;
        }
    } else {
        status=verify_changed(a,&shape,before,count,changes,change_count,map,0,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
    }
    if(observed) {
        const uint32_t id0=r->synchronization.id0,id1=r->synchronization.id1,id2=r->synchronization.id2;
        const size_t offset=r->synchronization.context_offset;
        status=ArmSmmu4KObserveOwnedContext(io,bank,context,&r->synchronization);
        if(status!=ArmSmmu4KSuccess)goto poisoned;
        if(id0!=r->synchronization.id0 || id1!=r->synchronization.id1 ||
            id2!=r->synchronization.id2 || offset!=r->synchronization.context_offset)
            {status=ArmSmmu4KStateMismatch;goto poisoned;}
    }
    /* All validation precedes the first store. Caller keeps every master
     * quiesced and retains both old/new object references through this call. */
    struct leaf_cursor stores={0};
    const uint64_t cb=observed?r->synchronization.context_offset:state->context_offset;
    int block_touched=0;
    size_t siblings=0;
    for(size_t i=0;i<change_count;++i)for(uint64_t offset=0;offset<changes[i].bytes;) {
        const uint64_t va=changes[i].iova+offset;
        if(map && range_block_at(&changes[i],va)) {
            size_t l2page=0;unsigned l2slot=0;
            if(!live_l2_slot(a,&shape,va,&l2page,&l2slot)) {status=ArmSmmu4KStateMismatch;goto poisoned;}
            a->mapping[l2page*512+l2slot]=block_descriptor(&changes[i],va);
            ++r->descriptor_writes;
            offset+=ArmSmmu4KBlockBytes;
            continue;
        }
        if(map) {
            size_t index;
            status=leaf_index(a,&shape,va,&stores,&index,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
            a->mapping[index]=descriptor(&changes[i],va);++r->descriptor_writes;
            offset+=PAGE;
            continue;
        }
        size_t l2page=0;unsigned l2slot=0;
        if(!live_l2_slot(a,&shape,va,&l2page,&l2slot)) {status=ArmSmmu4KStateMismatch;goto poisoned;}
        const uint64_t l2entry=a->mapping[l2page*512+l2slot];
        if((l2entry&3u)==1u) {
            status=split_block_live(a,&shape,va,l2page,l2slot,visibility,io,cb,context->asid,budget,r);
            if(status!=ArmSmmu4KSuccess)goto poisoned;
            block_touched=1;
        } else if(l2entry!=((l2entry&PA_MASK)|3u)) {status=ArmSmmu4KStateMismatch;goto poisoned;}
        size_t index;
        status=leaf_index(a,&shape,va,&stores,&index,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
        volatile uint64_t *t=a->mapping+(index/512)*512;
        const unsigned leaf=(unsigned)(index&511),gb=leaf&~15u;
        int hinted=0;
        for(unsigned k=gb;k<gb+16;++k)if((t[k]&3u)==3u && (t[k]&ArmSmmu4KContiguous)) {hinted=1;break;}
        if(hinted) {
            const uint64_t span_base=va&~(ArmSmmu4KBlockBytes-1);
            for(unsigned k=gb;k<gb+16;++k)if(k!=leaf && t[k] && (t[k]&ArmSmmu4KContiguous)) {
                t[k]&=~ArmSmmu4KContiguous;++r->descriptor_writes;
                if(!find(changes,change_count,span_base+(uint64_t)k*PAGE))++siblings;
            }
        }
        if(t[leaf]) {t[leaf]=0;++r->descriptor_writes;}
        offset+=PAGE;
    }
    status=publish_changes(a,&shape,visibility,changes,change_count,map,r);
    if(status!=ArmSmmu4KSuccess)goto poisoned;
    /* A map of leaves that were invalid needs no TLB invalidation: the TLBs hold no translation of an invalid descriptor (as Linux's
     * io-pgtable maps without one). The unmap invalidates the ASID before it reports the translation removed. */
    if(observed) {
        status=ArmSmmu4KSynchronizeOwnedContext(io,bank,context,budget,&r->synchronization);
        if(status!=ArmSmmu4KSuccess)goto poisoned;
    } else if(!map) {
        /* Up to ArmSmmu4KTlbPageLimit pages are dropped one by one and the rest of the ASID's translations stay cached; a bigger
         * unmap invalidates the ASID (i568: 3622 unmaps each emptied the GPU's TLB). A changed block descriptor or cleared
         * sibling hint needs the all-levels TLBIVA (+0x600): TLBIVAL (+0x620) is leaf-only and would leave a block entry. */
        if(changed+siblings>ArmSmmu4KTlbPageLimit)
            status=ArmSmmu4KSyncContextTlb(io,cb,context->asid,0,budget,&r->synchronization);
        else if(siblings)
            status=sync_hinted(io,cb,context->asid,before,count,changes,change_count,budget,&r->synchronization);
        else if(block_touched)
            status=ArmSmmu4KSyncContextTlbPagesAll(io,cb,context->asid,changes,change_count,budget,&r->synchronization);
        else
            status=ArmSmmu4KSyncContextTlbPages(io,cb,context->asid,changes,change_count,budget,&r->synchronization);
        if(status!=ArmSmmu4KSuccess)goto poisoned;
    }
    if(whole) {
        status=verify(a,&shape,before,count,changes,change_count,map,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
        if(peer) {
            status=verify(peer->arena,&peer->state->tables,peer->ranges,peer->count,0,0,0,r);
            if(status)goto poisoned;
        }
    } else {
        status=verify_changed(a,&shape,before,count,changes,change_count,map,1,r);if(status!=ArmSmmu4KSuccess)goto poisoned;
    }
    if(observed) {
        status=recheck_context(io,bank,context,&r->synchronization);
        if(status!=ArmSmmu4KSuccess)goto poisoned;
        state->context_offset=r->synchronization.context_offset;
    }
    state->tables.leaf_pages=map?leaves+changed:leaves-changed;++state->generation;
    r->complete=1;r->translation_removed=!map;r->must_retain_resources=0;
    return ArmSmmu4KSuccess;
poisoned:
    state->poisoned=1;if(peer)peer->state->poisoned=1;return status;
}
ArmSmmu4KStatus ArmSmmu4KLiveUpdate(const ArmSmmu4KLiveArena *a,ArmSmmu4KLiveState *state,
    const ArmSmmu4KIo *io,unsigned bank,const ArmSmmu4KContextConfig *context,
    const ArmSmmu4KLiveVisibility *visibility,const ArmSmmu4KRange *before,size_t count,
    const ArmSmmu4KRange *change,unsigned map,unsigned budget,ArmSmmu4KLiveResult *r)
{return update(a,state,io,bank,context,visibility,before,count,0,change,1,map,0,budget,r);}
static ArmSmmu4KStatus update_context(const ArmSmmu4KIo *io,unsigned bank,
    const ArmSmmu4KContextConfig *context,const ArmSmmu4KLiveRegion *lower,
    const ArmSmmu4KLiveRegion *upper,unsigned change_upper,const ArmSmmu4KLiveVisibility *visibility,
    const ArmSmmu4KRange *changes,size_t change_count,unsigned map,unsigned exclusive,unsigned budget,ArmSmmu4KLiveResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(ArmSmmu4KLiveResult){0};r->must_retain_resources=1;
    if(change_upper>1)return ArmSmmu4KArgument;
    const ArmSmmu4KLiveRegion *target=change_upper?upper:lower,*peer=change_upper?lower:upper;
    if(!target || !target->state)return ArmSmmu4KArgument;
    ArmSmmu4KStatus status=context_metadata(context,lower,upper,target->state->generation==0);if(status)return status;
    return update(target->arena,target->state,io,bank,context,visibility,target->ranges,target->count,
        peer,changes,change_count,map,exclusive,budget,r);
}
ArmSmmu4KStatus ArmSmmu4KLiveUpdateContextBatch(const ArmSmmu4KIo *io,unsigned bank,
    const ArmSmmu4KContextConfig *context,const ArmSmmu4KLiveRegion *lower,
    const ArmSmmu4KLiveRegion *upper,unsigned change_upper,const ArmSmmu4KLiveVisibility *visibility,
    const ArmSmmu4KRange *changes,size_t change_count,unsigned map,unsigned budget,ArmSmmu4KLiveResult *r)
{return update_context(io,bank,context,lower,upper,change_upper,visibility,changes,change_count,map,0,budget,r);}
ArmSmmu4KStatus ArmSmmu4KLiveMapContextBatchExclusive(const ArmSmmu4KIo *io,unsigned bank,
    const ArmSmmu4KContextConfig *context,const ArmSmmu4KLiveRegion *lower,
    const ArmSmmu4KLiveRegion *upper,unsigned change_upper,const ArmSmmu4KLiveVisibility *visibility,
    const ArmSmmu4KRange *changes,size_t change_count,unsigned budget,ArmSmmu4KLiveResult *r)
{return update_context(io,bank,context,lower,upper,change_upper,visibility,changes,change_count,1,1,budget,r);}
ArmSmmu4KStatus ArmSmmu4KLiveUpdateContext(const ArmSmmu4KIo *io,unsigned bank,
    const ArmSmmu4KContextConfig *context,const ArmSmmu4KLiveRegion *lower,
    const ArmSmmu4KLiveRegion *upper,unsigned change_upper,const ArmSmmu4KLiveVisibility *visibility,
    const ArmSmmu4KRange *change,unsigned map,unsigned budget,ArmSmmu4KLiveResult *r)
{return ArmSmmu4KLiveUpdateContextBatch(io,bank,context,lower,upper,change_upper,visibility,change,1,map,budget,r);}
