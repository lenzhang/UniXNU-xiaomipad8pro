/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../piano_tools_logic.c"
#include "../../uefi_picker_record.c"
#include "../PianoSelector.h"
#include "../LinuxFdtTransplant.h"
typedef unsigned UINTN, BOOLEAN, EFI_STATUS;
typedef int INTN;
typedef uint8_t UINT8;
typedef int8_t INT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef __WCHAR_TYPE__ CHAR16;
#define CONST const
#define STATIC static
#define VOID void
#define IN
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(*(a)))
enum {FALSE, TRUE, EFI_SUCCESS=0, UniXNUEntryAction, UniXNUEntryXnu, UniXNUEntryLinux, UniXNUEntryEfi,
    UniXNUActionAndroid, UniXNUActionAndroidDefault, UniXNUActionUbuntu, UniXNUActionUbuntuDefault,
    UniXNUActionMacosDefault, UniXNUActionReset, UniXNUActionShutdown, UniXNUActionFastboot, UniXNUActionLanguage,
    UniXNUUiGraphics, EfiBltVideoFill, EfiBltBufferToVideo};
typedef struct {int Type, Action, Volume, Path, Initrd, Dtb, ArgsFile, Confirm, PianoFailed;
    const char *Id; const CHAR16 *Args, *Title;} UNIXNU_ENTRY;
typedef struct {UNIXNU_ENTRY *Entries; UINTN EntryCount, DefaultIndex, FallbackTimeout;
    INTN Timeout, Volume;} UNIXNU_CONFIG;
