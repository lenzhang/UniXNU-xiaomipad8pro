#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A surface the GPU wrote reports the accelerator as its device: IOSurfaceGetRegistryID(surface) == MTLDevice.registryID.

Metal hands our plugin the IOAccelerator service (AGXAccelerator), and the plugin answers registryID with that service's registry
entry ID (pinned by the bundle test: "Direct registration changed the accelerator identity"). IOSurface reports the entry ID of the
device cache's key. This runs the production AGXAccelerator::start and the publish shell's function behind it against the IOSurface
model: the key must be the accelerator itself, not the service it matched on, and must be set before a client can open it. The same start publishes "gpu-core-count" before anybody can find the service: PyTorch's MPS
device and system_profiler read it there, as a number. W-648: so are "vendor-id" (data) and "model" (a string), on the accelerator itself:
Unreal Engine reads them there and not from its parents."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

A830 = Path(__file__).resolve().parents[2]
CORE = A830 / 'adreno830'
IOLIB = r'''
#pragma once
#include <IOKit/IOTypes.h>
#include <cstdlib>
#include <cstring>
#include <mutex>
struct IOLock {std::mutex mutex;};
inline IOLock *IOLockAlloc() {return new IOLock;}
inline void IOLockLock(IOLock *lock) {lock->mutex.lock();}
inline void IOLockUnlock(IOLock *lock) {lock->mutex.unlock();}
inline void IOLog(const char *,...) {}
#define IONew(type,count) static_cast<type *>(std::calloc(count,sizeof(type)))
#define IODelete(pointer,type,count) do {std::free(pointer);pointer=nullptr;} while(0)
'''
IOTYPES = r'''
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef int IOReturn;
enum : IOReturn {kIOReturnSuccess,kIOReturnNoMemory,kIOReturnBadArgument,kIOReturnBusy,kIOReturnUnsupported,kIOReturnNotReady,kIOReturnNotFound};
'''
FIXTURE = r'''
extern "C" int proc_selfpid(void) {return 1;}
#include <string>
#include "NativeAdrenoABI.h"   /* start() logs NATIVE_ADRENO_PLUGIN_NAME */
#include "NativeAdrenoSurfaceSync.cpp"
#include "HostIOSurface.h"
#include "NativeAdrenoPciIdentity.h"
#include <cstdio>
struct OSData {
    std::string bytes;
    static int live;
    static OSData *withBytes(const void *from,unsigned count) {++live;return new OSData{{static_cast<const char *>(from),count}};}
    void release() {--live;delete this;}
};
int OSData::live;
#define EXPECT(x) do {if(!(x)) {std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}} while(0)
struct IOService : HostRegistryEntry {
    int retained=0;
    bool registered=false;
    void (*on_register)(IOService *)=nullptr;
    void retain() {++retained;}
    void release() {--retained;}
    unsigned long long cores=0;
    unsigned core_bits=0;
    std::string model{},vendor{};
    void setProperty(const char *key,const char *value) {if(!std::strcmp(key,"model"))model=value;}
    void setProperty(const char *key,OSData *value) {if(!std::strcmp(key,"vendor-id"))vendor=value->bytes;}
    void setProperty(const char *key,unsigned long long value,unsigned bits)
    {
        if(!std::strcmp(key,"gpu-core-count")) {cores=value;core_bits=bits;}
    }
    void removeProperty(const char *) {}
    const char *getName() {return "NativeAdrenoGpu";}
    void registerService() {registered=true;on_register(this);}
};
struct IOAccelerator : IOService {bool start(IOService *) {return true;}};
struct AGXAccelerator : IOAccelerator {bool start(IOService *provider);};
static const char NativeAdrenoSandboxGrantList[]="";
@CORES@
static int bootArg(const char *,int value) {return value;}
static void piano_a830_note(const char *,...) {}
static void boot_progress_gpu_event(const char *) {std::exit(2);}
static const NativeAdrenoSurfaceWaiter surfaceWaiter={};
static IOLock *gUtilizationLock;   /* W-097: start() allocates the Device Utilization lock before registerService */
static IOSurfaceRoot *surfaceRoot() {return hostSurfaces.asRoot();}
@SHELL@
@START@
static void *import()
{
    void *cache=nullptr;
    const IOReturn status=native_adreno_surface_ops.attach(7,4096,&hostSurfaces,&cache);
    EXPECT(status==(cache?kIOReturnSuccess:kIOReturnNotReady));
    return cache;
}
static void *imported;
int main()
{
    IOService published{{0x100000a10}};
    AGXAccelerator accelerator;
    accelerator.id=0x100000a11;                       /* MTLDevice.registryID */
    accelerator.on_register=[](IOService *service) {
        EXPECT(service->cores==6 && service->core_bits==32);   /* the Adreno 830's shader processors */
        EXPECT(service->model=="Piano A830 Direct (Apple Metal)");   /* MTLDevice.name of the Direct plugin */
        EXPECT(service->vendor==std::string("\x43\x51\0\0",4) && !OSData::live);   /* Qualcomm, as the parent says */
        imported=import();
    };
    HostSurface *surface=hostSurfaces.create(7,{&hostSurfaces});
    EXPECT(!import());                                /* nothing names the GPU yet: refused, not keyed to something else */
    EXPECT(accelerator.start(&published) && accelerator.registered && accelerator.retained==1);
    EXPECT(imported);                                 /* ready for the first client that finds the service */
    native_adreno_surface_ops.submitted(imported,1,NativeAdrenoSurfaceUse::Writes,0);
    EXPECT(surface->registry_id==accelerator.id);
    EXPECT(NativeAdrenoSurfaceSyncStart(&published,surfaceRoot,&surfaceWaiter)==kIOReturnBusy);
    native_adreno_surface_ops.detach(imported);
    surface->asSurface()->release();
    std::puts("PASS: a surface the GPU wrote reports the accelerator's registry ID; gpu-core-count 6, the vendor and the model are there before the service is found");
    std::fflush(stdout);
    std::_Exit(0);                                    /* the sync thread still waits: glibc's destructors would wait for it */
}
'''


