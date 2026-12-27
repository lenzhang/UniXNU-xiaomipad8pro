# SPDX-License-Identifier: GPL-2.0-or-later
"""Host checks of NativeBridgeMetalFrontend.mm's surface cache maintenance (frontend 0024 of the public series, 0157 of the lineage's).

Both frontend series are applied to their base trees as the builds apply them (the piano edits, then frontend/*.patch in order) and
their surface-flush patches are compared byte for byte. The production block of the lineage tree is then compiled into a small executable with
the eight calls it makes replaced by counting stand-ins (sys_dcache_flush, the two IOSurface resolves, access and the four IOKit calls),
and the block as it was before the patch is compiled beside it from the series stopped before it, so every count is compared with
the code the patch replaces. No built Metal bridge, no Turnip, no tablet.

The service asked is the kernel's published one (NativeAdrenoGpuPublished, the registry's NativeAdrenoGpu): native_adreno_publish sets
the property on it, macOS 27 stages no IOAcceleratorES, and its AGXAccelerator publishes no such key. The kernel source is read for
that (class, name, the setProperty call), so a kernel that moves the answer fails here.

Checked, each in a process of its own (the decision is taken once per process):
  * at NativeAdrenoCoherentImports 2 and 3 the new block resolves and flushes nothing at a commit or a completion, while the
    previous block, over the same four textures, resolves six times and flushes two sorted ranges a phase (the fail-before proof);
  * levels 0 and 1, no service, no property, a property that is a string and the number -1 keep the calls, counted as the previous
    block's; the property value the registry answers is released as many times as it is made, and the service handle once per ask;
  * PIANO_METAL_SURFACE_FLUSH=1 or 0 forces it on or off without asking the registry; another value, the empty one too, is left to
    the registry;
  * the diagnostic file turns it off before the registry is asked, and the switch comes before the file;
  * eight threads asking at once get one answer from one ask; an empty set resolves nothing and asks nothing;
  * two mutants of the block are caught (the threshold at 1; no service answering 2) and a third (the level asked at every flush,
    not once);
  * the Cycles patch in each series applies as one hunk and the final device methods explicitly answer unified memory;
  * both whole patched frontends compile for arm64e-apple-macos14.0 with the production flags.
"""

import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[5]
METAL = ROOT / "tooling/metal"
LINEAGE = METAL / "nam-ssbo-range/source/build/c179-frontend-inputs"
PATCH = "frontend-surface-flush-coherence.patch"
CYCLES_PATCH = "frontend-cycles-name-admission.patch"
# Each series over its own base tree, with its own copy of the patch. `more` is what the lineage's build adds to the compile flags.
TREES = {
    "public": {"base": METAL / "c179/adapter", "patches": METAL / "turnip-a830/frontend", "last": "0024-" + PATCH,
               "cycles": "0026-" + CYCLES_PATCH, "more": ()},
    "lineage": {"base": LINEAGE / "AdrenoMetal", "patches": LINEAGE / "piano/tooling/metal/turnip-a830/frontend",
                "last": "0157-" + PATCH, "cycles": "0159-" + CYCLES_PATCH, "more": ("-Wno-unguarded-availability-new",)},
}
BLOCK_START = "// A command can use many independent imports/views of one IOSurface. Their"
BLOCK_END = "static NBTexture *textureOnBuffer(NBBuffer *buffer,MTLTextureDescriptor *d,NSUInteger offset,NSUInteger row,bool surface) {"
OLD_GUARD = "#if defined(__IPHONE_OS_VERSION_MIN_REQUIRED) && __IPHONE_OS_VERSION_MIN_REQUIRED >= 270000"
OLD_FALSE = "static constexpr bool kSurfaceFlush=false;"
OLD_TRUE = "static constexpr bool kSurfaceFlush=true;"
OLD_HEAD = "static void flushSurfaces(NSMutableSet *surfaces) {"
OLD_FIRST = " if(!kSurfaceFlush || !surfaces.count || gSkipSurfaceFlush)return;"
BEFORE_HEAD = "static void flushSurfacesBefore(NSMutableSet *surfaces) {"
NEW_FIRST = " if(!surfaces.count || !shouldFlushSurfaces())return;"
SWITCH = "PIANO_METAL_SURFACE_FLUSH"
NEEDED = ("static bool shouldFlushSurfaces() {", 'getenv("PIANO_METAL_SURFACE_FLUSH")',
          'IOServiceMatching("NativeAdrenoGpuPublished")',
          'IORegistryEntryCreateCFProperty(gpu,CFSTR("NativeAdrenoCoherentImports")', NEW_FIRST)
