/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_PUBLISH_H
#define NATIVE_ADRENO_PUBLISH_H
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>
#include "NativeAdrenoPlaces.h"
#include "NativeAdrenoStatus.h"
#include "NativeAdrenoABI.h"

#include "NativeAdrenoSurfaceFence.h"

/* The C entry points of the ABI shell (NativeAdrenoPublish.cpp, NativeAdrenoAccelerator.cpp), ARCHITECTURE 2.2, 3.3, 6. The
 * device-level fault hooks (page-fault attribution, global loss, recovery, retire) are in NativeAdrenoStatus.h. */
class NativeAdrenoVm;
class NativeAdrenoSubmit;
class A830Rings;
class A830GpuClock;
struct NativeAdrenoRingClock;
struct NativeAdrenoAbiDeviceInfo;
struct Adreno830Status;
class IOService;
class IOUserClient;
class IOMemoryDescriptor;
class OSDictionary;
namespace pianodisplay { enum class FenceWake : uint32_t; }

/* IOUserClient::clientDied and an explicit close both drain the connection's ring jobs. */
inline constexpr uint32_t NativeAdrenoClientCloseTimeoutUs=2000000;

#ifndef ADRENO830_MACOS
/* GPU windows of the client slots (ARCHITECTURE 6.2), chosen from the published DeviceInfo VA. Every connection maps into the one GPU
 * address space (one SMMU context), so the windows never overlap (a GPU page fault names its connection by the faulting address) and
 * together they are the aperture's client range, but for the gaps of the 16 GiB table; more slots means smaller windows. 4 GiB aperture (va_start + va_size up to 4 GiB,
 * pagani-gpu-va=4, and what the default falls back to): slot 0, the render server's (backboardd, 934 MiB reached in int-196), 0x20000000 + 0x60000000; slots
 * 1-3 large, 0x16000000 (352 MiB) each from 0x80000000, for the long-lived Metal clients (NativeAdrenoLargeClientList); slots 4-11
 * small, 0x07C00000 (124 MiB) each from 0xC2000000, for every other process (the poster extensions, apps), the last one 8 KiB short
 * so the table ends at 0xFFFFE000 as before; slots 12-31 have no window there. 16 GiB aperture (pagani-gpu-va=16, 2026-10-30, the
 * default since 2026-10-31: every app and extension may be a Metal client, and eleven windows were all a 4 GiB space could cut: run
 * 20261031-223924 refused Maps, Spotlight, MobileSlideShow, FindMy and AegirPoster a device): slot 0 as before, slots 1-3 large
 * at 0x20000000 (512 MiB) each from 0x80000000, slots 4-31 small at 0x1C000000 (448 MiB) each from 0xE0000000, the last one (slot
 * 31, 0x1FFFE000, about 512 MiB) up to 0x3FFFFE000. No window crosses a multiple of 4 GiB: slot 4 ends at 0xFC000000, slots 5, 14 and 23
 * start at 4, 8 and 12 GiB, and the 64 MiB before each of those is nobody's. Addresses past 4 GiB are Linux's and upstream's everyday, a
 * single buffer across the line nobody could show running: a BO of a client that filled slot 5 of the first table would have been one, and
 * the first client past the line comes a minute after boot.
 * 2 GiB aperture (pagani-gpu-va=2): the old table, slot 0 0x20000000 + 0x40000000
 * and slots 1-3 0x60000000 / 0x6AAA9000 / 0x75552000, 0x0AAA9000 each; slots 4-31 have no window there (bytes 0) and are never handed
 * out.
 * Twelve slots instead of four (2026-10-30): with WidgetRenderer_Default, PosterBoard and iconservicesagent the four were full, so no
 * poster extension could be a client (none was listed either): its MTLCreateSystemDefaultDevice returned nil, and Metal or Core Image
 * (which then falls back to an OpenGL ES context that does not exist here) took it down: AegirPoster aborted 22 times and
 * KaleidoscopePoster faulted 17 times when the wallpaper gallery opened (run 20261030-144045-m8-full-1). Thirty-two (2026-10-30
 * evening): MobileSMS faulted five times in CI::GLContext::init (run 20261030-213341-island-apps-1), an app the list did not name.
 * Each slot is also a submit range.
 * UniXNU-piano (2026-12-23, W-091): upstream's (iPadOS) build only; macOS's places are NativeAdrenoPlaceMap's, without a table. */
enum : unsigned {NativeAdrenoMaxClients=32,NativeAdrenoLargeSlots=3,NativeAdrenoListedSmallKeep4G=3,NativeAdrenoListedSmallKeep16G=4};
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows4G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x60000000ull},
    {0x80000000ull,0x16000000ull},{0x96000000ull,0x16000000ull},{0xAC000000ull,0x16000000ull},
    {0xC2000000ull,0x07C00000ull},{0xC9C00000ull,0x07C00000ull},{0xD1800000ull,0x07C00000ull},{0xD9400000ull,0x07C00000ull},
    {0xE1000000ull,0x07C00000ull},{0xE8C00000ull,0x07C00000ull},{0xF0800000ull,0x07C00000ull},{0xF8400000ull,0x07BFE000ull}};
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows2G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x40000000ull},{0x60000000ull,0x0AAA9000ull},{0x6AAA9000ull,0x0AAA9000ull},{0x75552000ull,0x0AAA9000ull}};
inline constexpr NativeAdrenoClientWindow NativeAdrenoClientWindows16G[NativeAdrenoMaxClients]={
    {0x20000000ull,0x60000000ull},
    {0x80000000ull,0x20000000ull},{0xA0000000ull,0x20000000ull},{0xC0000000ull,0x20000000ull},
    {0xE0000000ull,0x1C000000ull},
    {0x100000000ull,0x1C000000ull},{0x11C000000ull,0x1C000000ull},{0x138000000ull,0x1C000000ull},{0x154000000ull,0x1C000000ull},
    {0x170000000ull,0x1C000000ull},{0x18C000000ull,0x1C000000ull},{0x1A8000000ull,0x1C000000ull},{0x1C4000000ull,0x1C000000ull},
    {0x1E0000000ull,0x1C000000ull},
    {0x200000000ull,0x1C000000ull},{0x21C000000ull,0x1C000000ull},{0x238000000ull,0x1C000000ull},{0x254000000ull,0x1C000000ull},
    {0x270000000ull,0x1C000000ull},{0x28C000000ull,0x1C000000ull},{0x2A8000000ull,0x1C000000ull},{0x2C4000000ull,0x1C000000ull},
    {0x2E0000000ull,0x1C000000ull},
    {0x300000000ull,0x1C000000ull},{0x31C000000ull,0x1C000000ull},{0x338000000ull,0x1C000000ull},{0x354000000ull,0x1C000000ull},
    {0x370000000ull,0x1C000000ull},{0x38C000000ull,0x1C000000ull},{0x3A8000000ull,0x1C000000ull},{0x3C4000000ull,0x1C000000ull},
    {0x3E0000000ull,0x1FFFE000ull}};
