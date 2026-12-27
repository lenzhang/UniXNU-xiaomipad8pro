// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNULib Main.c owns the lifetime of the discovery result and the menu.
#include <PiDxe.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>
#include <Library/HobLib.h>
#include "../uefi_picker_disk_detect.h"
#include "../uefi_picker_record.h"
BOOLEAN PianoHasTrustCache(EFI_HANDLE Volume, CONST CHAR16 *Path)
{
    STATIC CONST CHAR16 Suffix[] = L".trustcache";
    UINTN Len = StrLen(Path);
    CHAR16 *Aux = AllocatePool(Len * sizeof(CHAR16) + sizeof(Suffix));
    if (!Aux) return FALSE;
    CopyMem(Aux, Path, Len * sizeof(CHAR16));
    CopyMem(Aux + Len, Suffix, sizeof(Suffix));
    BOOLEAN Ok = uefi_picker_has_file(Volume, Aux);
    FreePool(Aux);
    return Ok;
}

#include "PianoEntries.h"
#include "PianoGuardStore.h"
#include "LinuxFdtTransplant.h"

STATIC struct piano_menu mMenu;
STATIC struct boot_guard_io mGuardIo;
STATIC EFI_GUID mInventoryGuid = PIANO_INVENTORY_GUID;
extern EFI_GUID gSiliciumEntryArgHobGuid;

EFI_HANDLE PianoFindPartitionByName(CONST CHAR8 *Name)
{
    if (Name == NULL || Name[0] == '\0' || AsciiStrLen(Name) > 35) {
        return NULL;
    }
    EFI_HANDLE *Handles = NULL;
    UINTN Count = 0;
    if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiPartitionInfoProtocolGuid, NULL, &Count, &Handles))) {
        return NULL;
    }
    EFI_HANDLE Match = NULL;
    for (UINTN i = 0; i < Count; ++i) {
        EFI_PARTITION_INFO_PROTOCOL *Info = NULL;
        if (EFI_ERROR(gBS->HandleProtocol(Handles[i], &gEfiPartitionInfoProtocolGuid, (VOID **)&Info)) ||
            Info == NULL || Info->Revision < EFI_PARTITION_INFO_PROTOCOL_REVISION || Info->Type != PARTITION_TYPE_GPT) {
            continue;
        }
        UINTN k = 0;
        while (Name[k] != '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) &&
               Info->Info.Gpt.PartitionName[k] == (CHAR16)(UINT8)Name[k]) {
            ++k;
        }
        if (Name[k] == '\0' && k < ARRAY_SIZE(Info->Info.Gpt.PartitionName) && Info->Info.Gpt.PartitionName[k] == L'\0') {
            if (Match != NULL) {
                Match = NULL;
                break;
            }
            Match = Handles[i];
        }
    }
    FreePool(Handles);
    return Match;
}

EFI_STATUS PianoLoadEntryArgs(
    EFI_HANDLE Volume, CONST CHAR16 *ArgsFile, CONST CHAR16 *ExtraArgs, CHAR16 **OutOptions)
{
    VOID *Raw = NULL;
    UINTN Size = 0;
    EFI_STATUS Status = UniXNUReadFile(Volume, ArgsFile, &Raw, &Size);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    CHAR8 *Text = Raw;
    UINTN Start = 0;
    while (Start < Size && (Text[Start] == ' ' || Text[Start] == '\t' || Text[Start] == '\r' || Text[Start] == '\n')) {
        ++Start;
    }
    while (Size > Start && (Text[Size - 1] == ' ' || Text[Size - 1] == '\t' || Text[Size - 1] == '\r' ||
                            Text[Size - 1] == '\n' || Text[Size - 1] == '\0')) {
        --Size;
    }
    UINTN BaseLen = Size - Start;
    UINTN ExtraLen = (ExtraArgs != NULL) ? StrLen(ExtraArgs) : 0;
    CHAR16 *Combined = AllocateZeroPool((BaseLen + (BaseLen && ExtraLen ? 1 : 0) + ExtraLen + 1) * sizeof(CHAR16));
    if (Combined == NULL) {
        FreePool(Raw);
        return EFI_OUT_OF_RESOURCES;
    }
    UINTN Out = 0;
    for (UINTN i = 0; i < BaseLen; ++i) {
        UINT8 ch = (UINT8)Text[Start + i];
        Combined[Out++] = (ch >= 0x20U && ch < 0x7FU) ? (CHAR16)ch : L' ';
    }
    FreePool(Raw);
    if (ExtraLen > 0) {
        if (Out > 0) Combined[Out++] = L' ';
        CopyMem(Combined + Out, ExtraArgs, ExtraLen * sizeof(CHAR16));
        Out += ExtraLen;
    }
    Combined[Out] = L'\0';
    *OutOptions = Combined;
    return EFI_SUCCESS;
}

