# SPDX-License-Identifier: GPL-2.0-or-later
"""Host checks of NativeBridgeMetalFrontend.mm's callerImage (frontend 0148): a return address is looked up once.

The frontend series is applied to its base tree as source/relink-plugin.sh applies it (the piano edits, then frontend/*.patch in
order) and the production callerImage block is compiled into a small executable with dladdr replaced by a counting wrapper. The
block as it was before 0148 is compiled beside it from the series stopped before that patch, so every answer is compared with
the code the patch replaces. Later frontend patches do not become part of the old-side fixture. No built Metal bridge, no tablet.

Checked, each in a process of its own (the maps live for the process):
  * the same address asked 10,000 times costs one dladdr call, through a caller's return address as the frontend asks and
    directly; a second address of the same image costs one more; every answer is the previous code's;
  * an address no image holds is not kept (dladdr is asked again) and answers Other as before;
  * an image that is unloaded takes its addresses with it: after dlclose the addresses still loaded are looked up again and
    answer as before, and the unloaded one answers Other, never its former class;
  * the address map stops at 4096 entries and keeps serving them;
  * eight threads asking at once answer alike, at most one dladdr call each per address.
"""

import json
import os
import platform
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
FRONTEND_DIR = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
LAST_PATCH = "0148-frontend-caller-image-cache.patch"
NEW_START = "// UniXNU-piano (0148): a return address is looked up once."
OLD_START = "static FamilyImage callerImage(void *address) {"
OLD_COMMENT = "// Cache by image path. An unloaded dylib's return address can be reused by another caller."
BLOCK_END = "// Unclassified callers, including OpenCL, use the legacy capability view."