/* Whether windows are page aligned and disjoint inside [base, end), and the slots without a window come after the
 * last one with a window. */
constexpr bool NativeAdrenoClientWindowsValid(const NativeAdrenoClientWindow *windows,uint64_t base,uint64_t end)
{
    bool closed=false;
    for(unsigned s=0;s<NativeAdrenoMaxClients;++s) {
        const auto &window=windows[s];
        if(!window.bytes) {closed=true;continue;}
        if(closed || window.start<base || window.start>=end || window.bytes>end-window.start || ((window.start|window.bytes)&0xFFFull))
            return false;
        for(unsigned previous=0;previous<s;++previous) {
            const auto &other=windows[previous];
            if(window.start<other.start+other.bytes && other.start<window.start+window.bytes)return false;
        }
    }
    return true;
}
static_assert(NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows4G,0x20000000ull,0xFFFFE000ull) &&
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows2G,0x20000000ull,0x80000000ull) &&
              NativeAdrenoClientWindowsValid(NativeAdrenoClientWindows16G,0x20000000ull,0x3FFFFE000ull) &&
              NativeAdrenoClientWindows4G[11].start+NativeAdrenoClientWindows4G[11].bytes==0xFFFFE000ull &&
              NativeAdrenoClientWindows4G[0].bytes==0x60000000ull && !NativeAdrenoClientWindows4G[12].bytes &&
              NativeAdrenoClientWindows16G[NativeAdrenoMaxClients-1].start+NativeAdrenoClientWindows16G[NativeAdrenoMaxClients-1].bytes==
              0x3FFFFE000ull &&
              NativeAdrenoClientWindows16G[0].bytes==0x60000000ull && NativeAdrenoLargeSlots<NativeAdrenoMaxClients,"client windows");
/* The table for the aperture the published DeviceInfo describes (va_start + va_size; 0 = none: the 4 GiB one): above 4 GiB the 16 GiB
 * table, above 2 GiB the 4 GiB one, else the 2 GiB one. */
static inline const NativeAdrenoClientWindow *NativeAdrenoClientWindowsFor(uint64_t va_end)
{
    if(!va_end)return NativeAdrenoClientWindows4G;
    return va_end>0x100000000ull?NativeAdrenoClientWindows16G:va_end>0x80000000ull?NativeAdrenoClientWindows4G:NativeAdrenoClientWindows2G;
}
/* The windows a table has (the slots that can ever be handed out). */
static inline unsigned NativeAdrenoClientWindowCount(const NativeAdrenoClientWindow *windows)
{
    unsigned count=0;
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)if(windows[s].bytes)++count;
    return count;
}
/* The end (exclusive) of the highest window of a table: it must lie inside the GPU's input range. */
static inline uint64_t NativeAdrenoClientWindowsEnd(const NativeAdrenoClientWindow *windows)
{
    uint64_t end=0;
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)
        if(windows[s].bytes && windows[s].start+windows[s].bytes>end)end=windows[s].start+windows[s].bytes;
    return end;
}
/* The slot whose window holds a GPU address (the page-fault attribution of ARCHITECTURE 4.12.3); NativeAdrenoMaxClients for an
 * address no window holds (the kernel range below 0x20000000 among them). */
static inline unsigned NativeAdrenoClientSlotAt(const NativeAdrenoClientWindow *windows,uint64_t address)
{
    for(unsigned s=0;windows && s<NativeAdrenoMaxClients;++s)
        if(address>=windows[s].start && address-windows[s].start<windows[s].bytes)return s;
    return NativeAdrenoMaxClients;
}
#endif
/* Process lists, comma separated. NativeAdrenoSandboxGrantList is the accelerator's NativeSandboxGrantProcess (Adreno830Start.cpp
 * kMetalPrepare): the processes whose open of the accelerator the kernel (zzw-native-adreno-sandbox-grant.patch) grants in place of the
 * sandbox's verdict, i.e. every process the seed's NativeAdrenoMetal.clients lists besides the render server; a listed process the grant
 * leaves out may be refused by its own profile and then has no device either. The poster extensions are the ones whose 21H461 code
 * creates a Metal device: MTLCreateSystemDefaultDevice in the executable (AegirPoster, MercuryPosterExtension, MonogramPosterExtension,
 * WeatherPoster) or in its poster framework (HelloPoster; WatchFacesWallpaperSupport for KaleidoscopePoster, PridePosterExtension,
 * RhizomePoster, ExtragalacticPoster; PhotosUIPrivate / PhotoImaging for the two photo providers; PaperBoardUI for LegacyPoster), Core
 * Image (KaleidoscopePoster), SpriteKit (EmojiPoster) or SceneKit (AvatarKit). Gradient, Unity, Clock, Collections and Infograph posters
 * reach no Metal device in their code and are left out. */
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the macOS Metal clients in place of iPadOS's. The render server is WindowServer (NativeAdrenoPublish.cpp
 * kRenderServer); the others are the clients that hold a device for the whole session (the Dock, the wallpaper agent,
 * iconservicesagent) and the rest of the session's system clients (Finder, loginwindow, Control Centre, Notification Centre with its
 * widgets, the window manager, SystemUIServer, Spotlight, the Safari/WebKit GPU process, the widget renderer chronod). The list only
 * decides the sandbox grant: every process gets a place like any other (NativeAdrenoPlaceMap). proc_selfname gives at most 16
 * characters (MAXCOMLEN): "com.apple.WebKit.GPU" is matched on its first 16. */