static int files[16], cache;
static int uefi_picker_has_file(int v,int path) {return v && files[path];}
static int uefi_picker_has_macos(int v,int path) {return uefi_picker_has_file(v,path);}
static int PianoHasTrustCache(int v,int path) {return v && path && cache;}
#include "../PianoEntries.h"
typedef struct {UINT8 Blue,Green,Red,Reserved;} EFI_GRAPHICS_OUTPUT_BLT_PIXEL;
struct info {UINTN HorizontalResolution,VerticalResolution;};
struct mode {struct info *Info;};
typedef struct gop {struct mode *Mode; void (*Blt)(struct gop*,EFI_GRAPHICS_OUTPUT_BLT_PIXEL*,int,...);} EFI_GRAPHICS_OUTPUT_PROTOCOL;
typedef struct {int Mode; EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop; CHAR16 Notice[128];} UNIXNU_UI;
typedef struct {UINT16 ScanCode,UnicodeChar;} EFI_INPUT_KEY;
static unsigned stalls,pings,mPogoActive,mInToolsMenu,lang;
static struct piano_menu menu;
static UINT64 GetPerformanceCounter(void) {return (UINT64)stalls*10000000;}
static UINT64 GetTimeInNanoSecond(UINT64 ns) {return ns;}
static void PianoGhWdtPing(void) {++pings;}
static EFI_STATUS stall(UINTN us) {assert(us==10000 && ++stalls==pings && stalls<6000);return 0;}
static void *published;
static EFI_STATUS install(int *guid,void *data)
{
    assert(guid && (data!=NULL)!=(published!=NULL));
    published=data;
    return 0;
}
static struct services {EFI_STATUS (*Stall)(UINTN); EFI_STATUS (*InstallConfigurationTable)(int*,void*);} bs={stall,install}, *gBS=&bs;
static BOOLEAN UniXNUToolsPollKey(EFI_INPUT_KEY *k,BOOLEAN *p)
{
    (void)p; k->ScanCode=0; k->UnicodeChar=lang==2?'2':'L';
    return (lang==1 && stalls==1) || (lang==2 && stalls==3302);
}
static int StrCmp(const CHAR16 *a,const CHAR16 *b) {while (*a && *a==*b) {a++;b++;} return *a-*b;}
#define UnicodeSPrint(d,n,f,c,...) ((d)[0]=(c)[0], (d)[1]=0)
#define UniXNUPogoFailed() 0
#define UniXNUToolsPreparePogo(v) 1
#define UniXNUToolsStopPogo() 1
#define UniXNUPogoTeardownNotice(...) ((void)0)
#define UniXNUUiDrawFrame(...) ((void)0)
#define UniXNUUiDrawEntry(...) ((void)0)
#define UniXNUUiDrawStatus(...) ((void)0)
#define DrawCountdown(...) ((void)0)
#define PianoIdleSeconds() menu.idle_seconds
#define PianoResumeSeconds() ((UINTN)menu.resume_seconds)
#define PianoIdleTarget(c) PianoAuto(&menu,c)
#include "../PianoWait.h"
#include "../PianoFullMenu.inc"
int fdt_check_header(const void *f) {return !f;}
int fdt_subnode_offset(const void *f,int off,const char *name) {assert(f && !off && !strcmp(name,"chosen"));return 1;}
int fdt_add_subnode(void *f,int off,const char *name) {(void)f;(void)off;(void)name;assert(0);return -1;}
int fdt_setprop(void *f,int off,const char *name,const void *v,int len)
{
    assert(off==1 && !strcmp(name,PIANO_INSTALLED_PROPERTY) && len==4);
    memcpy(f,v,4);return 0;
}
typedef int EFI_HANDLE;
typedef char CHAR8;
enum { EFI_NOT_FOUND=20, UniXNUActionExit, EfiResetCold };
static int mInventoryGuid;
static unsigned resets, launches;
static int launched[4], ramdisk[4];
static EFI_STATUS boot(int image, UNIXNU_CONFIG *config, UNIXNU_ENTRY *e)
{
    assert(image && config && published==&menu.inventory && launches<ARRAY_SIZE(launched));
    launched[launches]=e->Path;
    ramdisk[launches++]=e->Initrd;
    return EFI_NOT_FOUND;
}
static void reset(int t, EFI_STATUS st, unsigned n, void *arg)
{
    assert(t==EfiResetCold && !st && !n && !arg); ++resets;
}
static struct runtime {void (*ResetSystem)(int,EFI_STATUS,unsigned,void *);} rt={reset},*gRT=&rt;
#define UniXNUBootEntry boot
#define UniXNULog(...) ((void)0)
#define PianoLegacyGuard() FALSE
#define PianoGhWdtDisarm() ((void)0)
#define PianoGhWdtArm() ((void)0)
#define PianoLoadEntryArgs(...) EFI_NOT_FOUND
#define EFI_ERROR(st) ((st)!=EFI_SUCCESS)
#define FreePool(a) ((void)(a))
#define mMenu menu
#include "../PianoLaunch.inc"
static UINT8 journal[2][64];
static int rd(void *ctx,unsigned n,UINT8 *buf) {(void)ctx;memcpy(buf,journal[n],64);return 0;}
static int wr(void *ctx,unsigned n,const UINT8 *buf) {(void)ctx;memcpy(journal[n],buf,64);return 0;}
static void launch_pair(void)
{
    const struct boot_guard_io io={rd,wr,NULL};
    stage0_u64 page[512]={0};
    UNIXNU_ENTRY entries[]={
        {.Type=UniXNUEntryXnu,.Volume=1,.Path=1,.Initrd=6,.Id="macos"},
        {.Type=UniXNUEntryXnu,.Volume=1,.Path=2,.Initrd=3,.Id="macos-prev"}};
    UNIXNU_CONFIG c={entries,2,0,15,3,1};
    files[1]=1;
    assert(!PianoDiscover(&menu,&c,0,page,&io));
    assert(PianoStart(1,&c,&entries[0],0)==EFI_NOT_FOUND);
    assert(launches==2 && launched[0]==1 && ramdisk[0]==6 && launched[1]==2 && ramdisk[1]==3);
    assert(!published && resets==1 && c.Entries[0].PianoFailed);
    assert(!PianoDiscover(&menu,&c,0,page,&io));
    assert(PianoStart(1,&c,&entries[0],0)==EFI_NOT_FOUND);
    assert(launches==3 && launched[2]==2 && ramdisk[2]==3 && resets==2);
    assert(menu.session.guard.macos==3 && menu.session.guard.boot_bin==2);
}
/* A persistent HyperOS default, from the selector through the real menu policy to what starts, with nothing pressed. HyperOS
 * cannot write the flag, so every pass has to show the menu, and nothing may restart for ever (W-425). */
