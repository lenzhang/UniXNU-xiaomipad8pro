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
BOOLEAN PianoInstalled (unsigned Id);
BOOLEAN PianoTemporary (VOID);
INTN PianoVbusState (VOID);
VOID PianoGuardSummary (CHAR16 *Line, UINTN Size);
BOOLEAN PianoHasTrustCache (EFI_HANDLE Volume, CONST CHAR16 *Path);
EFI_STATUS PianoClearAttempts (VOID);
UINTN PianoIdleSeconds (VOID);
UINTN PianoResumeSeconds (VOID);
UINTN PianoIdleTarget (UNIXNU_CONFIG *Config);

""" + anchor)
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
        after("  UniXNUUiInit (&Config, &Ui);", """  Status = PianoMenuBegin (&Config, &Ui);
  if (EFI_ERROR (Status)) return Status;""")
        change("    Entry = &Config.Entries[Index];", """    if (Index >= Config.EntryCount) {
      (VOID)UniXNUToolsStopPogo ();
      (VOID)PianoToolsUnregister ();
      (VOID)UniXNUPickerShutdown ();
      return PianoTerminal (FALSE);
    }
    Entry = &Config.Entries[Index];""")
        change("Status = PianoBootGuardClear (TRUE, NULL, NULL);",
               "Status = PianoLegacyGuard () ? PianoBootGuardClear (TRUE, NULL, NULL) : PianoClearAttempts ();")
        change("UniXNUBootEntry (ImageHandle, &Config, &BootCopy);",
               "PianoStart (ImageHandle, &Config, &BootCopy, Index);")
    elif name == "Menu.c":
        after("#include <Library/TimerLib.h>", '''#include "PianoPicker/guard/PianoWait.h"
#include "PianoPicker/guard/PianoEntries.h"''')
        sub(r"^UniXNUToolsWaitKey \(.*?^\}", """UniXNUToolsWaitKey (
  OUT EFI_INPUT_KEY *Key,
  OUT BOOLEAN *FromPogo OPTIONAL
  )
{
  return Key && PianoWaitKey (Key, FromPogo, PianoIdleSeconds (), FALSE);
}""")
        sub(r"^STATIC\nVOID\nHoldPogoFailure \(.*?^UniXNUMenuRun \(.*?^\}",
            '#include "PianoPicker/guard/PianoFullMenu.inc"')
        # PianoChoose applies the record's OS preference. Its once-maintenance
        # request (patch 0014, the updater's restart) is still answered here.
        sub(r"^    Preferred = uefi_picker_preferred_from_record \(.*?^  Available = ", """  }

  if (Preferred == PICKER_OPTIONS || PianoIdleTarget (Config) >= Config->EntryCount ||
      Config->Timeout < 0 || Ui->Notice[0]) return FALSE;
  uefi_picker_set_idle (PianoIdleSeconds ());
  Available = """)
        sub(r" A\n  // record fresh for this boot .*? as it is\.\n",
            "\n  // PianoChoose has already applied the OS it names.\n")
        change("case UniXNUActionAndroid:  Action", """case UniXNUActionFastboot: Action = PICKER_FASTBOOT; break;
        case UniXNUActionAndroid:  Action""")
        sub(r'\} else if \(\(AsciiStrCmp \(Entry->Id, "ubuntu"\).*?Action = PICKER_BOOT_UBUNTU;\n        \}',
            """} else if (PianoUbuntu (Entry)) {
        Action = PICKER_BOOT_UBUNTU;""")
        sub(r'\} else if \(\(Entry->Type == UniXNUEntryXnu\) &&\n +\(\(AsciiStrCmp .*?Action = PICKER_BOOT_MACOS;\n        \}',
            """} else if (bh_str_eq (PianoPolicyId (Entry), "macos") ||
                 (PianoPrevious (Entry) && Config->DefaultIndex == Index)) {
        Action = PICKER_BOOT_MACOS;""")
        change("(gST->ConIn != NULL) && !EFI_ERROR (gST->ConIn->ReadKeyStroke",
               "(gST->ConIn != NULL) && gST->ConIn->ReadKeyStroke && !EFI_ERROR (gST->ConIn->ReadKeyStroke")
        change("  gBS->Stall (500000);", "  PianoCaption (Ui, Entry, TRUE);")
        change("UniXNUToolsWaitKey (&Key, NULL)", "PianoWaitKey (&Key, NULL, PianoIdleSeconds (), TRUE)")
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
    elif name == "PianoTools.c":
        after("#include <Library/TimerLib.h>", '''#include "piano_gh_wdt.h"
#include "PianoPicker/guard/PianoWait.h"
#include "PianoPicker/guard/stage0_handoff.h"''')
        sub(r"^EntryXnuPayloadPresent \(.*?^}", """EntryXnuPayloadPresent (IN UNIXNU_ENTRY *Entry)
{
  return Entry && Entry->Type == UniXNUEntryXnu;
}""")
        sub(r"^EntryMaintPayloadPresent \(.*?^}", """EntryMaintPayloadPresent (IN UNIXNU_ENTRY *Entry)
{
  return Entry && Entry->Type == UniXNUEntryLinux;
}""")
        change("Enabled[0] = Readable && Info.owned && Ee0;\n    Enabled[1] = RbOk;",
               "Enabled[0] = PianoLegacyGuard () ? (Readable && Info.owned && Ee0) : !PianoTemporary ();\n    Enabled[1] = RbOk;")
        change('L"Clear Bootloop Guard (0x4A -> 0x00)"', 'L"Clear boot failure counts"')
        change("Recovery & Bootloop Guard  (SDAM 0x7100[0x4A])", "Recovery and boot guard")
        change("Boot macOS Rollback (macos-rollback)", "Boot previous macOS")
        change("Boot macOS Diagnostic (macos-27.3-diag)", "Boot macOS Diagnostic")
        change('    if (!Readable) {\n      ToolsText (Gop, Content, Left + Ch / 2, Y + Ch / 2, L"SDAM 0x714A',
               """    if (!PianoLegacyGuard ()) {
      PianoGuardSummary (Line, sizeof (Line));
      ToolsText (Gop, Content, Left + Ch / 2, Y + Ch / 2, Line, Scale, mText, mCard, Width - Ch);
    } else if (!Readable) {
      ToolsText (Gop, Content, Left + Ch / 2, Y + Ch / 2, L"SDAM 0x714A""")
        change('L"Bootloop guard cleared (0x%02x -> 0x%02x verified)", Old, New', 'L"Boot failure counts cleared"')
        for index, target in enumerate(["MACOS", "ANDROID", "LINUX", None, "ANDROID", "LINUX"]):
            line = f"Enabled[{index}] = Readable && Info.owned && Ee0"
            gate = f"PianoInstalled (STAGE0_ID_{target})" if target else "!PianoTemporary ()"
            change(line, line + " && " + gate)
        change("St = PianoBootGuardClear (FALSE, &Old, &New);",
               "St = PianoLegacyGuard () ? PianoBootGuardClear (FALSE, &Old, &New) : PianoClearAttempts ();")
        # Preserve the 5 ms poll period of the active USB mass-storage transport.
        change("  EFI_EVENT   PollTimer = NULL;\n  UINTN       Signaled;\n", "")
        sub(r"^  Status = gBS->CreateEvent \(EVT_TIMER, TPL_CALLBACK, NULL, NULL, &PollTimer.*?^  AssignAttempted = TRUE;", "  AssignAttempted = TRUE;")
        change("gBS->WaitForEvent (1, &PollTimer, &Signaled)", "PianoMenuWait (5000)")
        sub(r"^  if \(PollTimer != NULL.*?^  }\n", "")
        for extra in [", CloseStatus = EFI_SUCCESS", " || (CloseStatus != EFI_SUCCESS)",
                      " close event=%r", ", timer %r"]:
            change(extra, "")
        change(", CloseStatus", "", 2)
        for part in text.split("  gBS->Stall (300000);")[1:]:
            before = part.split("!UniXNUToolsWaitKey (&Key, NULL)", 1)[0]
            change("  gBS->Stall (300000);" + before + "!UniXNUToolsWaitKey (&Key, NULL)",
                   before + "!PianoWaitKey (&Key, NULL, PianoIdleSeconds (), TRUE)")
    return text


def delta(root):
    for name in ("Internal.h", "UniXNULib.inf", "Config.c", "Inject.c", "Boot.c",
                 "Main.c", "Menu.c", "PianoTools.c", "PianoBootGuard.c"):
        path = LIB / name
        src = (root / path).read_text()
        dst = edit(name, src)
        yield from unified_diff(src.splitlines(True), dst.splitlines(True), f"a/{path}", f"b/{path}")


if __name__ == "__main__":
    sys.stdout.write("".join(delta(Path(sys.argv[1]))))