inline constexpr char NativeAdrenoSandboxGrantList[]=
    "WindowServer,Dock,WallpaperAgent,iconservicesagent,Finder,loginwindow,ControlCenter,NotificationCenter,WindowManager,"
    "SystemUIServer,Spotlight,com.apple.WebKit.GPU,chronod,universalaccessd,screencaptureui";
#else
inline constexpr char NativeAdrenoSandboxGrantList[]=
    "backboardd,iconservicesagent,WidgetRenderer_Default,PosterBoard,AegirPoster,KaleidoscopePoster,PhotosPosterProvider,"
    "AmbientPhotoFramePosterProvider,MercuryPosterExtension,MonogramPosterExtension,HelloPosterExtension,PridePosterExtension,"
    "RhizomePoster,ExtragalacticPoster,EmojiPosterExtension,AvatarPosterExtension,WeatherPoster,LegacyPoster";
/* The processes whose connections prefer a large window (slots 1..NativeAdrenoLargeSlots): the long-lived clients that had 682 MiB
 * windows before (R1: widgets blank in 170 MiB; int-198: iconservicesagent reached 128 MiB). */
inline constexpr char NativeAdrenoLargeClientList[]="WidgetRenderer_Default,PosterBoard,iconservicesagent";
#endif
/* The accelerator's NativeSandboxGrantAll (2026-10-30): with the optional XNU patch zzwc-native-adreno-sandbox-grant-all.patch every
 * process's open of this accelerator's user client is granted in place of its sandbox's verdict (setting its properties is not), so
 * an app or extension the plugin's NativeAdrenoMetal.clients names by class (@apps, @extensions) is never refused by a profile that
 * does not name AGXDeviceUserClient. Without that patch the property is inert and only NativeAdrenoSandboxGrantList is granted. Which
 * processes get a device stays the plugin's rule. */
inline constexpr bool NativeAdrenoSandboxGrantAll=true;
/* Whether a comma-separated list names a process, as proc_selfname copied its name into a buffer of capacity bytes (at most capacity - 1
 * characters): an entry shorter than that must equal the whole name, a longer one is compared over what the buffer holds. This is the
 * kernel grant's own rule with capacity 17 (zzw-native-adreno-sandbox-grant.patch); the publish shell uses its 20-byte name buffer. */
static inline bool NativeAdrenoListNamesProcess(const char *list,const char *name,size_t capacity)
{
    if(!list || !name || capacity<2)return false;
    for(const char *at=list;*at;) {
        size_t length=0;
        while(at[length] && at[length]!=',')++length;
        const size_t compared=length<capacity-1?length:capacity-1;
        size_t same=0;
        while(same<compared && name[same]==at[same])++same;
        if(length && same==compared && (length>=capacity-1 || !name[length]))return true;
        at+=length+(at[length]==','?1:0);
    }
    return false;
}
#ifndef ADRENO830_MACOS
/* The slot a new GPU connection takes (ARCHITECTURE 6.2): slot 0 (the render server's window) for the render server when free; the
 * render server's second connection and NativeAdrenoLargeClientList a free large slot (1..NativeAdrenoLargeSlots), else a small one. A
 * small-class process the grant list names (listed: NativeAdrenoSandboxGrantList, the poster extensions) a free small slot, else
 * borrows a free large one. Any other process (an app or extension the plugin admits by class, 2026-10-30) only a small slot, and only
 * while more than NativeAdrenoListedSmallKeep4G (the 4 GiB table's eight) or NativeAdrenoListedSmallKeep16G (the 16 GiB table's 28)
 * of them are free: the listed clients always find a window however many apps hold one (with apps in every small slot the
 * lock-screen poster could not get a device and went black). The 2 GiB table has no small window: only listed processes get one of
 * slots 1-3 there. NativeAdrenoMaxClients when nothing is free for the connection. Slot 0 is never another process's. */