SERVICE_CLASS = "NativeAdrenoGpuPublished"
# The kernel source that defines the service asked: its class, its registry name and the line that sets the property on it.
KERNEL_PUBLISH = "package/PianoA830/adreno830/NativeAdrenoPublish.cpp"
KERNEL_SAYS = ("class NativeAdrenoGpuPublished : public IOService {", 'service->setName("NativeAdrenoGpu");',
               'service->setProperty("NativeAdrenoCoherentImports",(unsigned long long)native_adreno_coherent_imports(),32);')

# label, the registry the process is shown (SF_PROBE_*; FILE: the diagnostic file exists), PIANO_METAL_SURFACE_FLUSH (None: not
# set), whether the surfaces are maintained, how often the registry is asked and the property read. The default registry is a service
# whose property is the number 1.
CASES = (
    ("level 1", {"LEVEL": "1"}, None, True, 1, 1),
    ("level 2", {"LEVEL": "2"}, None, False, 1, 1),
    ("level 3, above the kernel's ceiling", {"LEVEL": "3"}, None, False, 1, 1),
    ("level 0", {"LEVEL": "0"}, None, True, 1, 1),
    ("no published GPU service", {"SERVICE": "0"}, None, True, 1, 0),
    ("no property", {"KIND": "2"}, None, True, 1, 1),            # KIND 2: the service has no such property
    ("a property that is a string", {"KIND": "1"}, None, True, 1, 1),   # KIND 1: a CFString
    ("the number -1", {"LEVEL": "-1"}, None, True, 1, 1),
    (SWITCH + "=1 at level 2", {"LEVEL": "2"}, "1", True, 0, 0),
    (SWITCH + "=0 with no service", {"SERVICE": "0"}, "0", False, 0, 0),
    (SWITCH + "=maybe at level 2", {"LEVEL": "2"}, "maybe", False, 1, 1),
    (SWITCH + "=maybe at level 0", {"LEVEL": "0"}, "maybe", True, 1, 1),
    (SWITCH + " empty at level 2", {"LEVEL": "2"}, "", False, 1, 1),
    (SWITCH + " empty at level 0", {"LEVEL": "0"}, "", True, 1, 1),
    ("the diagnostic file at level 1", {"LEVEL": "1", "FILE": "1"}, None, False, 0, 0),
    ("the diagnostic file and " + SWITCH + "=1", {"LEVEL": "1", "FILE": "1"}, "1", True, 0, 0),
)
THREADS = (("threads at level 2", {"LEVEL": "2"}, False, 1, 1), ("threads at level 1", {"LEVEL": "1"}, True, 1, 1))
EMPTY = ("level 0, an empty set", {"LEVEL": "0"})
# what is replaced, by what, and the case that must then fail
MUTANTS = (
    ("the threshold at 1", "if(level>=2){", "if(level>=1){", CASES[0]),
    ("no service answering 2", "if(!gpu)return -1;", "if(!gpu)return 2;", CASES[4]),
    ("the level asked at every flush", "static const bool flush=[]{", "const bool flush=[]{", CASES[0]),
)


class Failure(Exception):
    """A check that did not hold; main() prints it and exits 1."""


def check(condition, message):
    if not condition:
        raise Failure(message)


