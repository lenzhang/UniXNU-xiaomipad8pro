/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../piano_tools_logic.c"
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
int main(void)
{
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
    puts("selector, discovery, recovery, ADT/FDT, full menu and tools: ok");
}
