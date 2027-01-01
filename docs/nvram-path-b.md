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
| Qualification | `piano-nvram-qual`, an inert marker of up to 64 printable non-space ASCII bytes. The dispatcher removes it after measuring persistence. |

NativeGopDisplay adds one word for Core Animation, `disable_ca_shared_event=1`, to the running system's NVRAM `boot-args` in each boot ([PianoDisplayEvents.h](../package/include/PianoDisplayEvents.h)). It is never saved and the kernel's boot line is not touched.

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

## Installed step3.6.x qualification kit

`tooling/persist/qualify-nvram-pathb.sh --check` runs the host fixtures. Add `--record ESP.json --firmware FD_OR_SIGNED_BOOT` to check the actual default ESP entry and firmware. Add `--lun-image LUN0.img --disk-guid GUID --evidence NEW_DIR` to check an offline 4 KiB-LBA capture and stage the bound copy. The baseline ESP, firmware, and capture are regular files. Store the evidence directory privately.

For an authorized installed unit, use its verified baseline ESP record and the matching, already installed boot firmware. The KC must contain the NativeUfs controller, both qualification receipts, the NativeRamBlock resume hook and the ArmDTPlatform `/options` routing fix. DarwinBoot must contain the Path B restore and the qualification key. The unit's regular disk boot must select the intended macOS entry after a normal restart. The dispatcher starts the unit in the existing Linux RAM maintenance environment with `/run/pp/tablet.sh` available. The local serving address must be the host address that maintenance uses to fetch files over its NCM link.

```sh
tooling/persist/qualify-nvram-pathb.sh --provision --unit "$UNIT" \
  --record "$INSTALLED_ESP_RECORD" --firmware "$INSTALLED_SIGNED_BOOT" \
  --disk-guid "$LUN0_GUID" --maint-host "$MAINT_NCM_ADDRESS" \
  --serve-host "$HOST_NCM_ADDRESS" --runner "$ROOT_SHELL_RUNNER" \
  --evidence "$NEW_PRIVATE_EVIDENCE_DIR"
```

Set `UNIT` to `pad2` or `pad1` and use that unit's own ESP, GPT GUID and endpoints. The dispatcher invokes the kit after the install chain releases its lock. The kit creates and holds the same `/tmp/<unit>.lock` directory throughout provisioning and qualification. The executable root shell runner receives the unit and one command argument, runs that command in the installed macOS, and returns its stdout, stderr and status. Use the dispatcher's unit-pinned transport and preserve connection-loss exit statuses. A unit with an active binding can use `--qualify --unit "$UNIT" --binding "$BINDING" --runner "$ROOT_SHELL_RUNNER" --evidence "$NEW_PRIVATE_EVIDENCE_DIR"` from its installed boot.

The maintenance phase compares both GPTs and checks the selected Data and ESP extents against every occupied entry. It validates the existing Data header, presence bit and APFS container size, and checks for a raw APFS container at the owner partition start. It initializes an empty eight-block aperture or preserves the committed pair it finds. It stages the binding into the default ESP entry's ADT and verifies every file in the staged image. The two release ESPs share that ADT with the diagnostic and fastboot entries. The loader applies its read-write gate to each entry. Only changed ESP sectors are written, against the exact live baseline, with readback through both the partition and LUN 0. The baseline image is the rollback source. Interrupted ESP updates reverse sectors whose bytes still match the staged image and verify the resulting baseline. An unexpected sector stops recovery with the lock and evidence retained.

The installed phase writes a timestamp and random nonce, requests an NVRAM sync, and waits for the exact marker in `PianoNvramQualification` with an advanced committed sequence. It then requests `shutdown -r now` and requires a changed `kern.bootsessionuuid`, the same 96-byte binding, and the exact value from `nvram piano-nvram-qual`. `PianoNvramBootQualification` records the value from the slot that matched DarwinBoot's sequence and digest at registration. When XNU retains the early proxy, the kit checks that value too. It deletes the key and waits for an advanced receipt with an empty marker. The default per-transaction wait is 32 minutes to cover the 15-minute admission interval and a coalesced write already in flight. The two boot UUIDs, receipts, media hashes and exact test value are logged to `evidence.jsonl`.

If a live attempt stops after a mutation, the lock's `in-progress` file points to its evidence. Reconcile the last operation before releasing the lock. Preserve an occupied or torn aperture. For an interrupted test, compare the existing key with the recorded nonce on the verified unit before deleting it and checking durable cleanup. Use the staged ESP record as the next baseline if readback establishes it already landed.

**Unformatted tail.** By default an aperture that is neither all zero nor a committed pair for this binding stops the run with `no committed slot for this binding` before any write. A `macos_data` partition carved from an earlier owner's partition can leave that owner's ciphertext in the eight reserved blocks: not zero, and not a Path B slot. `--init-unformatted-tail` is the explicit operator decision for that one case: it states that the tail is unformatted. Add it to `--provision` only. With any other mode the dispatcher refuses it at argument validation.

The flag is fail-closed:

- An all-zero aperture takes the empty path above. Once the eight blocks hold a Path B pair the flag's premise is gone: a repeat that still carries it is refused like any other header, so continue with `--provision` without the flag, or with `--qualify`.
- The live geometry checks run first, as for any provisioning: both GPTs, the Data header and any raw APFS container must leave the eight blocks outside them.
- The exact 32 KiB is saved as `nvram-before.bin` in the evidence directory. If either 16 KiB slot begins with the Path B format header `PNVRSLT1`, the run refuses, whatever the version, CRC, generation or binding behind that header say. A valid, foreign or damaged Path B slot is never replaced.
- Only when neither slot begins with that header does the kit zero the eight blocks in its temporary host copy, let the production codec build the initial pair for this binding, and hand the saved bytes to the maintenance write. The same shell invocation compares the live partition and the live LUN 0 tail with `nvram-before.bin` before its only raw write, then reads the new bytes back through both paths.
- `evidence.jsonl` records `initializing eight unformatted tail blocks` with the first LBA and the SHA-256 of the replaced bytes before the write. The replaced bytes survive only in `nvram-before.bin`, which stays with the unit's private evidence.

A slot that holds, or ever held, committed data begins with that header, so bytes without it hold no restorable Path B data. A region that stops the flag needs an owner decision: capture it with its own binding, or erase it outside the kit.

## Fix-image gate

The host implementation and cold-boot simulation qualify the format, filtering, transaction and fallback. Physical activation requires the patched firmware, native collection with the `/options` fix and a verified backup and provisioning plan for this unit's exact eight blocks. A later authorized media test needs to confirm FUA and sync behavior across power loss and recover a saved battery-history marker before powerd can recreate it. Also verify accessibility, sleep and shutdown, and that mode 0 and mode 1 leave the existing region byte-identical. Keep the prior verified boot and ESP rollback pair.
