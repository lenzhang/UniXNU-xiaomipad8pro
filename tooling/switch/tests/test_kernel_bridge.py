# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Link the N16 kernel diff's journal and sysctl callers with host-only IO."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


root = Path(__file__).resolve().parents[3]


def between(text, first, last):
    begin = text.index(first)
    return text[begin:text.index(last, begin)]


class KernelBridge(unittest.TestCase):
    def test_flag_and_guard(self):
        if __name__ != "__main__" and "pianoJournal (int op)" not in (root / "package/NativeUfs/NativeUfs.cpp").read_text():
            self.skipTest("Pass the composed kernel export as argv[1]")
        ufs = (root / "package/NativeUfs/NativeUfs.cpp").read_text()
        dwc = (root / "package/PianoDwc3/PianoDwc3.cpp").read_text()
        journal = between(ufs, "namespace {\nstruct JournalLease", "static bool openBootJournal")
        sysctl = between(dwc, "int sysctlInstalled(", "int sysctlBootflag(")
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)
            src = path / "bridge.cpp"
            src.write_text(STUBS + journal + CALLS + sysctl + MAIN)
            exe = path / "test"
            subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", root / "firmware/bootmenu/guard",
                            "-I", Path(__file__).resolve().parents[3] / "firmware/selector",
                            src, "-o", exe], check=True)
            subprocess.run([exe], check=True)


STUBS = r"""
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include "bootflag.h"
#include "PianoMailbox.h"
constexpr unsigned PN_BLOCK = 4096;
using IOReturn = int;
enum {kIOReturnSuccess, kIOReturnIOError, kIOReturnNoMemory, kIOReturnNotReady};
struct StoreWindow {unsigned first, blocks;};
struct IOLock {bool locked;};
void IOLockLock(IOLock *l){assert(!l->locked); l->locked=true;}
void IOLockUnlock(IOLock *l){assert(l->locked); l->locked=false;}
void *IOMallocData(size_t n){return malloc(n);}
void IOFreeData(void *p,size_t){free(p);}
struct PnIo {
    void *context;
    int (*read)(void *,unsigned,unsigned,void *);
    int (*write)(void *,unsigned,unsigned,const void *);
};
static unsigned char disk[2][4096];
static bool busy;
struct NvramLease {
    enum class Purpose {Guard};
    NvramLease(StoreWindow w, Purpose){assert(w.blocks==2);}
    explicit operator bool() const{return !busy;}
    PnIo io() {
        return {this, [](void*, unsigned n,unsigned c,void *b){
            assert(n<2 && c==1);memcpy(b,disk[n],4096);return 1;},
            [](void*,unsigned n,unsigned c,const void *b){
            assert(n<2 && c==1);memcpy(disk[n],b,4096);return 1;}};
    }
};
"""

CALLS = r"""
struct sysctl_oid {};
struct sysctl_req {int *newptr;int value;};
int sysctl_handle_int(sysctl_oid *,int *value,int,sysctl_req *req){
    req->value=*value; if(req->newptr) *value=*req->newptr;return 0;
}
enum class CallerPrivilege {None,Console,Root};
CallerPrivilege role=CallerPrivilege::Root;
int current_task(){return 0;}
CallerPrivilege callerPrivilege(int){return role;}
PianoMailbox gMailbox;
IOLock flag{},journalLock{};
IOLock *gBootflagLock=&flag;
unsigned byte=0;
int journalRequest(int op){
    assert(flag.locked);return pianoJournal(op)==kIOReturnSuccess?0:EIO;
}
int writeFlagLocked(int r){
    assert(flag.locked);return piano_bootflag_apply(byte,r,&byte);
}
"""

MAIN = r"""
int main(){
    gJournal={42,2};
    gJournalLock=&journalLock;
    gMailbox.installed=6;
    sysctl_req read{nullptr,0};
    assert(!sysctlInstalled(nullptr,nullptr,0,&read) && read.value==6);
    int op=STAGE0_ID_LINUX;
    sysctl_req req{&op,0};
    assert(sysctlNextBoot(nullptr,nullptr,0,&req)==ENOENT && !byte);
    op=STAGE0_ID_MENU;
    role=CallerPrivilege::None;
    assert(sysctlNextBoot(nullptr,nullptr,0,&req)==EPERM && !byte);
    role=CallerPrivilege::Console;busy=true;
    assert(sysctlNextBoot(nullptr,nullptr,0,&req)==EIO && !byte);
    busy=false;
    assert(!pianoJournal(PianoMarkXnu));
    assert(!sysctlNextBoot(nullptr,nullptr,0,&req) && byte==0xe2);
    assert(disk[0][16]==STAGE0_BOOT_STAGE_XNU && disk[1][18]==STAGE0_ID_MENU);
    op=PianoAcknowledge;
    assert(!sysctlNextBoot(nullptr,nullptr,0,&req));
    assert(!journalLock.locked && !flag.locked && disk[1][18]==STAGE0_ID_MENU);
}
"""

if __name__ == "__main__":
    root = Path(sys.argv.pop(1)).resolve()
    unittest.main()
