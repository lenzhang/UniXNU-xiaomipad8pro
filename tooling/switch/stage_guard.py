#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Emit the Piano guard delta after UniXNULib's board patch series.

Source layout derived from firmware/boot-manager/unixnu-boot-manager.patch
at yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4.
Keep the checkout mutation, including reapplication, in setup-mu.sh.
"""
from difflib import unified_diff
from pathlib import Path
import re
import sys

LIB = Path("package/UniXNUPkg/Library/UniXNULib")


def edit(name, text):
    def sub(pattern, replacement, count=1):
        nonlocal text
        text, n = re.subn(pattern, lambda _: replacement, text, flags=re.M | re.S)
        if n != count:
            raise ValueError(f"{name}: {pattern!r} matched {n}, expected {count}")

    def change(before, after, count=1):
        sub(re.escape(before), after, count)

    def after(anchor, lines):
        change(anchor, anchor + "\n" + lines)

    if name == "Internal.h":
        change("} UNIXNU_ENTRY;", """  CHAR16           *ArgsFile;
  BOOLEAN          PianoFailed;
} UNIXNU_ENTRY;""")
        change("  UniXNUActionUbuntuDefault", "  UniXNUActionFastboot,\n  UniXNUActionLanguage,\n  UniXNUActionUbuntuDefault")
        anchor = "// UniXNU-piano: PianoBootGuard.c"
        change(anchor, """BOOLEAN IsRamPayloadVolume (EFI_HANDLE Volume);
BOOLEAN PianoRamSession (VOID);
EFI_HANDLE PianoFindPartitionByName (CONST CHAR8 *Name);
EFI_STATUS PianoLinuxTree (VOID *Tree);
BOOLEAN PianoLegacyGuard (VOID);
INTN PianoVbusState (VOID);
BOOLEAN PianoHasTrustCache (EFI_HANDLE Volume, CONST CHAR16 *Path);
UINTN PianoIdleSeconds (VOID);
UINTN PianoResumeSeconds (VOID);
UINTN PianoIdleTarget (UNIXNU_CONFIG *Config);
unsigned PianoMenuNotice (CONST UNIXNU_CONFIG *Config);
CONST UNIXNU_ENTRY *PianoStarting (CONST UNIXNU_ENTRY *E);

""" + anchor)
        sub(r"^UINTN\nUniXNUMenuRun \(.*?^UniXNUMenuRunTools \(.*?\);\n\n", "")
    elif name == "UniXNULib.inf":
        for section, line in [
                ("Packages", "SiliciumPkg/SiliciumPkg.dec"), ("LibraryClasses", "HobLib"),
                ("Guids", "gSiliciumEntryArgHobGuid"), ("Protocols", "gEfiPartitionInfoProtocolGuid"),
                ("Protocols", "gEfiBlockIoProtocolGuid")]:
            if line not in text:
                after("[" + section + "]", "  " + line)
    elif name == "Config.c":
        change("STATIC\nBOOLEAN\nIsRamPayloadVolume (", """STATIC BOOLEAN mRamSession;

BOOLEAN PianoRamSession (VOID)
{
  return mRamSession;
}

