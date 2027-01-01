# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the guard on the patched UniXNU checkout. Pass its root as argv[1]."""
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(sys.argv.pop(1)) if __name__ == "__main__" and len(sys.argv) > 1 else None
MENU = Path(__file__).resolve().parents[3] / "firmware/bootmenu/guard/PianoMenu.inc"
STAGE = runpy.run_path(str(Path(__file__).resolve().parents[1] / "stage_guard.py"))

STUBS = r"""
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#define STATIC static
#define VOID void
#define CONST const
#define IN
#define OUT
#define FALSE 0
typedef unsigned long UINTN;
typedef int BOOLEAN;
typedef void *EFI_HANDLE;
typedef __WCHAR_TYPE__ CHAR16;
typedef char CHAR8;
enum {UniXNUEntryAction, UniXNUEntryXnu, UniXNUEntryLinux, UniXNUEntryEfi};
typedef struct {CHAR8 *Id; CHAR16 *Title, *Path; int Type; EFI_HANDLE Volume;} UNIXNU_ENTRY;
typedef struct {UNIXNU_ENTRY *Entries; UINTN EntryCount; EFI_HANDLE Volume;} UNIXNU_CONFIG;
#define AsciiStrCmp strcmp
#define AsciiDup strdup
#define FreePool free
static UINTN StrSize(const CHAR16 *s) {UINTN n=0; while (s[n++]) {} return n*sizeof(*s);}
static void *AllocateCopyPool(UINTN n,const void *p) {return memcpy(malloc(n),p,n);}
static void *GrowArray(void **a,UINTN *count,UINTN size)
{
    *a=realloc(*a,(*count+1)*size);
    return memset((char *)*a+(*count)++*size,0,size);
}
/* Only GRUB is on the disk: no /boot/piano set. */
static int esp;
static BOOLEAN uefi_picker_has_file(EFI_HANDLE v,const CHAR16 *p) {(void)v;(void)p;return FALSE;}
static const CHAR16 *uefi_picker_find_ubuntu(EFI_HANDLE first,EFI_HANDLE *v)
{
    (void)first; *v=&esp; return L"\\EFI\\ubuntu\\grubaa64.efi";
}
"""

MAIN = r"""
int main(void)
{
    UNIXNU_CONFIG c={0};
    UNIXNU_ENTRY *e=GrowArray((void **)&c.Entries,&c.EntryCount,sizeof(*e));
    e->Id=strdup("linux"); e->Type=UniXNUEntryLinux; e->Path=L"/boot/piano/vmlinuz";
    AddUbuntuLoader(&c);
    assert(c.EntryCount==2 && c.Entries[1].Type==UniXNUEntryEfi && c.Entries[1].Volume==&esp);
    assert(!strcmp(c.Entries[1].Id,"ubuntu"));
    return 0;
}
"""


@unittest.skipUnless(ROOT, "requires a UniXNU checkout with firmware/patches/unixnu applied")
class StageGuard(unittest.TestCase):
    def test_whole_series_stages(self):
        self.assertTrue(list(STAGE["delta"](ROOT)))

    def test_once_maintenance_precedes_the_automatic_target(self):
        text = MENU.read_text()
        self.assertLess(text.index("uefi_picker_record_wants_maint ("), text.index("return Auto;"))

    def test_the_text_list_is_gone(self):
        text = STAGE["edit"]("Menu.c", (ROOT / STAGE["LIB"] / "Menu.c").read_text())
        self.assertIn('#include "PianoPicker/guard/PianoMenu.inc"', text)
        main = STAGE["edit"]("Main.c", (ROOT / STAGE["LIB"] / "Main.c").read_text())
        for name in ("UniXNUMenuRun", "UniXNUMenuRunTools", "DrawCountdown", "PianoTools"):
            self.assertIsNone(re.search(rf"\b{name}\b", text + main), name)

    def test_grub_ubuntu_stays_beside_the_direct_boot_candidate(self):
        text = STAGE["edit"]("Config.c", (ROOT / STAGE["LIB"] / "Config.c").read_text())
        body = re.search(r"^STATIC\nVOID\nAddUbuntuLoader \(.*?^}", text, re.M | re.S).group()
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "loader.c"
            src.write_text(STUBS + body + MAIN)
            subprocess.run(["clang", "-std=c11", "-D_DARWIN_C_SOURCE", src, "-o", Path(tmp) / "loader"], check=True)
            subprocess.run([Path(tmp) / "loader"], check=True)


if __name__ == "__main__":
    unittest.main()
