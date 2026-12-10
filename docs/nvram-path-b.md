# Persistent NVRAM Path B

The 2026-12-10 owner directive promotes persistent CHRP NVRAM for the installed, read-write Data boot. DarwinBoot restores reviewed variables before the kernel starts. NativeUfs registers a one-bank `IONVRAMController` after NativeRamBlock resumes the same Data store. Unprovisioned entries and RAM test entries continue with the configured volatile proxy. The existing `/options` routing fix must be present so the system finds `IODTNVRAM` through `IODeviceTree:/options`. [Battery health and the XNU contract](drivers/power-bh2-powerd-analysis.md#path-b-bounded-controller-plus-owned-storage-and-early-restore)

## Owned extent

Path B uses eight 4 KiB blocks in the existing tail reserve of the dedicated owner `linux_data` or `macos_data` partition on LUN 0. The first block is `partition_end_exclusive - 73728 - 8`. The last two reservations after it are the 256 MiB export region and the 32 MiB log. The entire NVRAM extent is above the Data overlay window and its header, bitmap and pages. A separate root partition or pool-only layout keeps any raw root-image extent disjoint. The active layout already uses a sufficient reserve. [Partition rules](persistent-boot.md#partition-safety) · [Data overlay geometry](data-store.md)

Both sides check GPT copy CRCs and geometry, the non-stock partition entry and its type, the disk and partition GUIDs, and the Data seed digest, generation, window LBA and page count from the bound Data header. DarwinBoot resolves the block device from the selected GPT ESP device path and matches that ESP against both GPT copies. NativeUfs checks the opened Data window, effective reserve and partition against the same binding. Its private aperture exposes only the eight blocks to the transaction worker. The ESP carries the binding in the ADT, so replacing the FAT image does not relocate or overwrite NVRAM.

Each 16 KiB slot has a 4 KiB format header, an 8 KiB CHRP bank and a 4 KiB trailer. The header and trailer bind a 64-bit sequence, Data identity and wear counter. CRC32C covers the bank and header. The loader and kernel also check CHRP partition bounds, header checksums, the full-bank Adler-32 and the mutable value encoding.

A transaction invalidates the inactive trailer with a checked wear reservation, writes and verifies the header and bank, then writes and verifies the commit trailer. All writes use FUA and each phase has a checked cache barrier and readback. The previous committed slot stays available throughout. The same reservation prefix is present in the final trailer, so a torn commit can retain its wear charge without becoming eligible for restore. Both sides select the highest valid committed sequence. A valid older slot can still supply the boot proxy when the other trailer's wear record is ambiguous. The writable controller requires a known budget. Two bad slots leave the configured proxy in place.

## Restore and runtime scope

`IODTNVRAM::initImageFormat()` imports `/chosen/nvram-proxy-data` once. The controller registration that follows only rechecks the CHRP bank header and generation. DarwinBoot therefore merges the validated snapshot into the existing proxy before handing the ADT to XNU. The loader writes only the configured common partition's reviewed variables and its Adler-32. Other configured partitions and variables keep their boot-entry values.

| Use | Mutable common keys |
|---|---|
| Audio, display and accessibility | `SystemAudioVolume`, `SystemAudioVolumeDB`, `Mute`, `backlight-level`, `backlight-nits`, `UANVRAM` |
| Language, location and time hints | `prev-lang:kbd`, `LocationServicesEnabled`, `time-zone`, `rtc-offset` |
| Battery history | `battery-health`, including normalization of `40A0DDD2-77F8-4392-B4A3-1E7304206516:battery-health` to the common key |
| Bluetooth controller metadata | `bluetoothActiveControllerInfo`, `bluetoothInternalControllerInfo` |
| Advisory UI hint | `piano-next-boot-target` with `macos`, `linux`, `android` or `windows`. Existing selector behavior still comes from the boot entry and its boot flag. |

The configured boot entry stays authoritative for boot arguments, SIP, nonces and Image4, SEP and AMFI policy. Unknown keys and GUIDs have no disk restore authority. XNU still enforces runtime mutation, entitlement and deletion policy. The checksums detect tears and corruption. A party with direct media access can edit or replay the permitted preference or history values. Restoring `UANVRAM` makes it available to macOS through its early proxy. The UEFI picker runs earlier.

NativeUfs projects the current common variables into stable key order and compares bytes. A CHRP header generation change alone causes no media write. CHRP gets Busy while new reviewed values wait for the worker. Changes outside the reviewed set get Unsupported even when the same call also queues reviewed values. The worker keeps the latest complete reviewed snapshot and records the committed sequence, status and wear diagnostics on the controller. Powerd's own success status is independent of the worker's durable completion.

There is a 15-minute settle after registration and at least 15 minutes between transaction attempts, limited to 64 per boot. Each transaction reserves four lifetime units against 100,000, covering NativeUfs's maximum four rings per command after link recovery. Up to 25,000 ordinary transactions can be admitted with this accounting. Each ordinary transaction writes 20 KiB before transport requeues and device write amplification. A reservation that never changes any durable bytes is indistinguishable from no operation after a cold reset. The running boot still charges the attempt and a torn ambiguous reservation closes write admission across boots.

A worker owns a NativeUfs slot across the transaction. Suspend drains that slot before cache sync and Hibern8. Shutdown closes admission and can leave only a recoverable inactive candidate. The worker runs outside CHRP's lock, and force-sync and shutdown use the same wear rules. Modes 0 and 1 prevent early reads and runtime aperture admission, including an applicable read-only ADT argument tail.

## Offline provisioning and maintenance

Build the host tool and use it on a verified regular LUN 0 image. Supply the Data partition number and the already bound overlay's starting LBA from the same image. The tool verifies both GPT copies and the live Data header within that image. Preparation requires all eight reserved blocks to be zero and emits the binding and the two initial valid slots. Host installation is idempotent on the initial image, refuses occupied extents and verifies the exact bytes after writing.

```sh
cc -std=c11 -O2 -I package/include tooling/persist/nvram-path-b-image.c -o out/nvram-path-b-image
out/nvram-path-b-image prepare LUN0.img DATA_PARTITION_NUMBER DATA_LBA out/nvram-binding.bin out/nvram-region.bin
out/nvram-path-b-image install LUN0.img DATA_PARTITION_NUMBER DATA_LBA out/nvram-binding.bin out/nvram-region.bin
python3 tooling/persist/test-nvram-path-b.py
```

Pass `--nvram-binding out/nvram-binding.bin` to the ESP builder for the selected installed entry. The 27.3 ESP builder carries a compatible binding across a rebuild. The pool builder applies it to its new default entry and preserves the rollback payload. The binding file and raw region belong with the unit's private backups. Back up a provisioned region with the same tool's `capture` command when archiving the Data window. Keep the current raw region across ESP updates and ESP rollback. Avoid restoring an older NVRAM archive over a newer usable region because that would roll back the recorded wear counter as well as preferences.

Flatten preserves the extent and the binding. The loader admits another same-size seed only after proving the same overlay is self-contained. A reset, replacement, relocation, reserve shrink that consumes the extent or partition change needs an explicit owner maintenance decision. A changed Data generation or geometry prevents reuse of the old binding. Capture both slots with the old store's backup before changing its binding or reusing any of its space. The host image tool leaves occupied regions intact.

## Fix-image gate

The host implementation and cold-boot simulation qualify the format, filtering, transaction and fallback. Physical activation requires the patched firmware, native collection with the `/options` fix and a verified backup and provisioning plan for this unit's exact eight blocks. A later authorized media test needs to confirm FUA and sync behavior across power loss and recover a saved battery-history marker before powerd can recreate it. Also verify accessibility, sleep and shutdown, and that mode 0 and mode 1 leave the existing region byte-identical. Keep the prior verified boot and ESP rollback pair.