BOOLEAN
IsRamPayloadVolume (""")
        change("The volume UniXNU was started from wins; then the boot image's RAM payload; then every other volume.",
               "An attached RAM payload is isolated, including when its configuration fails.")
        # A temporary image with an absent or malformed config must never
        # select the ESP or acknowledge a previous installed attempt.
        change("    Loaded = TryVolume (Config, Self->DeviceHandle);", """    if (Self->DeviceHandle && IsRamPayloadVolume (Self->DeviceHandle)) {
      mRamSession = TRUE;
      Loaded = TryVolume (Config, Self->DeviceHandle);
    }""")
        after(r"      for (Pass = 0; Pass < 2 && !Loaded && Config->Error[0] == '\0'; Pass++) {",
              "        if (Pass && mRamSession) break;")
        change("            Loaded = TryVolume (Config, Handles[Index]);", """            if (Pass == 0) mRamSession = TRUE;
            Loaded = TryVolume (Config, Handles[Index]);""")
        after("  Entry->Volume = Config->Volume;", """  if (TomlGetString (Table, "volume", NULL) != NULL) {
    Entry->Volume = IsRamPayloadVolume (Config->Volume) ? NULL :
      PianoFindPartitionByName (TomlGetString (Table, "volume", NULL));
  }""")
        after('  Entry->Args   = UniXNUAsciiToUnicode (TomlGetString (Table, "args", NULL));',
              '  Entry->ArgsFile = MakePath (UNIXNU_CONFIG_DIR, TomlGetString (Table, "args_file", NULL));')
        after("      Entry->Action = UniXNUActionUbuntuDefault;", """    } else if (AsciiStrCmp (Action, "fastboot") == 0) {
      Entry->Action = UniXNUActionFastboot;
    } else if (AsciiStrCmp (Action, "language") == 0) {
      Entry->Action = UniXNUActionLanguage;""")
        # No usable unixnu.toml: HyperOS, Restart and Shut Down stay.
        change(r'''  "id = \"tools\"\n"
  "title = \"Tools\"\n"
  "type = \"action\"\n"
  "action = \"tools\"\n";''', r'''  "id = \"android\"\n"
  "title = \"HyperOS\"\n"
  "type = \"action\"\n"
  "action = \"android\"\n";''')
        for os in ["Ubuntu", "Windows"]:
            call = f"Add{os}Loader (Config);"
            change(call, "if (!PianoRamSession ()) " + call, 2)
    elif name == "Inject.c":
        anchor = "  if (!EFI_ERROR (Status)) {\n    //\n    // Global (config + kits) first, then the entry's own, /chosen last."
        change(anchor, """  if (!EFI_ERROR (Status) && (Entry->Type == UniXNUEntryLinux)) {
    Status = PianoLinuxTree (Tree);
  }

""" + anchor)
    elif name == "Boot.c":
        change("    case UniXNUActionUbuntuDefault:", """    case UniXNUActionFastboot:
      return PianoBootGuardEnterAblFastboot ();
    case UniXNUActionUbuntuDefault:""")
        change("&& PianoBootGuardEntryIsPersistent (Entry->Args)",
               "&& PianoLegacyGuard () && PianoBootGuardEntryIsPersistent (Entry->Args)", 2)
    elif name == "Main.c":
        after('#include "piano_gh_wdt.h"', '#include "PianoPicker/guard/PianoBridge.inc"')
        after("  UniXNUUiInit (&Config, &Ui);", """  Status = PianoMenuBegin (&Config);
  if (EFI_ERROR (Status)) return Status;""")
        change("    Entry = &Config.Entries[Index];", """    if (Index >= Config.EntryCount) {
      (VOID)UniXNUToolsStopPogo ();
      (VOID)UniXNUPickerShutdown ();
      return PianoTerminal (FALSE);
    }
    Entry = &Config.Entries[Index];""")
        change("UniXNUBootEntry (ImageHandle, &Config, &BootCopy);",
               "PianoStart (ImageHandle, &Config, &BootCopy, Index);")
    elif name == "Menu.c":
        after("#include <Library/TimerLib.h>", '''#include "PianoPicker/guard/PianoWait.h"
#include "PianoPicker/guard/PianoEntries.h"''')
        # The start menu (PianoMenu.inc) is the only menu: UniXNULib's own list and its Tools page go.
        sub(r"^STATIC\nVOID\nDrawCountdown \(.*?^(?=BOOLEAN\nUniXNUMenuConfirm \()",
            '#include "PianoPicker/guard/PianoMenu.inc"\n\n')
        sub(r"^#define TICK_MS .*?^#endif\n\n", "")
        change("(gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke",
               "(gST->ConIn != NULL) && gST->ConIn->ReadKeyStroke && !EFI_ERROR (gST->ConIn->ReadKeyStroke")
    elif name == "PianoBootGuard.c":
        # Preserve "unknown" when charger discovery or a Type-C read fails.
        # Existing legacy SDAM policy still uses its boolean view.
        start = text.index("STATIC\nBOOLEAN\nUsbVbusPresent (")
        end = text.index("\n}", start) + 2
        probe = text[start:end]
        tri = probe.replace("STATIC\nBOOLEAN\nUsbVbusPresent (", "INTN\nPianoVbusState (")
        change(probe, tri.replace("return FALSE;", "return -1;") + """

STATIC BOOLEAN UsbVbusPresent (VOID)
{
  return PianoVbusState () > 0;
}""")
    return text


def delta(root):
    for name in ("Internal.h", "UniXNULib.inf", "Config.c", "Inject.c", "Boot.c",
                 "Main.c", "Menu.c", "PianoBootGuard.c"):
        path = LIB / name
        src = (root / path).read_text()
        dst = edit(name, src)
        yield from unified_diff(src.splitlines(True), dst.splitlines(True), f"a/{path}", f"b/{path}")


if __name__ == "__main__":
    sys.stdout.write("".join(delta(Path(sys.argv[1]))))
