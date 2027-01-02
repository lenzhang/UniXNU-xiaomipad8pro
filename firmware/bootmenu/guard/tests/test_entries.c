/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../../../selector/bootflag.h"
#include "../../uefi_picker_record.c"
#include "../PianoSelector.h"
#include "../LinuxFdtTransplant.h"
typedef uintptr_t UINTN;
typedef unsigned BOOLEAN, EFI_STATUS;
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
    UniXNUActionTools, UniXNUUiGraphics, UniXNUUiHeadless, EFI_TIMEOUT, EFI_UNSUPPORTED};
typedef struct {int Type, Action, Volume, Path, Initrd, Dtb, ArgsFile, Confirm, PianoFailed;
    const char *Id; const CHAR16 *Args, *Title;} UNIXNU_ENTRY;
typedef struct {UNIXNU_ENTRY *Entries; UINTN EntryCount, DefaultIndex, FallbackTimeout;
    INTN Timeout, Volume; char Error[32];} UNIXNU_CONFIG;
static int files[16], cache;
static int uefi_picker_has_file(int v,int path) {return v && files[path];}
static int uefi_picker_has_macos(int v,int path) {return uefi_picker_has_file(v,path);}
static int PianoHasTrustCache(int v,int path) {return v && path && cache;}
#include "../PianoEntries.h"
typedef struct {int Mode, Gop;} UNIXNU_UI;
typedef struct {UINT16 ScanCode,UnicodeChar;} EFI_INPUT_KEY;
static unsigned stalls,pings;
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
/* The graphical menu itself (uefi_picker_glue.c has its own test): what it was asked to show, and what it answers. */
static struct {
    unsigned runs, available, options, countdown, idle, resume;
    enum picker_item preferred;
    enum picker_notice notice;
    int versions[PICKER_VERSIONS];     /* the Path each was read from; 0: none */
    enum picker_action answer;
    EFI_STATUS status;
} shown;
static struct {struct {int degraded;} backend;} mPogoSession;
static BOOLEAN mPogoActive, pogo_failed, pogo_fails_late;
static UINT64 record[UEFI_PICKER_RECORD_FIELDS];
static UINT8 live_flag;
#undef UEFI_PICKER_RECORD_ADDRESS
#define UEFI_PICKER_RECORD_ADDRESS record
#define MIN(a,b) ((a)<(b)?(a):(b))
#define UniXNULog(...) ((void)0)
#define UniXNUPogoFailed() pogo_failed
#define PogoLogStopTerms(degraded) ((void)(degraded))
#define RecordMenuInput() ((void)0)
#define UniXNUToolsPollKey(k,p) ((void)(k),(void)(p),FALSE)
static BOOLEAN BeginPickerPogo(int volume) {(void)volume;mPogoActive=!pogo_failed;return !pogo_failed;}
static EFI_STATUS PianoBootFlagRead(UINT8 *live) {*live=live_flag;return EFI_SUCCESS;}
static void uefi_picker_set_idle(unsigned seconds,uint32_t resume_ms) {shown.idle=seconds;shown.resume=resume_ms;}
static void uefi_picker_set_notice(enum picker_notice notice) {shown.notice=notice;}
static void uefi_picker_set_version(enum picker_version which,int path) {shown.versions[which]=path;}
static EFI_STATUS uefi_picker_run_with_sm8750(int gop,enum picker_item preferred,unsigned available,unsigned options,
                                              uint32_t countdown,enum picker_action *action,const void *pogo)
{
    assert(gop==7 && pogo);
    ++shown.runs; shown.preferred=preferred; shown.available=available; shown.options=options; shown.countdown=countdown;
    *action=shown.answer;
    if (pogo_fails_late) pogo_failed=TRUE;
    return shown.status;
}
#define PianoIdleSeconds() menu.idle_seconds
#define PianoResumeSeconds() (menu.resume_seconds>0?(UINTN)menu.resume_seconds:0u)
#define PianoIdleTarget(c) PianoAuto(&menu,c)
#define mMenu menu
static unsigned PianoMenuNotice(const UNIXNU_CONFIG *Config);
static const UNIXNU_ENTRY *PianoStarting(const UNIXNU_ENTRY *E);
#include "../PianoWait.h"
#include "../PianoMenu.inc"
/* PianoBridge.inc */
static const UNIXNU_ENTRY *PianoStarting(const UNIXNU_ENTRY *E)
{
    return PianoStartsPrevious(&mMenu,E) && mMenu.previous?mMenu.previous:E;
}
static unsigned PianoMenuNotice(const UNIXNU_CONFIG *Config)
{
    enum picker_notice Notice=PianoNotice(mMenu.notice);
    return Notice==PICKER_NOTICE_NONE && Config->Error[0]?PICKER_NOTICE_SETTINGS:Notice;
}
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
#define PianoLegacyGuard() FALSE
#define PianoGhWdtDisarm() ((void)0)
#define PianoGhWdtArm() ((void)0)
#define PianoLoadEntryArgs(...) EFI_NOT_FOUND
#define EFI_ERROR(st) ((st)!=EFI_SUCCESS)
#define FreePool(a) ((void)(a))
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
    UNIXNU_CONFIG c={entries,2,0,15,3,1,""};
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
        UNIXNU_CONFIG c={e,w->android_entry?3:2,0,15,w->timeout,1,""};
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
/* Every state that once led to the text list (W-527), and where it leads now: the graphical menu, or nothing to start. */
enum {MAC,MAINT,DROID,UBUNTU,RESTART,OFF,TOOLS,FAST,ENTRIES};
static UNIXNU_ENTRY entry[ENTRIES];
static UNIXNU_CONFIG start;
static const UNIXNU_UI screen={UniXNUUiGraphics,7};
#define BIT(a) (1u<<(a))
static void tablet(void)    /* the unixnu.toml of an installed tablet, with the Tools entry of the older ones */
{
    static const UNIXNU_ENTRY all[ENTRIES]={
        [MAC]={.Type=UniXNUEntryXnu,.Volume=1,.Path=1,.Id="macos"},
        [MAINT]={.Type=UniXNUEntryLinux,.Volume=1,.Path=8,.Initrd=5,.Id="maint-linux"},
        [DROID]={.Type=UniXNUEntryAction,.Action=UniXNUActionAndroid,.Id="android"},
        [UBUNTU]={.Type=UniXNUEntryLinux,.Volume=1,.Path=4,.Initrd=5,.Dtb=6,.Args=L"root=x",.Id="ubuntu"},
        [RESTART]={.Type=UniXNUEntryAction,.Action=UniXNUActionReset,.Id="reset"},
        [OFF]={.Type=UniXNUEntryAction,.Action=UniXNUActionShutdown,.Id="shutdown"},
        [TOOLS]={.Type=UniXNUEntryAction,.Action=UniXNUActionTools,.Id="tools"},
        [FAST]={.Type=UniXNUEntryAction,.Action=UniXNUActionFastboot,.Id="fastboot"}};
    memcpy(entry,all,sizeof(all));
    for (unsigned i=0;i<ARRAY_SIZE(files);i++) files[i]=1;
    start=(UNIXNU_CONFIG){entry,ENTRIES,MAC,15,3,1,""};
    memset(&shown,0,sizeof(shown));
    shown.status=EFI_TIMEOUT;
    memset(record,0,sizeof(record));
    memset(journal,0,sizeof(journal));
    stalls=pings=live_flag=0;
    pogo_failed=pogo_fails_late=mPogoActive=FALSE;
    cache=1;
}
static UINTN open_menu(const struct stage0_record *handoff,const struct boot_guard *guard)
{
    const char *ids[ENTRIES];
    stage0_u64 page[512]={0};
    assert(!PianoDiscover(&menu,&start,0,page,NULL));
    if (handoff) menu.session.handoff=*handoff;
    menu.session.installed|=STAGE0_OS_ANDROID;
    if (guard) menu.session.guard=*guard;
    PianoChoose(&menu,&start,ids);
    return UniXNUPickerMenuRun((UNIXNU_UI *)&screen,&start,TRUE);
}
static void put(unsigned at,int type,int action,const char *id)
{
    entry[at]=(UNIXNU_ENTRY){.Type=type,.Action=action,.Id=id};
}
static void no_text_list(void)
{
    const unsigned options=BIT(PICKER_INSTALL)|BIT(PICKER_FASTBOOT)|BIT(PICKER_SHUTDOWN)|BIT(PICKER_RESTART);
    /* A normal start. The old Tools entry has no place and hurts nothing. */
    tablet();
    shown.status=EFI_SUCCESS; shown.answer=PICKER_INSTALL;
    UINTN at=open_menu(NULL,NULL);
    assert(shown.runs==1 && shown.preferred==PICKER_MACOS && shown.countdown==3000 && shown.options==options);
    assert(shown.available==(BIT(PICKER_MACOS)|BIT(PICKER_UBUNTU)) && !shown.notice && shown.idle==15 && shown.resume==3000);
    assert(PianoMaintenance(&start.Entries[at]));
    assert(shown.versions[PICKER_VERSION_MACOS]==1 && shown.versions[PICKER_VERSION_INSTALLER]==8 && !shown.versions[PICKER_VERSION_FAILED]);
    /* ... and each answer of the menu is its entry. */
    static const struct {enum picker_action action; const char *id;} answers[]={{PICKER_BOOT_MACOS,"macos"},{PICKER_BOOT_UBUNTU,"ubuntu"},
        {PICKER_FASTBOOT,"fastboot"},{PICKER_SHUTDOWN,"shutdown"},{PICKER_RESTART,"reset"}};
    for (unsigned i=0;i<ARRAY_SIZE(answers);i++) {
        shown.answer=answers[i].action;
        at=UniXNUPickerMenuRun((UNIXNU_UI *)&screen,&start,TRUE);
        assert(!strcmp(start.Entries[at].Id,answers[i].id));
    }
    /* Nobody at the tablet and nothing that starts by itself: Main.c gets no entry, and powers off. */
    shown.status=EFI_TIMEOUT;
    assert(UniXNUPickerMenuRun((UNIXNU_UI *)&screen,&start,TRUE)==start.EntryCount);

    /* macOS failed twice: with the maintenance system the page opens on it, otherwise on the next system. */
    const struct boot_guard failed={.macos=2,.boot_bin=2};
    tablet();
    open_menu(NULL,&failed);
    assert(shown.runs==1 && shown.preferred==PICKER_INSTALLER && !shown.countdown && shown.resume==3000);
    assert(shown.notice==PICKER_NOTICE_MACOS_INSTALL && shown.available&BIT(PICKER_MACOS));
    tablet();
    put(MAINT,UniXNUEntryAction,UniXNUActionShutdown,"off-too");
    open_menu(NULL,&failed);
    assert(shown.runs==1 && shown.preferred==PICKER_UBUNTU && !shown.countdown && shown.notice==PICKER_NOTICE_MACOS_PAUSED);
    assert(!(shown.options&BIT(PICKER_INSTALL)) && shown.resume==3000);
    /* ... with its previous version: that starts, and the menu says so. */
    tablet();
    entry[UBUNTU]=(UNIXNU_ENTRY){.Type=UniXNUEntryXnu,.Volume=1,.Path=2,.Initrd=3,.Id="macos-prev"};
    open_menu(NULL,&failed);
    assert(shown.runs==1 && shown.preferred==PICKER_MACOS && shown.countdown==3000 && shown.notice==PICKER_NOTICE_MACOS_PREVIOUS);
    assert(shown.versions[PICKER_VERSION_MACOS]==2 && shown.versions[PICKER_VERSION_FAILED]==1);   /* the tile has what starts */
    /* ... and failed as well: nothing but HyperOS and the page is left. */
    const struct boot_guard twice={.macos=4,.boot_bin=2};
    tablet();
    entry[UBUNTU]=(UNIXNU_ENTRY){.Type=UniXNUEntryXnu,.Volume=1,.Path=2,.Initrd=3,.Id="macos-prev"};
    open_menu(NULL,&twice);
    assert(shown.runs==1 && shown.preferred==PICKER_INSTALLER && shown.notice==PICKER_NOTICE_MACOS_INSTALL);

    /* What the selector handed over. */
    static const struct {struct stage0_record handoff; enum picker_notice notice;} requests[]={
        {{.target=STAGE0_ID_MENU},PICKER_NOTICE_NONE},
        {{.target=STAGE0_ID_FASTBOOT},PICKER_NOTICE_FASTBOOT},
        {{.target=STAGE0_ID_MACOS,.flags=STAGE0_HF_REQ_CLEAR_ERR},PICKER_NOTICE_REQUEST},
        {{.target=STAGE0_ID_LINUX,.request_target=STAGE0_ID_LINUX},PICKER_NOTICE_NOT_INSTALLED}};
    for (unsigned i=0;i<ARRAY_SIZE(requests);i++) {
        tablet();
        if (requests[i].notice==PICKER_NOTICE_NOT_INSTALLED) put(UBUNTU,UniXNUEntryAction,UniXNUActionReset,"again");
        open_menu(&requests[i].handoff,NULL);
        assert(shown.runs==1 && shown.preferred==PICKER_MACOS && !shown.countdown && shown.resume==3000);
        assert(shown.notice==requests[i].notice);
    }

    /* A default that is no system, a menu set to wait, a menu set to have no countdown. */
    tablet(); start.DefaultIndex=TOOLS; open_menu(NULL,NULL);
    assert(shown.runs==1 && shown.preferred==PICKER_MACOS && shown.countdown==3000);
    tablet(); start.Timeout=-1; open_menu(NULL,NULL);
    assert(shown.runs==1 && !shown.countdown && shown.resume==3000);
    tablet(); start.Timeout=30; open_menu(NULL,NULL);
    assert(shown.countdown==9000 && shown.resume==9000);
    tablet(); start.Timeout=0;
    assert(!strcmp(start.Entries[open_menu(NULL,NULL)].Id,"macos") && !shown.runs);

    /* A damaged unixnu.toml: UniXNULib's built-in entries, with HyperOS and the line that says what to do. */
    tablet();
    put(MAC,UniXNUEntryAction,UniXNUActionExit,"exit"); put(MAINT,UniXNUEntryAction,UniXNUActionReset,"reset");
    put(UBUNTU,UniXNUEntryAction,UniXNUActionShutdown,"shutdown");
    start.EntryCount=4; start.Error[0]='x';
    open_menu(NULL,NULL);
    assert(shown.runs==1 && !shown.available && shown.options==(BIT(PICKER_SHUTDOWN)|BIT(PICKER_RESTART)) && !shown.resume);
    assert(shown.preferred==PICKER_OPTIONS && shown.notice==PICKER_NOTICE_SETTINGS);

    /* A system that came back: its entry is out, the next one is chosen, and the menu says why it is there. */
    tablet();
    assert(open_menu(NULL,NULL)==start.EntryCount);
    assert(PianoStart(1,&start,&start.Entries[0],0)==EFI_NOT_FOUND);
    assert(UniXNUPickerMenuRun((UNIXNU_UI *)&screen,&start,FALSE)==start.EntryCount);
    assert(shown.runs==2 && shown.preferred==PICKER_INSTALLER && !shown.countdown && shown.resume==3000);
    assert(shown.notice==PICKER_NOTICE_NOT_STARTED && launches==1 && !resets);
    launches=0;

    /* The keyboard controller that cannot be stopped: nothing may start, before the menu or after it. */
    tablet(); pogo_failed=TRUE;
    assert(open_menu(NULL,NULL)==start.EntryCount && !shown.runs);
    tablet(); pogo_fails_late=TRUE; shown.status=EFI_SUCCESS; shown.answer=PICKER_BOOT_MACOS;
    assert(open_menu(NULL,NULL)==start.EntryCount && shown.runs==1);

    /* No picture: the countdown or the wait, pinging the guard, then the system that starts by itself. */
    static const UNIXNU_UI blind={UniXNUUiHeadless,7};
    tablet(); shown.status=EFI_UNSUPPORTED;
    assert(!strcmp(start.Entries[open_menu(NULL,NULL)].Id,"macos") && stalls==1500);
    stalls=pings=0;
    assert(!UniXNUPickerMenuRun((UNIXNU_UI *)&blind,&start,TRUE) && stalls==300 && shown.runs==1);
    stalls=pings=0;
    assert(!UniXNUPickerMenuRun((UNIXNU_UI *)&blind,&start,FALSE) && stalls==1500);

    /* The updater's restart into maintenance needs no menu, once. */
    tablet();
    record[UEFI_REC_MAGIC]=UEFI_PICKER_RECORD_MAGIC; record[UEFI_REC_VERSION]=UEFI_PICKER_RECORD_VERSION;
    record[UEFI_REC_TARGET]=UEFI_PICKER_TARGET_MAINT; record[UEFI_REC_FLAG_NOW]=1ull<<32|0xA4; record[UEFI_REC_FLAG_READ]=1<<8|0xA4;
    live_flag=0xA4;
    at=open_menu(NULL,NULL);
    assert(at<start.EntryCount && PianoMaintenance(&start.Entries[at]) && !shown.runs);
    assert(UniXNUPickerMenuRun((UNIXNU_UI *)&screen,&start,FALSE)==start.EntryCount && shown.runs==1);

    /* Each notice of the policy has its own line. */
    static const char *const ids[]={"macos","linux"};
    unsigned seen=0;
    for (unsigned i=0;i<2;i++) seen|=1u<<PianoNotice(boot_entry_pause_notice(ids[i]));
    assert(seen==(BIT(PICKER_NOTICE_MACOS_PAUSED)|BIT(PICKER_NOTICE_UBUNTU_PAUSED)));
    assert(PianoMacosId("macos") && PianoMacosId("macos-27.3") && !PianoMacosId("macosx") && !PianoMacosId("macos-27.3-diag"));
    assert(!PianoMacosId("mac") && !PianoMacosId(NULL) && PianoMacosId("macos-diag2"));
}
int main(void)
{
    default_android();
    no_text_list();
    files[0]=0;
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
        UNIXNU_CONFIG c={list,ARRAY_SIZE(src),0,15,3,1,""};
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
        if (i) {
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
        UNIXNU_CONFIG c={both,3,0,15,3,1,""};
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
    UNIXNU_CONFIG normal={list,ARRAY_SIZE(src),0,15,3,1,""};
    assert(!PianoDiscover(&menu,&normal,0,page,NULL));
    PianoChoose(&menu,&normal,ids);
    assert(PianoUbuntu(&list[normal.DefaultIndex]) && normal.Timeout==3);
    puts("selector, default HyperOS through the menu, discovery, recovery, ADT/FDT, one menu for every state: ok");
}
