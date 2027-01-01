// SPDX-License-Identifier: BSD-2-Clause-Patent
STATIC EFI_STATUS PianoStart(EFI_HANDLE ImageHandle, UNIXNU_CONFIG *Config,
                             UNIXNU_ENTRY *Entry, UINTN Index)
{
    struct piano_session *s = &mMenu.session;
    CONST CHAR8 *Id = PianoPrevious(Entry) ? "macos" : PianoPolicyId(Entry);
    BOOLEAN Mac = bh_str_eq(Id, "macos");
    BOOLEAN Prev = Mac && (PianoPrevious(Entry) || piano_use_previous(s));
    BOOLEAN Paused = boot_entry_should_pause(Id, &s->guard, s->has_prev);
    UNIXNU_ENTRY *Effective = Prev ? mMenu.previous : Entry;
    if (!Effective) return EFI_NOT_FOUND;
    // The table only needs to survive the DarwinBoot call and its possible
    // pre-exit fallback. Never leave a pointer to this module after return.
    EFI_STATUS Status = EFI_SUCCESS;
    if (Effective->Type == UniXNUEntryXnu)
        Status = gBS->InstallConfigurationTable(&mInventoryGuid, &mMenu.inventory);
    BOOLEAN Published = Effective->Type == UniXNUEntryXnu && !EFI_ERROR(Status);
    if (piano_session_launch(s, Id, Prev)) UniXNULog("guard: attempt write failed");
    PianoGhWdtPing();
    CHAR16 *Args = NULL;
    UNIXNU_ENTRY Copy = *Effective;
    if (Copy.Type == UniXNUEntryLinux && Copy.ArgsFile) {
        Status = PianoLoadEntryArgs(Copy.Volume, Copy.ArgsFile, Copy.Args, &Args);
        Copy.Args = Args;
    }
    if (!EFI_ERROR(Status)) Status = UniXNUBootEntry(ImageHandle, Config, &Copy);
    if (Args) FreePool(Args);
    // A pre-exit rejection permits immediate rollback. Re-run the complete
    // loader, including the previous entry's own DT, trust cache and initrd.
    if (Published && !PianoLegacyGuard() && Mac && !Prev && mMenu.previous && !mMenu.previous->Confirm && EFI_ERROR(Status)) {
        if (piano_session_launch(s, Id, TRUE)) UniXNULog("guard: previous attempt write failed");
        PianoGhWdtPing();
        Status = UniXNUBootEntry(ImageHandle, Config, mMenu.previous);
    }
    if (Published)
        (VOID)gBS->InstallConfigurationTable(&mInventoryGuid, NULL);
    if (Entry->Type == UniXNUEntryAction && Entry->Action == UniXNUActionExit) return Status;
    if (piano_session_returned(s, Id, (unsigned)Index, (unsigned)Config->DefaultIndex, Paused)
        == BOOT_FAIL_COLD_RESET) {
        PianoGhWdtDisarm();
        gRT->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
        PianoGhWdtArm();
    }
    Config->Entries[Index].PianoFailed = TRUE;
    mMenu.notice = Entry->Type == UniXNUEntryAction && Entry->Action == UniXNUActionFastboot ? "Fastboot request failed" : PIANO_NOT_STARTED;
    UINTN Next = PianoAuto(&mMenu, Config);
    mMenu.no_auto = Next == Config->EntryCount;
    if (!mMenu.no_auto) Config->DefaultIndex = Next;
    Config->Timeout = -1;
    return Status;
}