EFI_STATUS PianoLinuxTree(VOID *Tree)
{
    VOID *Hob = GetFirstGuidHob(&gSiliciumEntryArgHobGuid);
    if (Hob && GET_GUID_HOB_DATA_SIZE(Hob) >= sizeof(UINT64)) {
        VOID *Abl = (VOID *)(UINTN)*(CONST UINT64 *)GET_GUID_HOB_DATA(Hob);
        if (Abl && !lfdt_check_header(Abl) && linux_fdt_transplant(Abl, Tree))
            return EFI_VOLUME_CORRUPTED;
    }
    if (linux_fdt_set_installed_os(Tree, mMenu.inventory.installed)) return EFI_VOLUME_CORRUPTED;
    return linux_fdt_set_temporary(Tree, mMenu.inventory.temporary) ? EFI_VOLUME_CORRUPTED : EFI_SUCCESS;
}

BOOLEAN PianoInstalled(unsigned Id)
{
    return !mMenu.session.temporary && stage0_os_installed(mMenu.inventory.installed, Id);
}

BOOLEAN PianoTemporary(VOID)
{
    return mMenu.session.temporary;
}

BOOLEAN PianoLegacyGuard(VOID)
{
    // Existing Piano layouts predate macos_nvram. Never arm both guards.
    return !mMenu.session.temporary && !mMenu.session.io;
}

VOID PianoGuardSummary(CHAR16 *Line, UINTN Size)
{
    if (PianoTemporary()) {
        UnicodeSPrint(Line, Size, L"Temporary boot");
        return;
    }
    struct boot_guard_state st;
    boot_guard_load(mMenu.session.io, &st);
    UnicodeSPrint(Line, Size, L"macOS %u   Ubuntu %u   Previous stage %a",
        (UINT32)st.g.macos, (UINT32)st.g.linux_os, stage0_boot_stage_name(st.previous));
}

EFI_STATUS PianoClearAttempts(VOID)
{
    if (!mMenu.session.io) return EFI_UNSUPPORTED;
    if (boot_guard_clear(mMenu.session.io)) return EFI_DEVICE_ERROR;
    boot_guard_zero(&mMenu.session.guard);
    return EFI_SUCCESS;
}

UINTN PianoIdleSeconds(VOID)
{
    return mMenu.idle_seconds;
}

UINTN PianoIdleTarget(UNIXNU_CONFIG *Config)
{
    return PianoAuto(&mMenu, Config);
}

STATIC EFI_STATUS PianoTerminal(BOOLEAN ForceFastboot)
{
    if (ForceFastboot) return PianoBootGuardEnterAblFastboot();
    if (boot_terminal_action_for((enum boot_vbus_state)PianoVbusState()) == BOOT_TERMINAL_FASTBOOT)
        (VOID)PianoBootGuardEnterAblFastboot();
    // A returned fastboot request must not restart an exhausted default.
    PianoGhWdtDisarm();
    gRT->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
    PianoGhWdtArm();
    return EFI_DEVICE_ERROR;
}

STATIC EFI_STATUS PianoMenuBegin(UNIXNU_CONFIG *Config, UNIXNU_UI *Ui)
{
    BOOLEAN Ram = PianoRamSession() || (Config->Volume && IsRamPayloadVolume(Config->Volume));
    struct boot_guard_io *Io = !Ram && !EFI_ERROR(PianoGuardInit(&mGuardIo)) ? &mGuardIo : NULL;
    volatile UINT64 *Page = (volatile UINT64 *)(UINTN)UEFI_PICKER_RECORD_ADDRESS;
    // Preserve the existing v2 freshness test for a warm boot that bypassed
    // the selector. A stale extension must never arm a one-shot or Android.
    UINT8 Live = 0;
    if (!Ram && (PianoBootFlagRead(&Live) != EFI_SUCCESS ||
        uefi_picker_preferred_from_record((CONST VOID *)Page, UEFI_PICKER_RECORD_BYTES, Live,
                                          TRUE, PICKER_OPTIONS) == PICKER_OPTIONS)) {
        struct stage0_record stale;
        (VOID)stage0_handoff_consume(Page, &stale);
    }
    if (PianoDiscover(&mMenu, Config, Ram, Page, Io))
        UniXNULog("guard: failed to rotate the boot journal");
    if (boot_handoff_wants_fastboot(&mMenu.session.handoff)) {
        if (Io) (VOID)boot_guard_clear_launcher(Io);
        (VOID)PianoTerminal(TRUE);
    }
    if (!Config->EntryCount) return PianoTerminal(FALSE);
    CONST CHAR8 **Ids = AllocatePool(Config->EntryCount * sizeof(*Ids));
    if (!Ids) return EFI_OUT_OF_RESOURCES;
    PianoChoose(&mMenu, Config, Ids);
    FreePool(Ids);
    if (mMenu.notice && !Ui->Notice[0])
        UnicodeSPrint(Ui->Notice, sizeof(Ui->Notice), L"%a", mMenu.notice);
    return gBS->InstallConfigurationTable(&mInventoryGuid, &mMenu.inventory);
}

#include "PianoLaunch.inc"

UINTN PianoResumeSeconds(VOID)
{
    return mMenu.resume_seconds > 0 ? (UINTN)mMenu.resume_seconds : 0;
}
