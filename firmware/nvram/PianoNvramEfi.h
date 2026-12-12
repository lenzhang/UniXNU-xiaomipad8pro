// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_NVRAM_EFI_H
#define PIANO_NVRAM_EFI_H
#include <Library/DevicePathLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#define PN_FIRMWARE
#include "PianoNvramBoot.h"

STATIC EFI_BLOCK_IO_PROTOCOL *
PianoNvramDisk (EFI_HANDLE Volume, PnEsp *Esp)
{
  EFI_DEVICE_PATH_PROTOCOL *Path = DevicePathFromHandle (Volume);
  if (Path == NULL || !IsDevicePathValid (Path, 0)) { return NULL; }
  EFI_DEVICE_PATH_PROTOCOL *Node = Path;
  while (!IsDevicePathEnd (Node)) {
    if (DevicePathType (Node) == MEDIA_DEVICE_PATH && DevicePathSubType (Node) == MEDIA_HARDDRIVE_DP) { break; }
    Node = NextDevicePathNode (Node);
  }
  if (Node == Path || IsDevicePathEnd (Node) || DevicePathNodeLength (Node) != sizeof (HARDDRIVE_DEVICE_PATH) ||
      !IsDevicePathEnd (NextDevicePathNode (Node))) { return NULL; }
  HARDDRIVE_DEVICE_PATH Hd;
  CopyMem (&Hd, Node, sizeof (Hd));
  if (Hd.SignatureType != SIGNATURE_TYPE_GUID || Hd.MBRType != MBR_TYPE_EFI_PARTITION_TABLE_HEADER) { return NULL; }

  // Resolve exactly the parent of the selected GPT ESP, never another
  // filesystem with an equally named file or an arbitrary UFS LUN.
  EFI_DEVICE_PATH_PROTOCOL *ParentPath = DuplicateDevicePath (Path);
  if (ParentPath == NULL) { return NULL; }
  SetDevicePathEndNode ((UINT8 *)ParentPath + ((UINT8 *)Node - (UINT8 *)Path));
  EFI_DEVICE_PATH_PROTOCOL *Remaining = ParentPath;
  EFI_HANDLE Parent;
  EFI_STATUS Status = gBS->LocateDevicePath (&gEfiBlockIoProtocolGuid, &Remaining, &Parent);
  BOOLEAN Found = !EFI_ERROR (Status) && Parent != Volume && IsDevicePathEnd (Remaining);
  FreePool (ParentPath);
  if (!Found) { return NULL; }
  EFI_BLOCK_IO_PROTOCOL *Disk;
  Status = gBS->HandleProtocol (Parent, &gEfiBlockIoProtocolGuid, (VOID **)&Disk);
  if (EFI_ERROR (Status) || Disk->Media == NULL || !Disk->Media->MediaPresent || Disk->Media->LogicalPartition ||
      Disk->Media->RemovableMedia || Disk->Media->ReadOnly || Disk->Media->BlockSize != PN_BLOCK) { return NULL; }
  Esp->first = pn_get64 ((CONST UINT8 *)&Hd + OFFSET_OF (HARDDRIVE_DEVICE_PATH, PartitionStart));
  Esp->blocks = pn_get64 ((CONST UINT8 *)&Hd + OFFSET_OF (HARDDRIVE_DEVICE_PATH, PartitionSize));
  CopyMem (Esp->guid, Hd.Signature, sizeof (Esp->guid));
  return Disk;
}

STATIC int
PianoNvramRead (VOID *Context, pn64 Lba, unsigned Blocks, VOID *Out)
{
  EFI_BLOCK_IO_PROTOCOL *Disk = Context;
  if (!Blocks || Lba > Disk->Media->LastBlock || Blocks - 1 > Disk->Media->LastBlock - Lba) { return 0; }
  return !EFI_ERROR (Disk->ReadBlocks (Disk, Disk->Media->MediaId, Lba, (UINTN)Blocks * PN_BLOCK, Out));
}

STATIC VOID
PianoNvramRestore (EFI_HANDLE Volume, UINT8 *Chosen, UINTN Size, CHAR8 *CommandLine, UINTN LineSize)
{
  PnProperty Map = pn_property (Chosen, Size, PN_MAP_PROPERTY);
  if (Map.length != PN_HANDOFF) { return; }
  BOOLEAN NeedFlattened = (Map.bytes[PN_NEED_FLATTENED] & 1) != 0;
  ZeroMem (Map.bytes + PN_BIND, PN_HANDOFF - PN_BIND);
  // Match the BOOT_LINE_LENGTH prefix seen by k27 before the ADT tail.
  PnProperty Line = {(UINT8 *)CommandLine, LineSize > 1023 ? 1023 : (unsigned)LineSize};
  PnProperty Tail = pn_tail (Chosen, Size, Line);
  if (!pn_bind_valid (Map.bytes) || !pn_boot_writable (Line, Tail)) { return; }
  PnProperty Proxy = pn_property (Chosen, Size, "nvram-proxy-data");
  PnProperty BankSize = pn_property (Chosen, Size, "nvram-bank-size");
  PnProperty BankCount = pn_property (Chosen, Size, "nvram-bank-count");
  if (Proxy.length != PN_BANK || BankSize.length != 4 || pn_get32 (BankSize.bytes) != PN_BANK ||
      BankCount.length != 4 || pn_get32 (BankCount.bytes) != 1) { return; }

  PnEsp Esp;
  EFI_BLOCK_IO_PROTOCOL *Disk = PianoNvramDisk (Volume, &Esp);
  if (Disk == NULL) { return; }
  UINTN Align = Disk->Media->IoAlign;
  if (Align && (Align & (Align - 1))) { return; }
  UINTN Pages = EFI_SIZE_TO_PAGES (PN_SLOT + PN_REGION);
  UINT8 *Scratch = AllocateAlignedPages (Pages, Align < PN_BLOCK ? PN_BLOCK : Align);
  if (Scratch == NULL) { return; }

  PnExtent Extent;
  if (pn_find_extent (PianoNvramRead, Disk, Map.bytes, &Esp, Disk->Media->LastBlock, Scratch, &Extent) &&
      (!NeedFlattened || (pn_get32 (Scratch + 72) & 1)) &&
      pn_boot_extent (Line, Tail, Map.bytes, &Extent)) {
    UINT8 *Region = Scratch + PN_SLOT;
    for (unsigned Slot = 0; Slot < PN_SLOTS; ++Slot) {
      if (PianoNvramRead (Disk, Extent.nvram + Slot * 4, 4, Scratch)) {
        CopyMem (Region + Slot * PN_SLOT, Scratch, PN_SLOT);
      } else {
        ZeroMem (Region + Slot * PN_SLOT, PN_SLOT);
      }
    }
    PnRecovery Found = pn_recover (Region, Map.bytes);
    pn64 Excluded;
    pn32 MutableBytes;
    if (Found.active >= 0 && pn_merge (Proxy.bytes, Region + Found.active * PN_SLOT + PN_BLOCK,
                                     Found.sequence <= 2, Scratch, &Excluded, &MutableBytes)) {
      CopyMem (Proxy.bytes, Scratch, PN_BANK);
      pn_put64 (Map.bytes + 96, Found.sequence);
      pn_put64 (Map.bytes + 104, Excluded);
      pn_put32 (Map.bytes + 112, Found.digest);
      pn_put32 (Map.bytes + 116, MutableBytes);
    }
  }
  FreeAlignedPages (Scratch, Pages);
}
#endif