enum ends { IN_ANDROID, IN_MACOS };
struct world {
    unsigned flag;          /* SDAM 0x7149 */
    int android_entry;      /* the ESP names HyperOS */
    int hand_written;       /* ... only by a hand-written android-default action */
    int menu_write_fails;   /* the menu's once-Android write */
    int clear_fails;        /* the selector's consume write */
    int timeout;            /* [boot].timeout of the ESP */
    int menus, restarts, countdown;
    const char *notice;
};
static enum ends run_world(struct world *w)
{
    for (w->menus=w->restarts=0;w->restarts<=2;w->restarts++) {
        struct piano_sel_in in={.can_run=1,.have_uefi=1,.flag_ok=1,.flag=w->flag};
        struct piano_sel_out out=piano_select(&in);
        int wrote=out.write_flag && !w->clear_fails;
        if (wrote) w->flag=out.new_flag;
        else if (out.write_flag) out.target=out.if_write_fails;
        if (out.target==PIANO_TARGET_ANDROID) return IN_ANDROID;
        assert(out.target!=PIANO_TARGET_STOCK && out.target!=PIANO_TARGET_FASTBOOT);
        stage0_u64 page[512]={UEFI_PICKER_RECORD_MAGIC,1,1u<<8|in.flag,out.target,0,(stage0_u64)wrote<<32|w->flag};
        piano_selector_publish(page,&in,&out,wrote);
        assert(uefi_picker_preferred_from_record(page,UEFI_PICKER_RECORD_BYTES,(UINT8)w->flag,1,PICKER_OPTIONS)!=PICKER_OPTIONS);
        UNIXNU_ENTRY e[]={{.Type=UniXNUEntryXnu,.Volume=1,.Path=1,.Id="macos"},
            {.Type=UniXNUEntryAction,.Action=UniXNUActionShutdown,.Id="shutdown"},
            {.Type=UniXNUEntryAction,.Action=w->hand_written?UniXNUActionAndroidDefault:UniXNUActionAndroid,.Id="android"}};
        UNIXNU_CONFIG c={e,w->android_entry?3:2,0,15,w->timeout,1};
        const char *ids[3];
        files[1]=1;
        assert(!PianoDiscover(&menu,&c,0,page,NULL));
        PianoChoose(&menu,&c,ids);
        ++w->menus;
        w->countdown=c.Timeout;
        w->notice=menu.notice;
        /* Countdown or idle limit: the entry PianoAuto names starts. A failed action marks it, as PianoStart does. */
        for (unsigned tries=0;;tries++) {
            UINTN at=PianoAuto(&menu,&c);
            assert(at<c.EntryCount && tries<2);
            if (c.Entries[at].Type==UniXNUEntryXnu) return IN_MACOS;
            assert(c.Entries[at].Action==UniXNUActionAndroid);
            unsigned next=0;
            if (!w->menu_write_fails && !piano_bootflag_apply(w->flag,PIANO_REQ_ONCE_ANDROID,&next)) { w->flag=next; break; }
            c.Entries[at].PianoFailed=TRUE;
        }
    }
    assert(!"restart loop");
    return IN_MACOS;
}
static void default_android(void)
{
    static const unsigned bytes[]={0xE4,0xA4};
    for (unsigned b=0;b<ARRAY_SIZE(bytes);b++) {
        struct world w={.flag=bytes[b],.android_entry=1,.timeout=3};
        for (int start=0;start<3;start++) {     /* each start of HyperOS came through one menu, and the default stands */
            assert(run_world(&w)==IN_ANDROID && w.menus==1 && w.restarts==1 && w.countdown==3 && !w.notice);
            assert(w.flag==0xE4);
        }
        /* An ESP without a countdown (timeout 0) still shows the menu; a longer one is the user's. */
        for (int timeout=0;timeout<=9;timeout++) {
            w=(struct world){.flag=bytes[b],.android_entry=1,.timeout=timeout};
            assert(run_world(&w)==IN_ANDROID && w.menus==1 && w.countdown==(timeout?timeout:3));
        }
        /* The menu cannot write once Android: macOS, no restart. */
        w=(struct world){.flag=bytes[b],.android_entry=1,.timeout=3,.menu_write_fails=1};
        assert(run_world(&w)==IN_MACOS && w.menus==1 && !w.restarts && w.flag==bytes[b]);
        /* The selector cannot clear once Android: one restart, then a menu with a notice that ends in macOS. */
        w=(struct world){.flag=bytes[b],.android_entry=1,.timeout=3,.clear_fails=1};
        assert(run_world(&w)==IN_MACOS && w.menus==2 && w.restarts==1 && w.countdown==-1 && w.notice);
        /* android-default sets the default again and leaves no once Android: it is for a finger, and never starts by itself
         * (it would restart into the same menu for ever). */
        w=(struct world){.flag=bytes[b],.android_entry=1,.hand_written=1,.timeout=3};
        assert(run_world(&w)==IN_MACOS && w.menus==1 && !w.restarts && w.flag==bytes[b]);
        /* No HyperOS entry on the ESP: a menu that says so, then macOS. */
        w=(struct world){.flag=bytes[b],.timeout=3};
        assert(run_world(&w)==IN_MACOS && w.menus==1 && !w.restarts && w.countdown==-1 && w.notice);
    }
    /* Everything else goes where it went before: no menu ever sits between a one-shot and HyperOS. */
    for (unsigned v=0;v<256;v++) {
        unsigned once=0,def=0;
        struct world w={.flag=v,.android_entry=1,.timeout=3};
        int known=!piano_bootflag_decode(v,&once,&def);
        if (known && (once==PIANO_ONCE_F_UBUNTU || once==PIANO_ONCE_F_MAINT || (!once && def==PIANO_DEF_F_UBUNTU)))
            continue;   /* not in this world */
        enum ends end=run_world(&w);
        int android=known && (once==PIANO_ONCE_F_ANDROID || (!once && def==PIANO_DEF_F_ANDROID));
        assert(end==(android?IN_ANDROID:IN_MACOS));
        assert(w.menus==(known && once==PIANO_ONCE_F_ANDROID?0:1));
    }
}
int main(void)
{
    default_android();
    struct piano_sel_in in={.can_run=1,.have_uefi=1,.flag_ok=1,.flag=piano_bootflag_encode(3,0)};
    struct piano_sel_out out=piano_select(&in);
    stage0_u64 page[512]={0};
    UNIXNU_ENTRY src[]={
        {.Type=UniXNUEntryXnu,.Volume=1,.Path=1,.Id="macos"},
        {.Type=UniXNUEntryXnu,.Volume=1,.Path=2,.Initrd=3,.Id="macos-prev"},
        {.Type=UniXNUEntryLinux,.Volume=2,.Path=4,.Initrd=5,.Dtb=6,.ArgsFile=7,.Id="linux"},
        {.Type=UniXNUEntryAction,.Action=UniXNUActionUbuntuDefault},
        {.Type=UniXNUEntryAction,.Action=UniXNUActionAndroid},
        {.Type=UniXNUEntryLinux,.Volume=1,.Path=8,.Id="maint-linux"}};
    UNIXNU_ENTRY list[ARRAY_SIZE(src)];
    const char *ids[ARRAY_SIZE(src)];
    memset(files,1,sizeof(files));
    for (int i=0;i<3;i++) {
        files[7]=cache=i>0;
        files[1]=i!=2;
        piano_selector_publish(page,&in,&out,1);
        memcpy(list,src,sizeof(list));
        UNIXNU_CONFIG c={list,ARRAY_SIZE(src),0,15,3,1};
        assert(!PianoDiscover(&menu,&c,0,page,NULL));
        PianoChoose(&menu,&c,ids);
        assert(menu.inventory.installed==(i?14:6));
        assert(c.EntryCount==(i==0?3:i==1?6:5));
        assert(c.DefaultIndex==(i==0?0:i==1?2:1));
        assert((menu.previous!=NULL)==(i>0));
        assert((menu.notice!=NULL)==(i==0));
        UINT8 adt[4],temp[4],fdt[4];
        piano_inventory_adt(&menu.inventory,adt,4,temp,4);
        assert(!linux_fdt_set_installed_os(fdt,menu.inventory.installed));
        assert(adt[0]==fdt[3] && !adt[3] && !fdt[0] && !temp[0]);
        UNIXNU_UI ui={0};
        if (!i) {
            lang=1;
            assert(UniXNUMenuRun(&ui,&c,FALSE)==0 && mLang==1 && stalls==1801);
            assert(TrNotice(gPickerNotices[1].En)==gPickerNotices[1].Zh);
            mInToolsMenu=1;
            assert(!UniXNUMenuRun(&ui,&c,FALSE) && stalls==3301);
            mInToolsMenu=0;
            lang=2;
            list[1].Action=UniXNUActionLanguage;
            assert(UniXNUMenuRun(&ui,&c,FALSE)==0 && mLang==0 && stalls==5102);
        } else {
            c.DefaultIndex=0; menu.session.handoff.target=0;
            menu.session.guard.macos=4; menu.session.guard.boot_bin=2;
            PianoChoose(&menu,&c,ids);
            assert(c.DefaultIndex==c.EntryCount-1 && menu.notice);
        }
    }
    launch_pair();
    // The current 27.3 menu has an inline Ubuntu set and XNU fastboot.
    // A staged post-upgrade set replaces Ubuntu, preserving a single tile.
    for (int staged=0;staged<=1;staged++) {
        UNIXNU_ENTRY both[]={
            {.Type=UniXNUEntryLinux,.Volume=1,.Path=4,.Initrd=5,.Dtb=6,.Args=L"root=PARTLABEL=linux_rootfs",.Id="ubuntu"},
            {.Type=UniXNUEntryLinux,.Volume=2,.Path=4,.Initrd=5,.Dtb=6,.ArgsFile=7,.Id="linux"},
            {.Type=UniXNUEntryXnu,.Volume=1,.Id="fastboot"}};
        files[7]=staged;
        UNIXNU_CONFIG c={both,3,0,15,3,1};
        assert(!PianoDiscover(&menu,&c,0,page,NULL));
        assert(c.EntryCount==2 && menu.inventory.installed==STAGE0_OS_LINUX);
        assert(both[0].Volume==1+staged && both[1].Type==UniXNUEntryAction);
        assert(both[1].Action==UniXNUActionFastboot);
    }
    // A default is not a one-shot. Both select Ubuntu, only a one-shot
    // should skip the configured picker countdown.
    in.flag=piano_bootflag_encode(0,PIANO_DEF_F_UBUNTU);
    out=piano_select(&in);
    piano_selector_publish(page,&in,&out,0);
    memcpy(list,src,sizeof(list));
    UNIXNU_CONFIG normal={list,ARRAY_SIZE(src),0,15,3,1};
    assert(!PianoDiscover(&menu,&normal,0,page,NULL));
    PianoChoose(&menu,&normal,ids);
    assert(PianoUbuntu(&list[normal.DefaultIndex]) && normal.Timeout==3);
    puts("selector, default HyperOS through the menu, discovery, recovery, ADT/FDT, full menu and tools: ok");
}