static inline unsigned NativeAdrenoListedSmallKeep(const NativeAdrenoClientWindow *windows)
{
    return windows==NativeAdrenoClientWindows16G?unsigned(NativeAdrenoListedSmallKeep16G):unsigned(NativeAdrenoListedSmallKeep4G);
}
static inline unsigned NativeAdrenoClientSlotFor(bool render_server,bool large,bool listed,const NativeAdrenoClientWindow *windows,
    const bool taken[NativeAdrenoMaxClients])
{
    if(!windows || !taken)return NativeAdrenoMaxClients;
    if(render_server && windows[0].bytes && !taken[0])return 0;
    unsigned first_large=NativeAdrenoMaxClients,first_small=NativeAdrenoMaxClients,small_free=0;
    for(unsigned s=1;s<NativeAdrenoMaxClients;++s) {
        if(!windows[s].bytes || taken[s])continue;
        if(s<=NativeAdrenoLargeSlots) {if(first_large==NativeAdrenoMaxClients)first_large=s;}
        else {if(first_small==NativeAdrenoMaxClients)first_small=s;++small_free;}
    }
    if(render_server || large)return first_large<NativeAdrenoMaxClients?first_large:first_small;
    if(listed)return first_small<NativeAdrenoMaxClients?first_small:first_large;
    return small_free>NativeAdrenoListedSmallKeep(windows)?first_small:unsigned(NativeAdrenoMaxClients);
}
/* The shell's view of those tables: the interface of macOS's map (NativeAdrenoPlaces.h). */
class NativeAdrenoPlaceMap final {
    const NativeAdrenoClientWindow *windows_=nullptr;
public:
    NativeAdrenoPlaceMap()=default;
    explicit NativeAdrenoPlaceMap(uint64_t aperture_end):windows_(NativeAdrenoClientWindowsFor(aperture_end)) {}
    unsigned count() const {return NativeAdrenoClientWindowCount(windows_);}
    NativeAdrenoClientWindow window(unsigned place) const {return place<count()?windows_[place]:NativeAdrenoClientWindow{};}
    unsigned at(uint64_t address) const
    {
        const unsigned slot=NativeAdrenoClientSlotAt(windows_,address);
        return slot<NativeAdrenoMaxClients?slot:unsigned(NativeAdrenoNoPlace);
    }
    uint64_t windowsEnd() const {return NativeAdrenoClientWindowsEnd(windows_);}
    template<class Free> unsigned pick(bool render_server,const char *name,Free free) const
    {
        bool taken[NativeAdrenoMaxClients]={};
        for(unsigned s=0;s<NativeAdrenoMaxClients;++s)taken[s]=!windows_ || !windows_[s].bytes || !free(s);
        const unsigned slot=NativeAdrenoClientSlotFor(render_server,NativeAdrenoListNamesProcess(NativeAdrenoLargeClientList,name,20),
            NativeAdrenoListNamesProcess(NativeAdrenoSandboxGrantList,name,20),windows_,taken);
        return slot<NativeAdrenoMaxClients?slot:unsigned(NativeAdrenoNoPlace);
    }
};
#endif
/* An out-of-window fault may be attributed to the single window named by the active BR/BV IB bases. */
static inline unsigned NativeAdrenoFaultIbSlot(const NativeAdrenoPlaceMap &places,unsigned farSlot,const uint64_t (&ibs)[4])
{
    if(farSlot!=NativeAdrenoNoPlace)return NativeAdrenoNoPlace;
    unsigned owner=NativeAdrenoNoPlace;
    for(uint64_t base:ibs) {
        const unsigned slot=base?places.at(base):unsigned(NativeAdrenoNoPlace);
        if(slot==NativeAdrenoNoPlace)continue;
        if(owner!=NativeAdrenoNoPlace && owner!=slot)return NativeAdrenoNoPlace;
        owner=slot;
    }
    return owner;
}
/* What the jobs in flight at a CB0 page fault say next to its FAR window (M14 P0, ARCHITECTURE 4.12.3): a verdict that is counted
 * (native_adreno_fault_attribution, the meter line's pf), never charged. ranges: the client ranges of the jobs in (completed, issued] of
 * the ring the CP ran, as the interrupt's top half read them (NativeAdrenoSubmit::rangesInFlight; known: that answer exists). Every client switch drains the ring, so
 * one connection alone in flight is normally the one whose job made the access: alike, it is the connection whose window holds FAR
 * (far_slot); apart, it is another one, or FAR lies in no window (far_slot NativeAdrenoNoPlace: the kernel range, a free window);
 * undecided, nothing or several connections were in flight or the history cannot say; polled, the poll found the fault (no fences at
 * the fault: the annibale profile without 710). Apart is no proof against anybody: the faulting job may complete in the microseconds
 * before the top half reads the fences (terminate mode with HUPCF runs it to its end) and leave another connection's job alone in
 * flight, an SQE prefetch into the kernel range is nobody's (R2 cp-zap), and the kernel's own client shares range 0 with slot 0. */
enum NativeAdrenoFaultVerdict : uint32_t {NativeAdrenoFaultAlike,NativeAdrenoFaultApart,NativeAdrenoFaultUndecided,NativeAdrenoFaultPolled,
                                          NativeAdrenoFaultVerdicts};
static inline NativeAdrenoFaultVerdict NativeAdrenoFaultVerdictFor(unsigned far_slot,bool sampled,bool known,const NativeAdrenoRanges &ranges)
{
    if(!sampled)return NativeAdrenoFaultPolled;
    const uint32_t only=known?ranges.only():UINT32_MAX;
    if(only==UINT32_MAX)return NativeAdrenoFaultUndecided;
    return only==far_slot?NativeAdrenoFaultAlike:NativeAdrenoFaultApart;
}
/* native_adreno_note_page_fault's attribution: the place whose window holds far (none before the shell published: an empty map) is the
 * one charged, as before M14; the verdict above, from the submit object's fence history (null: no answer), goes to
 * counts[NativeAdrenoFaultVerdicts]. Returns that place, NativeAdrenoNoPlace for nobody. Thread context (the history takes the Ring
 * lock). */
template<class Places,class Submit>
static inline unsigned NativeAdrenoFaultNote(const Places &places,const Submit *submit,uint64_t far,uint8_t ring,
    uint32_t completed,uint32_t issued,bool sampled,volatile uint32_t *counts)
{
    const unsigned slot=places.at(far);
    NativeAdrenoRanges ranges;
    const bool known=sampled && submit && submit->rangesInFlight(ring,completed,issued,&ranges)==kIOReturnSuccess;
    const NativeAdrenoFaultVerdict verdict=NativeAdrenoFaultVerdictFor(slot,sampled,known,ranges);
    counts[verdict]=counts[verdict]+1;
    return slot;
}
/* Why an open found no place, in one log line (adreno830_status_diag_lines, ARCHITECTURE 6.2): the process, the places held by live
 * connections and by orphans (closed, their jobs or mappings still draining) and the places there are. "+<n>" counts the lines the rate
 * limit dropped since the last one. NativeAdrenoSlotLogDue is the rate limit: one line per 5 s, 40 a boot, so a crash loop's opens
 * cannot fill the events ring. Who holds the places is machdep.piano_gpu_refusals' residency rows. */