def run(command, **kwargs):
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=600, **kwargs)
    if result.returncode:
        shown = " ".join(str(part) for part in command)[:300]
        raise Failure(f"command failed ({result.returncode}): {shown}\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def lines_with(text, needle):
    return [line for line in text.splitlines() if needle in line]


def patched_frontend(work, tree, with_last_patch):
    """The frontend as the builds make it: the piano edits, then frontend/*.patch in name order (all of them, or those before the patch)."""
    spec = TREES[tree]
    patches = sorted(spec["patches"].glob("*.patch"))
    names = [patch.name for patch in patches]
    check(spec["last"] in names, f"{spec['last']} is not in the {tree} series")
    check(spec["cycles"] in names, f"{spec['cycles']} is not in the {tree} series")
    if not with_last_patch:
        # The old side is the code immediately before the patch, not the series minus its last file.
        patches = patches[:names.index(spec["last"])]
    target = work / f"{tree}-{'after' if with_last_patch else 'before'}.mm"
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_") and key != "NMB_FRAME_ROWS"}
    run(["python3", "-B", spec["patches"] / "piano-frontend-patch.py", spec["base"] / "NativeBridgeMetalFrontend.mm", target], env=env)
    for patch in patches:
        if patch.name == spec["cycles"]:
            headers = [line for line in patch.read_text().splitlines() if line.startswith(("--- ", "+++ ", "@@ "))]
            check(len(headers) == 3 and headers[:2] == ["--- a/NativeBridgeMetalFrontend.mm", "+++ b/NativeBridgeMetalFrontend.mm"]
                  and headers[2].startswith("@@ "), f"{patch.name} must be a single frontend hunk")
            shutil.copyfile(target, work / "NativeBridgeMetalFrontend.mm")
            run(["git", "apply", "--check", "--unsafe-paths", f"--directory={work}", patch], cwd=ROOT, env=env)
        with patch.open("rb") as source:
            run(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", target],
                stdin=source, env={**env, "LC_ALL": "C"})
    return target


def block(source):
    """The production block from its first comment to the line after it (each must be there once)."""
    for marker in (BLOCK_START, BLOCK_END):
        check(source.count(marker) == 1, f"the patched frontend does not contain exactly once: {marker[:70]}")
    return source[source.index(BLOCK_START):source.index(BLOCK_END)]


def diagnostic_path(previous):
    """The file the previous block asks access() about; the new block must still ask about the same one."""
    marker = 'access("'
    check(previous.count(marker) == 1, "the previous block does not ask about one file")
    return previous[previous.index(marker) + len(marker):].split('",F_OK)', 1)[0]


def child_env(settings, force):
    """The environment of one case: no injection, none of the switch, then this case's registry."""
    env = {key: value for key, value in os.environ.items()
           if key != "DYLD_INSERT_LIBRARIES" and key != SWITCH and not key.startswith("SF_PROBE_")}
    env["OS_ACTIVITY_MODE"] = "disable"   # NSLog's lines are not what is checked: keep them out of the host's log
    env.update({"SF_PROBE_" + key: value for key, value in settings.items()})
    if force is not None:
        env[SWITCH] = force
    return env


def part_a(work):
    """Both series apply with one and the same patch file; the old guard is gone from each and in each series without it; one block text."""
    copies = [TREES[name]["patches"] / TREES[name]["last"] for name in TREES]
    check(copies[0].read_bytes() == copies[1].read_bytes(), f"{copies[0].name} and {copies[1].name} are not the same file")
    texts, blocks = {}, {}
    for name in TREES:
        after = patched_frontend(work, name, True).read_text()
        methods = after.partition("@implementation NBDeviceMethods\n")[2].partition("\n@end")[0]
        check(methods.count("- (BOOL)hasUnifiedMemory") == 1 and
              "- (BOOL)hasUnifiedMemory {return YES;}" in methods,
              f"the {name} runtime device must define one explicit YES answer for hasUnifiedMemory")
        print(f"PASS {TREES[name]['cycles']} applies as one hunk and the final device answers hasUnifiedMemory")
        before = patched_frontend(work, name, False).read_text()
        # The former deployment-target guard is absent in both patched frontends.
        code = [line for line in lines_with(after, "__IPHONE_OS_VERSION_MIN_REQUIRED") if not line.lstrip().startswith("//")]
        check("kSurfaceFlush" not in after and OLD_GUARD not in after and not code,
              f"the {name} series still carries the iOS-only guard")
        check(lines_with(before, "__IPHONE_OS_VERSION_MIN_REQUIRED") == [OLD_GUARD] and
              lines_with(before, "kSurfaceFlush") == [OLD_FALSE, OLD_TRUE, OLD_FIRST],
              f"the {name} series without the patch is not the code the patch replaces")
        new_block, old_block = block(after), block(before)
        for needed in NEEDED:
            check(needed in new_block, f"the {name} block does not contain {needed}")
        check(diagnostic_path(new_block) == diagnostic_path(old_block), f"the {name} block asks about another file")
        texts[name], blocks[name] = (after, before), (new_block, old_block)
    check(blocks["public"][0] == blocks["lineage"][0], "the patched block is not the same text in the public and the lineage tree")
    check(blocks["public"][1] == blocks["lineage"][1], "the previous block is not the same text in the public and the lineage tree")
    print(f"PASS both series apply, and {TREES['public']['last'][:4]} and {TREES['lineage']['last'][:4]} are one file: the iOS-only "
          "guard is gone from each series and is in each series without the patch")
    print("PASS the patched block and the previous one are each the same text in the public and the lineage tree: "
          "shouldFlushSurfaces() decides")
    return texts, blocks


def kernel_names_the_service():
    """The kernel source that publishes the service the block asks: its class, its registry name, and the property set on it."""
    source = (ROOT / KERNEL_PUBLISH).read_text()
    for needed in KERNEL_SAYS:
        check(source.count(needed) == 1, f"{KERNEL_PUBLISH} does not carry exactly once: {needed[:70]}")
    print(f"PASS {KERNEL_PUBLISH} names the service the block asks ({SERVICE_CLASS}, NativeAdrenoGpu) and sets "
          "NativeAdrenoCoherentImports on it")


# The generated translation unit, in this order: every include first (no system header is read under the macros below), what the
# real file defines above the block, the stand-ins with the prototypes of the calls they replace, the macros, then the production
# block, the previous block and the test.
PREFIX = r'''#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <IOKit/IOKitLib.h>
#include <unistd.h>
#include <time.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <string>
#include <thread>
#include <utility>
#include <vector>

[[noreturn]] static void fail(const char *what) {fprintf(stderr,"FAIL: %s\n",what);exit(1);}
// What the real file defines above the block.
static uint64_t nowUs() {return clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000;}
struct Timed {std::atomic<uint64_t> count{0},total{0},slowest{0};
 void add(uint64_t began){const uint64_t took=nowUs()-began;count++;total+=took;uint64_t seen=slowest.load();while(took>seen && !slowest.compare_exchange_weak(seen,took)){}}};
static Timed gTimeSurfaceFlush;
static std::atomic<uint64_t> gSurfaceFlushBytes,gSurfaceFlushDuplicates;
@interface NBTexture : NSObject
@property(nonatomic) IOSurfaceRef surface;
@end
@implementation NBTexture
@end

// The registry this process is shown: SF_PROBE_SERVICE (an accelerator, or none), SF_PROBE_KIND (a number, a string or no property),
// SF_PROBE_LEVEL and SF_PROBE_FILE (the diagnostic file exists). Read before the blocks' own statics ask access() about that file.
struct Settings {bool service,file;int kind;long long level;};
static long long number(const char *name,long long fallback) {const char *value=getenv(name);return value?atoll(value):fallback;}
static Settings readSettings() {
 const bool service=number("SF_PROBE_SERVICE",1)!=0,file=number("SF_PROBE_FILE",0)!=0;
 return Settings{service,file,(int)number("SF_PROBE_KIND",0),number("SF_PROBE_LEVEL",1)};
}
static const Settings gSet=readSettings();

// The stand-ins. Each keeps the prototype of the call it replaces and counts; nothing is flushed, resolved or asked for real.
static std::atomic<long> gFlushes{0},gFlushBytes{0},gBaseAsks{0},gSizeAsks{0},gAsks{0},gReads{0},gReleases{0},gValues{0},gFrees{0};
typedef std::pair<uintptr_t,size_t> Range;
static std::vector<Range> gRanges;                 // every (address,length) flushed, in order
static std::vector<std::string> gAccessPaths;      // every path access() was asked about
static std::vector<std::string> gClasses;          // every class name IOServiceMatching was asked for
struct Known {IOSurfaceRef surface;void *base;size_t size;};
static std::vector<Known> gKnown;                  // the surfaces, and what the two resolves answer for each
static const Known &known(IOSurfaceRef surface) {
 for(const Known &entry:gKnown)if(entry.surface==surface)return entry;
 fail("a surface that is not in the table was resolved");
}
static void fakeDcacheFlush(void *address,size_t length) {gFlushes++;gFlushBytes+=(long)length;gRanges.emplace_back((uintptr_t)address,length);}
static void *fakeBaseAddress(IOSurfaceRef surface) {gBaseAsks++;return known(surface).base;}
static size_t fakeAllocSize(IOSurfaceRef surface) {gSizeAsks++;return known(surface).size;}
static int fakeAccess(const char *path,int mode) {gAccessPaths.emplace_back(path);return gSet.file && mode==F_OK?0:-1;}
static const io_service_t kService=(io_service_t)0x5f11;   // a handle only the stand-ins see
static CFMutableDictionaryRef gMatching;
static CFMutableDictionaryRef fakeServiceMatching(const char *name) {gClasses.emplace_back(name);return gMatching;}
static io_service_t fakeGetMatchingService(mach_port_t port,CFMutableDictionaryRef matching) {
 gAsks++;
 if(port!=kIOMainPortDefault || matching!=gMatching)fail("the GPU service was not asked for through IOServiceMatching's dictionary");
 return gSet.service?kService:0;
}
static CFTypeRef fakeRegistryProperty(io_registry_entry_t entry,CFStringRef key,CFAllocatorRef allocator,IOOptionBits options) {
 gReads++;
 if(entry!=kService || allocator!=kCFAllocatorDefault || options || CFStringCompare(key,CFSTR("NativeAdrenoCoherentImports"),0)!=kCFCompareEqualTo)
  fail("the property read is not the GPU service's NativeAdrenoCoherentImports");
 if(gSet.kind==2)return NULL;
 gValues++;
 if(gSet.kind==1)return CFStringCreateWithCString(kCFAllocatorDefault,"1",kCFStringEncodingUTF8);
 return CFNumberCreate(kCFAllocatorDefault,kCFNumberLongLongType,&gSet.level);
}
static kern_return_t fakeObjectRelease(io_object_t object) {
 if(object!=kService)fail("another object than the GPU service was released");
 gReleases++;return KERN_SUCCESS;
}
// Every value the registry answers is made by the stand-in above: the block must release each of them exactly once.
static void fakeCFRelease(CFTypeRef value) {
 if(!value)fail("CFRelease of NULL");
 gFrees++;CFRelease(value);
}

#define sys_dcache_flush fakeDcacheFlush
#define IOSurfaceGetBaseAddress fakeBaseAddress
#define IOSurfaceGetAllocSize fakeAllocSize
#define access fakeAccess
#define IOServiceMatching fakeServiceMatching
#define IOServiceGetMatchingService fakeGetMatchingService
#define IORegistryEntryCreateCFProperty fakeRegistryProperty
#define IOObjectRelease fakeObjectRelease
#define CFRelease fakeCFRelease
'''

SUFFIX = r'''
// The test.
static IOSurfaceRef handle() {return (IOSurfaceRef)calloc(1,64);}   // opaque: the block only passes a surface on
static const uintptr_t kBase1=0x400000,kBase2=0x200000;             // the second surface lies lower, so the sort is seen
static const size_t kSize1=0x80000,kSize2=0x40000,kBoth=kSize1+kSize2;
static NBTexture *texture(IOSurfaceRef surface) {NBTexture *texture=[NBTexture new];texture.surface=surface;return texture;}
// Four textures a command buffer used: two over one surface, one over another whose base address is lower, one over none (skipped).
static NSMutableSet *usedSet() {
 IOSurfaceRef first=handle(),second=handle();
 gKnown.push_back(Known{first,(void *)kBase1,kSize1});gKnown.push_back(Known{second,(void *)kBase2,kSize2});
 NSMutableSet *set=[NSMutableSet set];
 [set addObject:texture(first)];[set addObject:texture(first)];[set addObject:texture(second)];[set addObject:texture(nil)];
 return set;
}
// What two phases (a commit and a completion) resolved, flushed, counted and timed.
struct Phase {long begin,flushes,base,size,bytes,duplicates,timed;};
static Phase current() {
 return Phase{0,gFlushes.load(),gBaseAsks.load(),gSizeAsks.load(),gFlushBytes.load(),(long)gSurfaceFlushDuplicates.load(),(long)gTimeSurfaceFlush.count.load()};
}
static Phase operator-(const Phase &a,const Phase &b) {
 return Phase{a.begin,a.flushes-b.flushes,a.base-b.base,a.size-b.size,a.bytes-b.bytes,a.duplicates-b.duplicates,a.timed-b.timed};
}
static Phase twice(void (*flush)(NSMutableSet *),NSMutableSet *set) {
 const Phase began=current();flush(set);flush(set);Phase since=current()-began;since.begin=began.flushes;return since;
}
static bool nothing(const Phase &p) {return !p.flushes && !p.base && !p.size && !p.bytes && !p.duplicates && !p.timed;}
// A phase: each of the three textures with a surface is resolved twice, the duplicate range is dropped and two ranges go out, lowest first.
static bool twoSortedRanges(const Phase &p) {
 if(p.flushes!=4 || p.base!=6 || p.size!=6 || p.bytes!=2*(long)kBoth || p.duplicates!=2 || p.timed!=4)return false;
 for(long phase=0;phase<2;++phase)
  if(gRanges[p.begin+2*phase]!=Range{kBase2,kSize2} || gRanges[p.begin+2*phase+1]!=Range{kBase1,kSize1})return false;
 return true;
}
static int wrong(const char *label,const char *what) {fprintf(stderr,"FAIL: %s: %s\n",label,what);return 1;}

// case <label> <maintained 0|1> <registry asks> <property reads> <the diagnostic file 0|1>
static int modeCase(int argc,char **argv) {
 if(argc!=7)return 2;
 const char *label=argv[2];const bool expect=!strcmp(argv[3],"1"),file=!strcmp(argv[6],"1");
 const long asks=atol(argv[4]),reads=atol(argv[5]);
 for(const std::string &path:gAccessPaths)
  if(path!=SF_DIAGNOSTIC_PATH)return wrong(label,"access() was asked about another file");
 if(gAccessPaths.empty() || gSet.file!=file)return wrong(label,"the diagnostic file was not asked about, or this case's file flag differs");
 const bool answer=shouldFlushSurfaces();
 if(answer!=expect) {
  fprintf(stderr,"FAIL: %s: shouldFlushSurfaces() is %s, not %s\n",label,answer?"true":"false",expect?"true":"false");return 1;
 }
 // values: the property values the registry makes in this case (a service, and a number or a string for it); each is released once.
 const long values=asks && gSet.service && gSet.kind!=2?1:0;
 if(gAsks.load()!=asks || gReads.load()!=reads || gReleases.load()!=(asks && gSet.service?1:0) || gValues.load()!=values || gFrees.load()!=values)
  return wrong(label,"the registry was asked, read, released or answered another number of times");
 if(asks && ((long)gClasses.size()!=1 || gClasses[0]!=SF_SERVICE_CLASS))return wrong(label,"the published GPU service was not asked for by its class name");
 // The decision is taken once: a commit and a completion must not ask the registry again.
 const long asked=gAsks.load(),read=gReads.load(),made=gValues.load(),freed=gFrees.load(),released=gReleases.load();
 NSMutableSet *set=usedSet();
 if((long)set.count!=4)return wrong(label,"the set of used textures");
 const Phase now=twice(flushSurfaces,set),previous=twice(flushSurfacesBefore,set);
 if(gAsks.load()!=asked || gReads.load()!=read || gValues.load()!=made || gFrees.load()!=freed || gReleases.load()!=released)
  return wrong(label,"a commit or a completion asked the registry again");
 if(expect?!twoSortedRanges(now):!nothing(now))return wrong(label,"the new block's counts over a commit and a completion");
 if(file?!nothing(previous):!twoSortedRanges(previous))return wrong(label,"the previous block's counts over a commit and a completion");
 if(gSurfaceFlushBytes.load()!=(uint64_t)(now.bytes+previous.bytes))return wrong(label,"the flushed-bytes counter");
 if(expect)
  printf("PASS %s: the new block flushes 2 sorted ranges a phase (6 resolves, duplicates +1, %ld bytes; registry asked %ld, property read %ld); "
         "the previous block the same\n",label,(long)kBoth,asks,reads);
 else
  printf("PASS %s: the new block resolves and flushes nothing (registry asked %ld, property read %ld); the previous block %s%s\n",
         label,asks,reads,file?"flushed nothing either":"flushed 2 sorted ranges a phase",file?"; access() saw the diagnostic file only":"");
 return 0;
}

// threads <label> <maintained 0|1> <registry asks> <property reads>
static int modeThreads(int argc,char **argv) {
 if(argc!=6)return 2;
 const char *label=argv[2];const bool expect=!strcmp(argv[3],"1");const long asks=atol(argv[4]),reads=atol(argv[5]);
 std::atomic<bool> otherwise{false};
 std::vector<std::thread> threads;
 for(int t=0;t<8;++t)
  threads.emplace_back([&] {for(int i=0;i<20000;++i)if(shouldFlushSurfaces()!=expect)otherwise.store(true);});
 for(std::thread &thread:threads)thread.join();
 if(otherwise.load() || gAsks.load()!=asks || gReads.load()!=reads || gValues.load()!=1 || gFrees.load()!=1)
  return wrong(label,"threads asking at once got another answer, or the registry was asked, read, made or released more than once");
 printf("PASS %s: 8 threads x 20000 asks all answer %s; registry asked %ld, property read %ld\n",label,expect?"true":"false",asks,reads);
 return 0;
}

// empty <label>
static int modeEmpty(int argc,char **argv) {
 if(argc!=3)return 2;
 flushSurfaces([NSMutableSet set]);
 if(gFlushes.load() || gBaseAsks.load() || gSizeAsks.load() || gAsks.load() || gReads.load())
  return wrong(argv[2],"an empty set resolved, flushed or asked something");
 printf("PASS %s: nothing is resolved or flushed, and the registry is not asked (asked 0)\n",argv[2]);
 return 0;
}

int main(int argc,char **argv) {
 @autoreleasepool {
  gMatching=CFDictionaryCreateMutable(kCFAllocatorDefault,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
  if(argc<3)return 2;
  if(!strcmp(argv[1],"case"))return modeCase(argc,argv);
  if(!strcmp(argv[1],"threads"))return modeThreads(argc,argv);
  if(!strcmp(argv[1],"empty"))return modeEmpty(argc,argv);
  return 2;
 }
}
'''


def write_unit(path, new_block, previous_block, diagnostic):
    """One translation unit: the new block, then the previous one under its own names (its #if yields kSurfaceFlush=true here)."""
    previous = previous_block.replace("gSkipSurfaceFlush", "gSkipSurfaceFlushBefore").replace(OLD_HEAD, BEFORE_HEAD)
    check(previous.count(BEFORE_HEAD) == 1 and previous.count("gSkipSurfaceFlushBefore") == 2, "the previous block was not renamed")
    path.write_text(f"#define SF_DIAGNOSTIC_PATH {json.dumps(diagnostic)}\n#define SF_SERVICE_CLASS {json.dumps(SERVICE_CLASS)}\n" + PREFIX + new_block + "\n" + previous + "\n" + SUFFIX)


def compile_unit(source, executable, arch):
    run(["xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-fobjc-arc", "-O1", "-std=c++17", "-Wall", "-Wextra", "-Werror",
         "-x", "objective-c++", source, "-o", executable, "-framework", "Foundation", "-framework", "IOSurface",
         "-framework", "IOKit", "-framework", "CoreFoundation"])


def arguments(mode, label, settings, maintained, asks, reads):
    """The program's arguments after the mode: the label, then what the case expects."""
    rows = [label]
    if mode != "empty":
        rows += ["1" if maintained else "0", str(asks), str(reads)]
    if mode == "case":
        rows.append("1" if "FILE" in settings else "0")
    return rows


def reports(executable, mode, row, force=None):
    """One process of the program; it must print exactly one PASS line, which is passed on."""
    label, settings, maintained, asks, reads = row
    result = run([executable, mode, *arguments(mode, label, settings, maintained, asks, reads)], env=child_env(settings, force))
    check(result.stdout.count("PASS ") == 1 and "FAIL" not in result.stdout, f"{label}: the program printed {result.stdout.strip()!r}")
    print(result.stdout, end="")


def part_b(work, arch, blocks, diagnostic):
    """The production block beside the previous one; each case in a process of its own."""
    unit, executable = work / "surface_flush_host.mm", work / "surface-flush-host"
    write_unit(unit, blocks[0], blocks[1], diagnostic)
    compile_unit(unit, executable, arch)
    for label, settings, force, maintained, asks, reads in CASES:
        reports(executable, "case", (label, settings, maintained, asks, reads), force)
    for label, settings, maintained, asks, reads in THREADS:
        reports(executable, "threads", (label, settings, maintained, asks, reads))
    reports(executable, "empty", (EMPTY[0], EMPTY[1], False, 0, 0))


def part_c(work, arch, blocks, diagnostic):
    """Compile each policy mutant and check that its targeted case fails."""
    for index, (name, old, new, case) in enumerate(MUTANTS):
        check(blocks[0].count(old) == 1, f"the block does not contain exactly once: {old}")
        unit, executable = work / f"mutant{index}.mm", work / f"mutant{index}"
        write_unit(unit, blocks[0].replace(old, new), blocks[1], diagnostic)
        compile_unit(unit, executable, arch)
        label, settings, force, maintained, asks, reads = case
        command = [str(executable), "case", *arguments("case", label, settings, maintained, asks, reads)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=300, env=child_env(settings, force))
        verdicts = [line for line in result.stderr.splitlines() if line.startswith("FAIL:")]
        check(result.returncode != 0 and verdicts and not result.stdout,
              f"the mutant is alive: {name} ({label} does not fail)")
        print(f"PASS mutant {name} is caught: {verdicts[0]}")


def compiles(work, tree):
    """The whole patched frontend of a tree, an object only, with the production flags (-O1 for -O2)."""
    spec = TREES[tree]
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).stdout.strip()
    command = ["xcrun", "clang++", "-target", "arm64e-apple-macos14.0", "-isysroot", sdk, "-fobjc-arc", "-O1", "-std=c++17",
               "-Wno-deprecated-declarations", *spec["more"], "-c", "-x", "objective-c++",
               *[f"-I{path}" for path in (spec["base"], spec["patches"])], "-fno-objc-msgsend-selector-stubs",
               work / f"{tree}-after.mm", "-o", work / f"{tree}.o"]
    began = time.monotonic()
    result = subprocess.run([str(part) for part in command], capture_output=True, text=True, timeout=900)
    seconds = time.monotonic() - began
    check(result.returncode == 0,
          f"the patched {tree} frontend does not compile:\n" + "\n".join(result.stderr.splitlines()[:25]))
    print(f"PASS the patched {tree} frontend compiles for arm64e-apple-macos14.0 ({seconds:.0f} s)")


def main():
    try:
        with tempfile.TemporaryDirectory(prefix="nam-surface-flush-") as temporary:
            work = Path(temporary).resolve()
            arch = "arm64e" if platform.machine() == "arm64" else "x86_64"
            kernel_names_the_service()
            _, blocks = part_a(work)
            lineage = blocks["lineage"]
            diagnostic = diagnostic_path(lineage[1])
            part_b(work, arch, lineage, diagnostic)
            part_c(work, arch, lineage, diagnostic)
            for tree in TREES:
                compiles(work, tree)
    except Failure as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
    print("RESULT PASS")


if __name__ == "__main__":
    main()