APP_DYLIB = "Applications/FamilyTest.app/Contents/Frameworks/libMoltenVK.dylib"
CHROME_FRAMEWORK = "app/Google Chrome Framework.framework/Versions/158/Google Chrome Framework"
SYSTEM_FRAMEWORK = "sysroot/System/Library/Frameworks/FamilySystem.framework/Versions/A/FamilySystem"
INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>org.unixnu.test.family</string>
<key>CFBundlePackageType</key><string>APPL</string></dict></plist>
"""
FIXTURE = "int fixture(void) { return 7; }\n"

INCLUDES = r'''#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#endif
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "FamilyCallerPolicy.h"
'''

# The code 0148 replaces, from the series without it: its own maps, its own counter.
BEFORE_PREFIX = INCLUDES + r'''
static std::atomic<long> gBeforeCalls{0};
static int countBefore(const void *address, Dl_info *info) { gBeforeCalls.fetch_add(1); return dladdr(address, info); }
long beforeDladdrCalls() { return gBeforeCalls.load(); }
#define dladdr countBefore
'''

TEST_PREFIX = INCLUDES + r'''
FamilyImage callerImageBefore(void *address);
long beforeDladdrCalls();

static std::atomic<long> gCalls{0};
static int countDladdr(const void *address, Dl_info *info) { gCalls.fetch_add(1); return dladdr(address, info); }
#define dladdr countDladdr
'''

TEST_SUFFIX = r'''
#undef dladdr

static long calls() { return gCalls.load(); }
// The frontend passes a stripped return address; dlsym hands out signed function pointers on arm64e.
static void *stripped(const void *pointer) {
#if __has_feature(ptrauth_calls)
    return const_cast<void *>(__builtin_ptrauth_strip(pointer, ptrauth_key_asia));
#else
    return const_cast<void *>(pointer);
#endif
}
template <typename T> static void *functionAddress(T function) { return stripped(reinterpret_cast<const void *>(function)); }
static int fixtureA(void) { return 1; }
static int fixtureB(void) { return 2; }
static std::string gRoot;
using Fixture = int (*)(void);
static void *load(const char *relative, void **handle) {
    const std::string full = gRoot + relative;
    void *opened = dlopen(full.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!opened) { fprintf(stderr, "FAIL: dlopen %s: %s\n", relative, dlerror()); exit(1); }
    if (handle) *handle = opened;
    Fixture function = reinterpret_cast<Fixture>(dlsym(opened, "fixture"));
    if (!function) { fprintf(stderr, "FAIL: no fixture symbol in %s\n", relative); exit(1); }
    return functionAddress(function);
}
static int fail(const char *what) { fprintf(stderr, "FAIL: %s\n", what); return 1; }
// The frontend's own use, an IMP under objc_msgSend: the callee reads the address its caller returns to. One call site asks.
static void *gCallAddress;
__attribute__((noinline)) static FamilyImage askAsFrontend() {
    gCallAddress = __builtin_return_address(0);
    return callerImage(gCallAddress);
}
static bool sameAsBefore(void *address, FamilyImage answer) { return callerImageBefore(address) == answer; }

static int modeOnce() {
    void *a = functionAddress(fixtureA), *b = functionAddress(fixtureB);
    FamilyImage answer = callerImage(a);
    for (int i = 0; i < 10000; ++i) if (callerImage(a) != answer) return fail("the answer of one address changed");
    if (calls() != 1) return fail("the same address was looked up with dladdr more than once");
    for (int i = 0; i < 10000; ++i) if (callerImageBefore(a) != answer) return fail("the previous code does not answer the same");
    if (beforeDladdrCalls() != 10000) return fail("the previous code did not search on every ask");
    printf("PASS one address, 10001 asks: dladdr calls %ld, the previous code %ld, answer %d\n", calls(), beforeDladdrCalls(), int(answer));
    FamilyImage fromCall = FamilyImage::Metal;
    for (int i = 0; i < 5000; ++i) {
        FamilyImage answer = askAsFrontend();
        if (!i) fromCall = answer; else if (answer != fromCall) return fail("the answer through a return address changed");
    }
    if (calls() != 2 || !sameAsBefore(gCallAddress, fromCall)) return fail("a caller's return address was not looked up once, or differs from the previous code");
    FamilyImage second = callerImage(b);
    for (int i = 0; i < 1000; ++i) if (callerImage(b) != second) return fail("the answer of the second address changed");
    if (calls() != 3 || !sameAsBefore(b, second)) return fail("the second address was not looked up once, or differs from the previous code");
    printf("PASS a return address and a second address of the same image: dladdr calls %ld, answers %d and %d\n", calls(), int(fromCall), int(second));
    void *unmapped = malloc(64);
    for (int i = 0; i < 50; ++i) if (callerImage(unmapped) != FamilyImage::Other) return fail("an address no image holds is not Other");
    if (calls() != 53 || callerImageBefore(unmapped) != FamilyImage::Other) return fail("an address no image holds was kept, or the previous code answers otherwise");
    printf("PASS an address no image holds: asked again each time (dladdr calls %ld), Other as before\n", calls());
    return 0;
}

static int modeUnload() {
    void *appHandle, *chromeHandle, *systemHandle;
    void *app = load(APP, &appHandle), *chrome = load(CHROME, &chromeHandle), *system = load(SYSTEM, &systemHandle);
    FamilyImage appAnswer = callerImage(app), chromeAnswer = callerImage(chrome), systemAnswer = callerImage(system);
    if (appAnswer != FamilyImage::App || chromeAnswer != FamilyImage::Browser || systemAnswer != FamilyImage::Other || calls() != 3)
        return fail("the fixture images are not classified as the family host check classifies them");
    void *self = functionAddress(fixtureA);
    if (callerImage(self) != FamilyImage::Other || calls() != 4) return fail("this program's own address");
    if (!sameAsBefore(app, appAnswer) || !sameAsBefore(chrome, chromeAnswer) || !sameAsBefore(system, systemAnswer) || !sameAsBefore(self, FamilyImage::Other))
        return fail("the previous code answers otherwise before the unload");
    if (dlclose(appHandle)) return fail("dlclose");
    Dl_info info = {};
    if (dladdr(app, &info)) return fail("dyld kept the unloaded fixture image: the unload case cannot be run");
    // The image that left took every address with it: the ones still loaded are looked up again.
    if (callerImage(chrome) != FamilyImage::Browser || calls() != 5) return fail("after an image left, a loaded address answered from a kept entry");
    if (callerImage(system) != FamilyImage::Other || calls() != 6) return fail("after an image left, the system image's address");
    if (callerImage(self) != FamilyImage::Other || calls() != 7) return fail("after an image left, this program's own address");
    if (callerImage(app) != FamilyImage::Other || calls() != 8) return fail("an unloaded address kept its former class");
    if (callerImage(app) != FamilyImage::Other || calls() != 9) return fail("an address no image holds was kept");
    if (callerImage(chrome) != FamilyImage::Browser || calls() != 9) return fail("the addresses were not kept again after the image left");
    if (callerImageBefore(app) != FamilyImage::Other || callerImageBefore(chrome) != FamilyImage::Browser || callerImageBefore(self) != FamilyImage::Other)
        return fail("the previous code answers otherwise after the unload");
    printf("PASS an unloaded image takes its addresses with it: dladdr calls %ld, answers as the previous code's\n", calls());
    return 0;
}

static int modeBound() {
    unsigned long size = 0;
    const uint8_t *text = getsegmentdata((const struct mach_header_64 *)_dyld_get_image_header(0), "__TEXT", &size);
    if (!text || size < 8192) return fail("this program's __TEXT segment is too small for 4097 addresses");
    // The last 4097 bytes of __TEXT: one byte apart, each at or above a symbol of this image.
    const uint8_t *base = text + size - 4097;
    for (unsigned long i = 0; i < 4097; ++i) callerImage(const_cast<uint8_t *>(base + i));
    if (calls() != 4097) return fail("the first pass did not look each address up once");
    for (unsigned long i = 0; i < 4096; ++i) callerImage(const_cast<uint8_t *>(base + i));
    if (calls() != 4097) return fail("an address among the first 4096 was looked up again");
    callerImage(const_cast<uint8_t *>(base + 4096));
    if (calls() != 4098) return fail("the 4097th address was kept beyond the bound");
    callerImage(const_cast<uint8_t *>(base + 4095));
    if (calls() != 4098) return fail("the 4096th address was not kept");
    if (callerImageBefore(const_cast<uint8_t *>(base)) != callerImage(const_cast<uint8_t *>(base))) return fail("the previous code answers otherwise");
    printf("PASS the address map keeps 4096 addresses and looks up the rest every time: dladdr calls %ld\n", calls());
    return 0;
}

static int modeThreads() {
    void *chrome = load(CHROME, nullptr), *self = functionAddress(fixtureA);
    FamilyImage expected[2] = {FamilyImage::Browser, FamilyImage::Other};
    void *addresses[2] = {chrome, self};
    std::atomic<bool> wrong{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back([&, t] {
        for (int i = 0; i < 20000; ++i) {
            void *address = addresses[(i + t) % 2];
            if (callerImage(address) != expected[(i + t) % 2]) wrong.store(true);
        }
    });
    for (std::thread &thread : threads) thread.join();
    if (wrong.load()) return fail("threads asked at once got different answers");
    if (calls() < 2 || calls() > 16) return fail("threads asked at once cost more than one dladdr call each per address");
    if (!sameAsBefore(chrome, FamilyImage::Browser) || !sameAsBefore(self, FamilyImage::Other)) return fail("the previous code answers otherwise");
    printf("PASS eight threads, 320000 asks of two addresses: dladdr calls %ld, answers as the previous code's\n", calls());
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        gRoot = std::string(argv[2]) + "/";
        const char *mode = argv[1];
        if (!strcmp(mode, "once")) return modeOnce();
        if (!strcmp(mode, "unload")) return modeUnload();
        if (!strcmp(mode, "bound")) return modeBound();
        if (!strcmp(mode, "threads")) return modeThreads();
        return 2;
    }
}
'''


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, timeout=300, **kwargs)
    if result.returncode:
        shown = " ".join(str(part) for part in command)[:300]
        raise RuntimeError(f"command failed ({result.returncode}): {shown}\nstdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def patched_frontend(work, with_last_patch):
    """The frontend as source/relink-plugin.sh builds it: the piano edits, then frontend/*.patch in name order."""
    patches = sorted(FRONTEND_DIR.glob("*.patch"))
    if not with_last_patch:
        names = [patch.name for patch in patches]
        if LAST_PATCH not in names:
            raise AssertionError(f"{LAST_PATCH} is not in the series")
        # The old side is the code immediately before 0148, not merely the current series minus its last patch.
        patches = patches[:names.index(LAST_PATCH)]
    target = work / (f"frontend-{'after' if with_last_patch else 'before'}.mm")
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    run(["python3", "-B", str(FRONTEND_DIR / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in patches:
        with patch.open("rb") as source:
            run(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", str(target)],
                stdin=source, env={**env, "LC_ALL": "C"})
    return target.read_text()


def block(source, start):
    """The production block from its first line to the line after it (both must be there)."""
    for marker in (start, BLOCK_END):
        if marker not in source:
            raise AssertionError(f"the patched frontend does not contain: {marker[:70]}")
    begin = source.index(start)
    return source[begin:source.index(BLOCK_END, begin)]


def make_fixtures(work, arch):
    """Three dylibs of one function under the paths the family host check classifies as app, browser and system."""
    contents = work / "Applications/FamilyTest.app/Contents"
    contents.mkdir(parents=True)
    (contents / "Info.plist").write_text(INFO_PLIST)
    source = work / "fixture.c"
    source.write_text(FIXTURE)
    for relative in (APP_DYLIB, CHROME_FRAMEWORK, SYSTEM_FRAMEWORK):
        target = work / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        run(["xcrun", "clang", "-target", f"{arch}-apple-macos14.0", "-dynamiclib", str(source), "-o", str(target)])


def main():
    with tempfile.TemporaryDirectory(prefix="nam-caller-image-") as temporary:
        work = Path(temporary).resolve()
        after = patched_frontend(work, True)
        new_block = block(after, NEW_START)
        if OLD_COMMENT in after:
            raise AssertionError("the previous callerImage is still in the frontend")
        for needed in ("_dyld_register_func_for_remove_image(forgetCallerAddresses)", "kept.addresses.find(address)",
                       "kept.addresses.size()<4096", "kept.images.size()<4096", "dladdr(address,&info)"):
            if needed not in new_block:
                raise AssertionError(f"production callerImage block does not contain {needed}")
        if new_block.index("kept.addresses.find(address)") > new_block.index("dladdr(address,&info)"):
            raise AssertionError("the address map is not checked before dladdr")
        print("PASS the frontend series applies; 0148's address map is searched before dladdr and bounded at 4096")
        # The block 0148 replaces, under the name the test compares with.
        old_block = block(patched_frontend(work, False), OLD_START)
        if OLD_COMMENT not in old_block:
            raise AssertionError("the previous callerImage was not found")
        renamed = old_block.replace(OLD_START, "FamilyImage callerImageBefore(void *address) {")

        arch = "arm64e" if platform.machine() == "arm64" else "x86_64"
        make_fixtures(work, arch)
        definitions = "".join(f"#define {name} {json.dumps(value)}\n" for name, value in
                              (("APP", APP_DYLIB), ("CHROME", CHROME_FRAMEWORK), ("SYSTEM", SYSTEM_FRAMEWORK)))
        generated = work / "caller_image_host.mm"
        previous = work / "caller_image_before.mm"
        executable = work / "caller-image-host"
        generated.write_text(definitions + TEST_PREFIX + new_block + TEST_SUFFIX)
        previous.write_text(BEFORE_PREFIX + renamed + "\n#undef dladdr\n")
        run(["xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-fobjc-arc", "-O1", "-std=c++17", "-Wall", "-Wextra", "-Werror",
             "-x", "objective-c++", f"-I{FRONTEND_DIR}", str(generated), str(previous), "-o", str(executable), "-framework", "Foundation"])

        env = {key: value for key, value in os.environ.items() if key != "DYLD_INSERT_LIBRARIES"}
        for mode in ("once", "unload", "bound", "threads"):
            print(run([str(executable), mode, str(work)], env=env).stdout, end="")

    print("RESULT PASS")


if __name__ == "__main__":
    main()