enum : unsigned {NativeAdrenoSlotLineBytes=112,NativeAdrenoSlotLogLines=40};
enum : uint64_t {NativeAdrenoSlotLogUs=5000000};
struct NativeAdrenoSlotLog {uint64_t next_us;uint32_t lines,skipped;};
static inline bool NativeAdrenoSlotLogDue(NativeAdrenoSlotLog *log,uint64_t now_us)
{
    if(log->lines>=NativeAdrenoSlotLogLines || now_us<log->next_us) {++log->skipped;return false;}
    ++log->lines;log->next_us=now_us+NativeAdrenoSlotLogUs;
    return true;
}
static inline void NativeAdrenoSlotLine(char *line,const char *name,unsigned live,unsigned orphans,unsigned places,uint32_t skipped)
{
    size_t at=0;
    const auto put=[&](char c) {if(at+1<NativeAdrenoSlotLineBytes)line[at++]=c;};
    const auto text=[&](const char *s,size_t limit) {for(size_t i=0;s && i<limit && s[i];++i)put(s[i]);};
    const auto number=[&](uint32_t value) {
        char digits[10];
        unsigned n=0;
        do {digits[n++]=char('0'+value%10);value/=10;} while(value);
        while(n)put(digits[--n]);
    };
    text("gpu noslot ",11);
    text(name,19);
    text(" live ",6);number(live);
    text(" orphans ",9);number(orphans);
    text(" of ",4);number(places);
    if(skipped) {text(" +",2);number(skipped);}
    line[at]=0;
}
/* The first mapping of a boot that reaches past 4 GiB (end, the connection's windowPeak(), is exclusive): the line a page fault or a broken
 * picture has to be read against. The address decides, not the slot: a mapping that ends at 4 GiB is below the line, and one that crosses it counts.
 * "gpu va past 4 GiB: <process> slot <n> iova 0x<mapping> end 0x<end>", at most 96 characters. */
enum : uint64_t {NativeAdrenoVa4G=UINT64_C(0x100000000)};
enum : unsigned {NativeAdrenoPast4GLineBytes=100};
static inline bool NativeAdrenoPast4G(uint64_t end) {return end>NativeAdrenoVa4G;}
static inline void NativeAdrenoPast4GLine(char *line,const char *name,unsigned slot,uint64_t iova,uint64_t end)
{
    size_t at=0;
    const auto put=[&](char c) {if(at+1<NativeAdrenoPast4GLineBytes)line[at++]=c;};
    const auto text=[&](const char *s,size_t limit) {for(size_t i=0;s && i<limit && s[i];++i)put(s[i]);};
    const auto hex=[&](uint64_t value) {
        text("0x",2);
        unsigned shift=60;
        while(shift && !(value>>shift))shift-=4;
        for(;;shift-=4) {
            put("0123456789abcdef"[(value>>shift)&15]);
            if(!shift)break;
        }
    };
    text("gpu va past 4 GiB: ",19);
    text(name,19);
    text(" slot ",6);
    unsigned unit=1;
    while(slot/unit>=10)unit*=10;
    for(;unit;unit/=10)put(char('0'+slot/unit%10));
    text(" iova ",6);hex(iova);
    text(" end ",5);hex(end);
    line[at]=0;
}
/* Called under the registry lock. With zero recoveries this is the kext12 mount order:
 * wait out an active close/reset, check admission, then sweep once and refuse a pinned slot 0.
 * Only a slot-0 orphan that actually survived a reset may need another wait for VM teardown. */
template<class Blocked,class Refusal,class Reap,class RenderOrphan,class Sleep>
static inline IOReturn NativeAdrenoPrepareMount(Blocked blocked,Refusal refusal,Reap reap,
    RenderOrphan renderOrphan,Sleep sleep,const char *&why,bool &orphanBusy)
{
    bool expired=false;
    for(;;) {
        while(!expired && blocked())expired=!sleep();
        if(IOReturn status=refusal())return status;
        if(blocked()) {why="GPU recovery is still in progress";return kIOReturnBusy;}
        reap();
        const NativeAdrenoStatus *orphan=renderOrphan();
        if(!orphan)return kIOReturnSuccess;
        if(!orphan->suspends() || expired) {
            orphanBusy=true;
            why="render-server slot still holds an orphan";
            return kIOReturnBusy;
        }
        expired=!sleep();
    }
}
/* The open policy of ARCHITECTURE 4.13.4 and 6.2 for a GPU connection: a global device loss refuses it (a page fault never does);
 * limit (sheng-gpu-metal-opens, 0 = unlimited) caps the connections granted to one process name since its last healthy one; there is
 * no other per-process cap, only the places there are (NativeAdrenoPlaceMap::count). Hangs are held against the connection that
 * caused them (NativeAdrenoStatus::noteHang), never against a new one of the same name. 0 = admit. */
static inline IOReturn NativeAdrenoOpenRefusal(bool device_lost,unsigned limit,unsigned opens_so_far)
{
    if(device_lost)return NativeAdrenoReturnNotResponding;
    if(limit && opens_so_far>=limit)return kIOReturnBusy;
    return kIOReturnSuccess;
}
/* One row of the publish shell's per-name table (native_adreno_client_log, NativeAdrenoPublish.cpp): the process name as the shell's
 * 20-byte buffer holds it, opens granted, refused, closes, the slot of its live connection (NativeAdrenoNoPlace: none), the highest GPU address its
 * mappings reached (MiB), its last refusal, the GPU hangs its jobs caused (a record, no limit), and the opens since its last
 * healthy connection. */
struct NativeAdrenoClientRecord {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal, hangs, streak;};
/* Whether a row holds name (compared as strncmp over the row's 20 bytes). */
static inline bool NativeAdrenoClientRecordIs(const NativeAdrenoClientRecord &row,const char *name)
{
    for(size_t i=0;i<sizeof row.name;++i) {
        if(row.name[i]!=name[i])return false;
        if(!name[i])return true;
    }
    return true;
}
/* The row of a process name among count rows: its own, else the first unused one, else (every row used: every app may be a client
 * since 2026-10-30) the row of a name with no live connection (live(name) false: no connection or orphan holds a slot) and no hang,
 * the one with the fewest opens first, cleared for name. A row charged with hangs is never given up, so the record of who hung
 * the GPU stays whole however many other names opened since, nor is a row of a live name. live() (the shell walks its places) is asked only with every row used: a name's own row, which every BoMap
 * looks up under g.lock, and an unused one are found without it. Null only when every row is live or charged. rows is anything indexed
 * by a number (an array, the shell's growing table); the caller serialises it (the shell's g.lock). */