def body(path, signature):
    text = path.read_text()
    begin = text.index('\n' + signature) + 1
    return text[begin:text.index('\n}', begin) + 2]


def main():
    shell, board = CORE / 'NativeAdrenoPublish.cpp', A830 / 'board/PianoA830.cpp'
    cores = re.findall(r'^#define NativeAdrenoGpuCoreCount.*$', (CORE / 'NativeAdrenoPublish.h').read_text(), re.M)
    if len(cores) != 2:
        sys.exit(f'NativeAdrenoPublish.h defines the GPU core count as {cores}')
    # The other publisher (Adreno830Start.cpp's metal prepare step) carries the same property.
    if 'setProperty(NativeAdrenoGpuCoreCountKey,NativeAdrenoGpuCoreCount,32)' not in (CORE / 'Adreno830Start.cpp').read_text():
        sys.exit('Adreno830Start.cpp publishes an accelerator without its core count')
    fixture = FIXTURE.replace('@CORES@', '\n'.join(cores)).replace('@SHELL@', body(shell, 'extern "C" IOReturn native_adreno_accelerator_start(')
                              ).replace('@START@', body(board, 'bool AGXAccelerator::start('))
    starts = [path.name for path in (*CORE.glob('*.cpp'), *board.parent.glob('*.cpp'))
              for _ in re.finditer(r'[=(!]\s*NativeAdrenoSurfaceSyncStart\(', path.read_text())]
    if starts != [shell.name]:
        sys.exit(f'the surface sync is started from {starts}, not once from {shell.name}')
    with tempfile.TemporaryDirectory() as temp:
        temp = Path(temp)
        (temp / 'IOKit').mkdir()
        (temp / 'IOKit/IOLib.h').write_text(IOLIB)
        (temp / 'IOKit/IOTypes.h').write_text(IOTYPES)
        (temp / 'identity.cpp').write_text(fixture)
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-DADRENO830_HOST_TEST', '-I', temp, '-I', CORE, '-I', CORE / 'tests',
                        '-I', CORE.parent / 'kits/AdrenoPM4', CORE / 'Adreno830Status.cpp',
                        temp / 'identity.cpp', CORE / 'tests/A830HostSched.cpp', '-o', temp / 'identity'], check=True)
        return subprocess.run([temp / 'identity']).returncode


if __name__ == '__main__':
    raise SystemExit(main())