template<class Rows,class Live>
static inline NativeAdrenoClientRecord *NativeAdrenoClientRecordFor(Rows &&rows,size_t count,const char *name,Live live)
{
    if(!name)return nullptr;
    NativeAdrenoClientRecord *unused=nullptr,*idle=nullptr;
    for(size_t i=0;i<count;++i) {
        NativeAdrenoClientRecord &row=rows[i];
        if(!row.name[0]) {if(!unused)unused=&row;continue;}
        if(NativeAdrenoClientRecordIs(row,name))return &row;
    }
    for(size_t i=0;!unused && i<count;++i) {
        NativeAdrenoClientRecord &row=rows[i];
        if(!row.hangs && (!idle || row.opens<idle->opens) && !live(row.name))idle=&row;
    }
    NativeAdrenoClientRecord *row=unused?unused:idle;
    if(!row)return nullptr;
    *row=NativeAdrenoClientRecord{};
    for(size_t n=0;n+1<sizeof row->name && name[n];++n)row->name[n]=name[n];
    row->slot=NativeAdrenoNoPlace;
    return row;
}

/* The display hand-off methods forwarded unchanged to the presenter (NGP_METHOD 0..6 = MODE, PRESENT, WAIT_SWAP, COMPLETE_SWAP,
 * BAND (M9), WAIT_SWAP2 (M12), HOLD (2026-12-14: NativeGopDisplay's GopDisplayHold.h, the render server's display holds)), without
 * any GPU lock; memory type NativeAdrenoScanoutType is the scanout. SURFACE_SHOWN (7, W-220) is one of them to its caller, but answered
 * here: the record of an imported surface is ours (NativeAdrenoSurfaceShown). */
enum : uint32_t {NativeAdrenoHandoffBase=0x7000,NativeAdrenoHandoffLast=0x7007,NativeAdrenoScanoutType=0x5343,
                 NativeAdrenoHandoffOpenType=0x4148};
/* The frontend's second (2026-11-01): the render server's record for the per-second line (Adreno830StatusFrontend, AdrenoMetal's
 * FrontendSecond.h), a tunnelled method on any of its connections. Only from the render server; kIOReturnUnsupported without the line, which
 * ends the plugin's sender for good. */
enum : uint32_t {NativeAdrenoFrontendMethod=0x7101};
/* Whether a tunnelled method number is a display hand-off method (0x7000..0x7007; M9 widened the range from 0x7003, the hold to 0x7006). */
static inline bool NativeAdrenoIsHandoffMethod(uint32_t method)
{
    return method>=NativeAdrenoHandoffBase && method<=NativeAdrenoHandoffLast;
}

#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the GPU events of a session on the console (NativeAdrenoPublish.cpp through boot_progress_gpu_event, which
 * the board prints whatever the trace and status settings are): a call that failed, an open refused, a recovery, a page fault, the
 * device lost, the clients. The status rows and the minute's meter line carry counters; these lines name the process, the ABI method and
 * the IOReturn. */
/* The ABI method's name (NativeAdrenoABI.h), null for a number it has not got. */
static inline const char *NativeAdrenoMethodName(uint32_t method)
{
    static const char *const names[]={nullptr,"Query","BoAlloc","BoMap","BoFree",nullptr,"WaitFence","GetTimestamp","GetStatus",
                                      "SetMetadata","GetMetadata","CreateQueue","CloseQueue","BoCpuMap","BoCpuUnmap","GetDeviceInfo",
                                      "BoImport","SetPriority","Note",nullptr,"GetSurfaceGen","BoSetPurgeable",
                                      "GetTransientInfo","SubmitJob","PerfCounters","BoBind","ComputeHold"};
    return method<sizeof names/sizeof names[0]?names[method]:nullptr;
}
/* IOReturn.h's name of the codes the shell and its core answer, null for another. */
static inline const char *NativeAdrenoReturnName(IOReturn status)
{
    switch(uint32_t(status)) {
    case 0xe00002bdu: return "NoMemory";
    case 0xe00002beu: return "NoResources";
    case 0xe00002c1u: return "NotPrivileged";
    case 0xe00002c2u: return "BadArgument";
    case 0xe00002c5u: return "ExclusiveAccess";
    case 0xe00002c7u: return "Unsupported";
    case 0xe00002c8u: return "VMError";
    case 0xe00002c9u: return "InternalError";
    case 0xe00002cau: return "IOError";
    case 0xe00002d5u: return "Busy";
    case 0xe00002d6u: return "Timeout";
    case 0xe00002d8u: return "NotReady";
    case 0xe00002dbu: return "NoSpace";
    case 0xe00002e2u: return "NotPermitted";
    case 0xe00002f0u: return "NotFound";
    case 0xe00002ebu: return "Aborted";
    case 0xe00002edu: return "NotResponding";
    default: return nullptr;
    }
}
/* The answers Turnip's darwin backend expects and handles (a fence wait's slice that timed out, a full ring and a BO still in use, both
 * tried again, no status counters): not events. Everything else a method answers but success is one. */
static inline bool NativeAdrenoCallRoutine(uint32_t method,IOReturn status)
{
    return !status || (method==6 /* WaitFence */ && uint32_t(status)==0xe00002d6u) ||
           ((method==NativeAdrenoMethodSubmitJob || method==NativeAdrenoMethodBoFree || method==NativeAdrenoMethodBoBind) &&
            uint32_t(status)==0xe00002d5u) ||
           (method==8 /* GetStatus */ && uint32_t(status)==0xe00002c7u);
}
/* How often a repeated event is written: its first time, then at its 10th, 100th, 1000th, ... occurrence with the count, so a failure
 * that repeats every frame stays visible at the cost of a line per decade. The keys are (process name, kind, status); with every key
 * used, a new one is counted in the table's overflow and written by the same rule. Under the caller's lock.
 * UniXNU-piano (2026-11-12): a key also holds the process id of its last occurrence, and another process of the same name starts its
 * count again: WindowServer's second instance (desk-dev, 17:33:58) failed every BoAlloc unseen, its predecessor's count being past
 * 10000 already. `pid` 0 (an event of no process) never restarts. */
enum : unsigned {NativeAdrenoEventKeys=64};
struct NativeAdrenoEventKey {char name[20];uint32_t kind,status,count;int32_t pid;};
struct NativeAdrenoEventTable {NativeAdrenoEventKey keys[NativeAdrenoEventKeys];uint32_t others;};
static inline bool NativeAdrenoEventDecade(uint64_t count)
{
    uint64_t mark=1;
    while(mark<count)mark*=10;
    return count && mark==count;
}
/* Counts one occurrence of (name, kind, status); returns its count when its line is due, else 0. */
static inline uint32_t NativeAdrenoEventNote(NativeAdrenoEventTable *table,const char *name,uint32_t kind,uint32_t status,
    int32_t pid=0)
{
    if(!table)return 0;
    if(!name)name="";
    const auto same=[&](const NativeAdrenoEventKey &key) {   /* over the 19 characters a key keeps */
        for(size_t i=0;i+1<sizeof key.name;++i) {
            if(key.name[i]!=name[i])return false;
            if(!name[i])return true;
        }
        return true;
    };
    unsigned i=0;
    while(i<NativeAdrenoEventKeys && table->keys[i].count && !(table->keys[i].kind==kind && table->keys[i].status==status && same(table->keys[i])))
        ++i;
    uint32_t count;
    if(i<NativeAdrenoEventKeys) {
        NativeAdrenoEventKey &key=table->keys[i];
        if(!key.count) {
            size_t n=0;
            for(;n+1<sizeof key.name && name[n];++n)key.name[n]=name[n];
            key.name[n]=0;
            key.kind=kind;key.status=status;key.pid=pid;
        } else if(pid && key.pid!=pid) {key.count=0;key.pid=pid;}   /* another process of this name: its own first time */
        count=++key.count;
    } else count=++table->others;
    return NativeAdrenoEventDecade(count)?count:0;
}
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* S9 (ARCHITECTURE 3.3): publishes NativeAdrenoGpuPublished ("NativeAdrenoGpu") once. Everything passed in must outlive the system
 * and be attached to the live GPU context; output_bits is IDR2.OAS (36), input_bits the GPU context's input size (48 on macOS;
 * 32, or 34 for the 16 GiB aperture, upstream: NativeAdrenoGpuContext::inputBits()), which the client windows of the DeviceInfo VA must fit. The shared submit
 * object gets the shell's Ring/Memory locks here (M10), so nothing may use it concurrently from now on except through the shell or
 * with those locks.
 * Fence waits (WaitFence, and the submit retry of a caller with nothing in flight) sleep in the ring's completion wait without
 * any lock of the shell (NativeAdrenoRing::observeFence): A830Fence::wait once the orchestrator installed it as the ring's waiter
 * (NativeAdrenoRing::setWaiter, ARCHITECTURE 4.13.3), else polling with the clock's idle hook. */
IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,A830Rings *rings,
    const NativeAdrenoRingClock *clock,const A830GpuClock *gpu_clock,const NativeAdrenoAbiDeviceInfo *info,
    uint32_t input_bits,uint32_t output_bits);
/* The two hooks Adreno830Status.cpp calls (weak empty defaults there, the definitions here; thread context, never a hot path):
 * the status block as the OSData property "Adreno830Status" of NativeAdrenoGpuPublished whenever its rows changed (a no-op
 * before S9; ARCHITECTURE 8.2), and rows 1-3 of the pagani-gpu-status=3 page (ARCHITECTURE 8.4): the plugin's latest report
 * line, its Turnip-phase line, and "CLI o<opens> c<calls> s<last status> NGP <offers>/<done>/<fail>"; returns the rows
 * filled (3), or 0 while no plugin reached the driver (the diagnostic page stays). Each row NUL-terminated, <= 66 characters. */
void native_adreno_publish_status(const Adreno830Status *status);
unsigned native_adreno_report_rows(char rows[3][68]);
#ifdef ADRENO830_MACOS
/* UniXNU-piano (docs/power.md "Idle wakeups by driver"): the render server's mailbox server's pace (board/PianoGpuIdle.h): poll keeps
 * the 1 ms / 16 ms poll of before; dark_ms the wait while the display is off (0: none). And the display's state, from the board's
 * follower of NativeGopDisplay's piano-display-power (any context). */
void native_adreno_mailbox_pace(bool poll,uint32_t dark_ms);
void native_adreno_mailbox_display(bool dark);
#endif
/* The coherence level the plugin may rely on (NativeAdrenoCoherentImports, user-space patch M8, ARCHITECTURE 4.14.1): the VM's
 * effective level (NativeAdrenoVm::coherence(): 0 none, 1 GPU-read-only imports coherent after V9a, 2 also GPU-written imports after
 * V9b/V9c with pagani-gpu-coherent=2), never above 1 unless the published DeviceInfo carries NativeAdrenoDeviceCachedCoherent. */
uint32_t native_adreno_coherent_imports(void);
/* gpu-gap A (20261130-ui-perf/ANALYSIS.md): the display's fence wait on the completion event, its own timeout as the bound
 * (NativeAdrenoPublish.cpp; the board's callPlatformFunction "native-adreno-fence-event-wait" runs it). kIOReturnUnsupported
 * before the fence started. */
IOReturn native_adreno_fence_event_wait(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake=nullptr);
IOReturn native_adreno_display_fence_watch(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake=nullptr);
/* Per-surface GPU fence (NativeAdrenoSurfaceFence.h, NativeAdrenoPublish.cpp; the board's callPlatformFunction
 * "native-adreno-surface-fences-v2": param1 = uint64_t *firstPa, param2 = NativeAdrenoSurfaceFenceReply *). */
extern "C" bool native_adreno_fence_sequence(uint64_t *issued,uint64_t *completed);
extern "C" IOReturn native_adreno_surface_fences(uint64_t firstPa,NativeAdrenoSurfaceFenceReply *reply);
/* The promise behind the plugin's seed rule (AdrenoMetal SurfaceMaintenance.h, METAL2VULKAN_SURFACE_CLEAN=seed), a property of the accelerator and
 * the published service, value 1: NativeAdrenoVm's map path cleans a non-coherent import through its physical pages, invalidating
 * writable imports too, after the pin and before the GPU can see them (ARCHITECTURE 4.14.1). This describes the initial mapping.
 * Coherence for subsequent CPU and GPU accesses is advertised separately through NativeAdrenoCoherentImports. */
#define NativeAdrenoImportCleanKey "NativeAdrenoImportClean"
/* The accelerator's "gpu-core-count", the number Apple's AGXAccelerator entry carries (IORegistryEntrySearchCFProperty of the
 * AGXAccelerator service: PyTorch's MPS device, system_profiler). The Adreno 830's shader processors: Mesa's freedreno_devices.py
 * gives it six CCUs and one SP per CCU, in three slices. The Metal device's gpuCoreCount answers the same number. */
#define NativeAdrenoGpuCoreCountKey "gpu-core-count"
#define NativeAdrenoGpuCoreCount 6ULL
/* Immutable first capacity refusal of each place and method (BoAlloc/BoImport/BoMap), independent of unified-log decoding.
 * entry is place*3 + method index, row is 0..9. Returns 0 for an empty entry; no driver locks are taken by the reader. */
enum : unsigned {NativeAdrenoFailureRows=10};
int native_adreno_failure_line(unsigned entry,unsigned row,char *line,size_t size);
/* The connections' places now, for the board's machdep.piano_gpu_places (one consistent answer under the registry's lock; all zero
 * before S9): live connections, orphans (closed ones whose jobs or mappings still drain), the most live at once, the opens refused
 * because every place was taken, the places there are (the hardware limit: the GPU SMMU's input size over the windows), the places
 * the registry has memory for so far, the GPU's input bits, the bytes the registry and the live connections' tables hold, and an
 * ordinary place's window in MiB. */
/* table_kib: what the table budget holds now (NativeAdrenoTableBudget.h; every connection's tables and fixed objects, the registry),
 * table_limit_kib its share of max_mem, table_peak_kib the most it held, table_refused its refusals. memory_*: the same of the memory the
 * connections' buffers and imports hold wired (NativeAdrenoGpuBudget.h). */
struct NativeAdrenoPlacesNow {uint32_t live,orphans,peak,refused,places,backed,input_bits,table_kib,window_mib,table_limit_kib,table_peak_kib,table_refused,
    memory_mib,memory_limit_mib,memory_peak_mib,memory_refused;};
void native_adreno_places_now(NativeAdrenoPlacesNow *out);
/* The memory budget's limit (NativeAdrenoGpuBudget.h), for the board's machdep.piano_gpu_memory_limit_mib: what it is now and the range
 * a new one may have, in MiB (all zero before S9); and a new one, false outside that range or before S9. Lock free. */
struct NativeAdrenoMemoryLimit {uint32_t now_mib,least_mib,most_mib,used_mib;};
void native_adreno_memory_limit(NativeAdrenoMemoryLimit *out);
bool native_adreno_set_memory_limit(uint32_t mib);
/* Active/orphan connection or the last completed connection in each place (below NativeAdrenoPlacesNow::backed). Byte counts are in bytes, including the VM hole. */
enum : unsigned {NativeAdrenoResidencyLineBytes=384};
int native_adreno_residency_line(unsigned slot,bool closed,char *line,size_t size);
/* Connections opened and closed so far, and the published service (null before S9). */
uint32_t native_adreno_publish_stats(uint32_t *closed);
IOService *native_adreno_published_service(void);
/* IOService::newUserClient of both services (provider = the service; limit = sheng-gpu-metal-opens, 0 = unlimited, connections ever
 * granted per process name). */
IOReturn native_adreno_new_user_client(IOService *provider,task_t owningTask,void *securityID,uint32_t type,OSDictionary *properties,
    IOUserClient **handler,unsigned limit);
/* AGXAccelerator::start (macOS), before the service is registered; imports that name an IOSurface are refused until then. */
IOReturn native_adreno_accelerator_start(IOService *accelerator);
void native_adreno_note_property_read(const char *key);
/* Weak defaults for boards without the provider (the statically linked kernel refuses undefined weak references): the display
 * hand-off (PD NativeGOPPresenter) answers kIOReturnUnsupported and has no scanout; the UFS log export refuses (-1). */
IOReturn native_gop_handoff_call(uint32_t op,task_t task,const void *in,size_t inSize,void *out,size_t outSize);
IOMemoryDescriptor *native_gop_handoff_memory(void);
/* The connection through which task reached the hand-off methods closed (weak no-op default): the presenter abandons a frame it
 * delivered to that task and drops its mappings there, as for the end of its own user client. */
void native_gop_handoff_closed(task_t task);
int boot_log_export_put(uint32_t generation,uint32_t total,uint32_t offset,const void *data,uint32_t size);
/* NativeAdrenoAccelerator.cpp: the staged AGXAccelerator (IOAcceleratorES, 136 bytes). publishMetal allocates, init()s, sets the
 * three discovery properties, attaches and registers it; registerService also publishes NativeAdrenoCoherentImports (unless it was
 * set before), and native_adreno_accelerator_set_coherent_imports sets or changes it explicitly. */
IOService *native_adreno_accelerator_allocate(void);
unsigned native_adreno_accelerator_instance_size(void);
void native_adreno_accelerator_set_coherent_imports(IOService *accelerator,uint32_t level);
#ifdef __cplusplus
}
#endif
#endif
