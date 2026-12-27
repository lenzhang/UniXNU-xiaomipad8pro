# Swap: the compressor's backing store (unified memory WP7)

Status (2026-12-08): **S2 is implemented and host-tested; nothing of it has run on a tablet.** The lead runs the live-first
procedure of section 6 on pad2 (S1 by hand, then the VM volume by hand) before any image with this unit is installed.
Design: the maintainer's unified-memory design (§1.7, the WP7 row of §3) and the WP0 evidence note (the NativeUfs audit), both
of 2026-12-07/08, not in this repository.

## 1. Why the tablet has no swap (read in the staged XNU source, xnu-12377.121.6)

- The **kernel** makes its swap files itself, at `vm.swapfileprefix` (default `/System/Volumes/VM/swapfile`,
  `vm_compressor_backing_store_internal.h:62`), named `<prefix><n>`, opened `O_CREAT|O_TRUNC|O_NOFOLLOW_ANY` with mode 0600
  (`bsd/vm/vm_compressor_backing_file.c:47-58`: a real path, no symlink anywhere in it, on a mounted, writable volume).
- A dedicated thread creates a file when swap is needed and tries again every 15 s while it cannot
  (`vm_swapfile_should_create`, `vm_swapfile_creation_delay_ns`, `osfmk/vm/vm_compressor_backing_store.c:806-876`); a failure
  prints `low swap: failed to create swapfile`. So a volume mounted late in the boot is still used.
- At most **100 files of at most 1 GiB**, as on a Mac (`VM_MAX_SWAP_FILE_NUM` 100, `MAX_SWAP_FILE_SIZE` 1 GiB, minimum
  256 MiB; k27 0198, the port had 5). What bounds swap in practice is the compressor's pool, which counts the segments in
  memory and on the disk together: section 1a.
- `dynamic_pager` runs once at boot and exits 0 (host: `launchctl print system/com.apple.dynamic_pager`: `runs = 1`,
  `last exit code = 0`). Started without `-F` it only reads the prefix and makes sure its directory exists: it does not undo
  the fallback (§2, item 4).
- `/` is a read-only union (SystemOS over System). Until something is mounted at `/System/Volumes/VM`, the kernel's open fails
  and it retries: that is the whole of "the tablet has no swap".

## 1a. The kernel's side (k27 0197 to 0200)

- **Encrypted (0197).** The kernel has the VM options of `MASTER.arm64.MacOSX`. Each 64 KiB segment is encrypted in memory
  (AES-XTS from corecrypto) before `vm_swap_put()` gives it to the file, and decrypted after it is read back or when its
  write fails. The two 256-bit keys are random, made at the first swap-out of a boot and never stored, so what a swap file
  holds after a reset cannot be read. If the key or the cipher cannot be set up the kernel stops at an assertion before the
  write; it never writes a segment as it is. Before 0197 the segments went out in plaintext, and `vm.swapusage` said
  `(encrypted)` all the same: that word is a constant of `macx_swapinfo()`, no proof. Since the kernel truncates a file
  only when it reopens the same numbered name, the job's pass retires `swapfile0` to `swapfile4` left in plaintext by the
  old kernel, and crash-left files, once per boot while swap is unused (§2, item 5).
- **No jetsam, no freezer.** Both were options of the iOS kernel. Memory pressure is a Mac's: the compressor, then swap, then
  the pressure notifications and the "out of application memory" path. k27 0124's idle compressor needs swap inactive
  and so does nothing while swap is configured (`vm.compressor_mode` 4).
- **The pool (0198).** Half of the kernel VA the other claims leave, and never less than the memory managed: 258,665 segments
  of 64 KiB (15.8 GiB) on the 16 GB unit and 355,315 (21.7 GiB) on the 24 GB unit, in memory and on the disk together.
- **The free-page reserve (0199)** has the bytes of a Mac with 16 KiB pages: 2 MiB for the compressor, not 512 KiB.

Test: `python3 tooling/k27/test-piano-swap.py` runs the kernel's own swap-file, swap-out and swap-in code on the host with a
stand-in disk and cipher.

## 2. What ships (S2; there is no boot-argument switch)

Unit `piano-swap-vm` of `configs/userland.toml`: `/usr/local/libexec/piano-swap-vm` (a POSIX sh script) and
`/Library/LaunchDaemons/com.unixnu.piano-swap-vm.plist` (one run a boot: RunAtLoad, LaunchOnlyOnce).

1. **The installer adds the volume once.** `install.sh` runs `piano-swap-vm --install` after its file receipt (in `--boot` and
   `--live`). One attempt, no waiting: the APFS volume `VM`, **role V**, is added to the macOS pool (the Data volume's
   container: `diskutil info -plist /System/Volumes/Data` gives `APFSContainerReference`; space is shared, no partition is
   touched), not mounted, without a quota, as on a Mac (`diskutil apfs addVolume <container> APFS VM -role V -nomount`): the kernel's
   pool is the bound (section 1a). Its device and UUID are recorded in `/private/var/db/piano-swap-vm/volume`; a second run
   adds nothing. A volume added before 2026-12-27 keeps its quota, min(1.5 × `hw.memsize`, a tenth of the pool): the kernel
   meets it as a full disk. To lose it, delete the volume by hand (below); the next boot adds it again.
   With Data not mounted, diskutil not answering, or a volatile or degraded Data volume the step defers (exit 3, no failure):
   its job has the time an installer must not take.
2. **The job mounts it early, once a boot.** It waits (at most 120 s) for Data on the persistent store
   (`machdep.piano_data_io` `store_state` 2 or 3) and for diskutil, makes sure the volume is there (it adds it when the
   installer's step was deferred; it adopts a VM volume it has no record of, as after the by-hand test of section 6; it refuses
   a volume named VM that lacks the role), then mounts it at `/System/Volumes/VM` with Apple's options
   (`mount -t apfs -o noexec,noatime,nobrowse`; a Mac shows `(apfs, local, noexec, journaled, noatime, nobrowse)`), undoing a
   mount DiskArbitration made elsewhere (`/Volumes/VM`), and proves it writable with a probe file. `vm.swapfileprefix` stays
   the kernel default; when an earlier pass of the same boot had set the fallback and no swap file exists, it is set back.
3. **Nothing on a volatile Data volume.** The RAM disk of a test image must not carry swap (a swap file there would be RAM):
   with any other store state, with the sysctl absent, or with a store that refused a write (state 5), nothing is added,
   mounted or set.
4. **The fallback (S1).** With no usable volume (addVolume refused or failed, the mount refused, the volume not writable),
   the job sets `vm.swapfileprefix=/private/var/vm/swapfile` for this boot: once, and only while `vm.swapusage` reads
   `total = 0.00M`. The kernel default is back at the next boot. Swap on Data shares the owner's space and is pinned by Data
   snapshots: that is why the VM volume is the shipped form and this only the fallback.
5. **Stale swap files retired while swap is unused.** XNU opens `<prefix><n>` with `O_TRUNC` only when it opens that numbered
   name again: `swapfile0` to `swapfile4` written in plaintext before 0197 (after an upgrade), or `swapfile0` to
   `swapfile99` left by a crash, would otherwise stay readable (the old plaintext) or allocated (many GiB in the shared pool)
   indefinitely. Before it sets a prefix (and after it mounts the VM volume), the job's pass removes the exact names
   `swapfile0` to `swapfile99` that are regular files and not symlinks (nothing else matches: not `swapfile100`, `swapfileX`
   or a link) in both `/System/Volumes/VM` and `/private/var/vm`, only while `vm.swapusage` reads `total = 0.00M`. When swap
   is in use, or `vm.swapusage` is unreadable, nothing is removed (the next pass with swap unused does it).
6. **Read-only check and rollback.** `sudo sh /usr/local/libexec/piano-swap-vm --check` compares the record of this boot
   with the mount table and the prefix (0 as recorded; 1 a difference, or a run that set nothing; 3 nothing recorded for
   this boot yet, which `install.sh --check` reports as PENDING, not as a failure). `--rollback`, which `install.sh` runs
   when the unit leaves the manifest, undoes the fallback of this boot while no swap file exists and keeps the volume.

State: `/private/var/db/piano-swap-vm/` (`volume`: the record; `fallback.boot`: the boot the fallback was set in; `lock`).
Result: `/private/var/run/piano-swap-vm.status` (the boot session UUID, then one line), the same line on the console and in
the system log (`logger -t piano-swap-vm`). The lines:

```
piano-swap-vm: volume: /dev/disk3s6 (UUID; added) in the pool disk3; the job mounts it at /System/Volumes/VM
piano-swap-vm: vm-volume: /dev/disk3s6 (UUID; recorded) mounted at /System/Volumes/VM (now) after 0 s; vm.swapfileprefix the kernel default
piano-swap-vm: fallback: no VM volume (addVolume: Error: ...): vm.swapfileprefix=/private/var/vm/swapfile (on Data) after 2 s; the kernel default again at the next boot
piano-swap-vm: none volatile: Data is the RAM disk of this boot (store state 7): no swap volume, no fallback
piano-swap-vm: deferred: diskutil does not answer for /System/Volumes/Data; the job adds the VM volume
```

Removing the unit: the installer takes its files out and boots its job; the volume stays (empty, space-sharing). By hand,
only while it is unmounted and nothing of this boot uses swap: `sudo diskutil apfs deleteVolume /dev/<the record's device>`.

## 3. The store path (the WP0 audit: no NativeUfs change)

A swap file is a file of the pool: the kernel's swap write goes APFS → NativeRamBlock (the pool's disk) → the store window
on `linux_data` through NativeUfs, like any Data write (with `data-store-write-back=1`, through the device cache).

- **No allocation in the I/O path** (the WP0 audit): NativeUfs's DMA buffer, request page, region and bounce buffers are
  allocated at start and wired; swap never evicts wired pages. NativeRamBlock's stages are wired at open. A swap-out under
  pressure therefore asks the VM for nothing.
- **The quarantine, accounted for.** A store command that may still own its pages (a timeout, a fatal interrupt, a reset)
  leaves them wired and retained for the boot (`native_ufs_store_end`, `NativeUfs.cpp:2655`): for a write it is the stage
  (pre-wired, already in the wired budget, never lent again: `stages open` of `machdep.piano_data_io` drops); for a zero-copy
  read (`data-store-zero-copy=1`, reads) it is the client's own buffer. **Count these
  in the free-RAM budget:** bounded by the depth (at most 31 stages of 1 MiB with `data-store-large-io=1`; 8 × 128 KiB by
  default) plus the request's own pages for each quarantined zero-copy read (a read-ahead: up to a few MiB). They never enter swap.
- **What a quarantined transport costs with swap.** After a quarantine the store takes no further I/O this boot: pages that
  were already swapped out cannot be read back, as on any Mac whose swap device fails. The link recovery
  (`native-ufs-recover=2`) exists for the faults it covers; swap adds no failure of its own.
- Wear: swap files grow with the pressure, to the pool's bound (section 1a), and are deleted when it is over. The monitor app's `vm.swapusage`
  line (design, WP7) is not part of this change.

## 4. Open until the first run (each is a step of section 6)

| Question | Until then |
|---|---|
| Does `/System/Volumes/VM` exist on the read-only root? (Apple's layout has it; the kernel's default names it.) | If it is absent, every boot takes the fallback: S1 on Data, never S2. |
| What does DiskArbitration do with a role-V volume of this pool, whose boot volumes are role-less copies? (design §1.7: "mount it ourselves") | Mounted at `/System/Volumes/VM`: the job finds it there. At `/Volumes/VM`: the job undoes that mount and mounts its own. Not mounted: the job mounts it. All three are handled; only the first is known on a Mac. |
| Does `diskutil apfs addVolume` work on the pool's disk through DiskManagement on the tablet? (It did for the two role-less copies, T-20.) | Refused or failed: the fallback, and `--check` says `fallback` with the reason. |
| The memorystatus patches 0127/0129 were tuned for a system without swap (design §1.7); 0122 is gone. | A requalification pass with swap active (Q9, Q15), not a redesign. |
| Swap I/O through NativeRamBlock under real pressure, and sleep with pages swapped out. | Step 3 and step 8 of section 6. |

## 5. Host tests

```sh
python3 tooling/userland/test-swap-vm.py               # 87 checks: the step, the job, the fallback, stale-file reclamation,
                                                      # --check, --rollback, the job file and the manifest, the unit's layer through install.sh (sh, dash)
python3 tooling/userland/test-swap-vm.py --real-apfs   # + 5: a fresh hdiutil APFS image, the real diskutil and plutil
python3 tooling/userland/test-stage.py                 # 355: the manifest, install.sh, the real layer (the job loaded), the empty layer
```

The default run has stand-ins for `diskutil`, `sysctl`, `mount` and `umount` whose state is one JSON file; the real `plutil`
reads the stand-in's plists. The real-image run checks the command as the tablet will run it (`diskutil apfs addVolume
diskN APFS VM -role V -nomount` → `Created new APFS Volume diskNs2`, role `VM`, no quota)
and that the second run adds nothing; the image is detached again.

## 6. Live first, on pad2 (by hand, nothing installed; take `/tmp/piano-tablet.lock` first)

Over SSH or the USB root shell, as root. The installed system only (`data-persist=2`, the store resumed: state 2). Nothing
here writes a partition: the volume lives inside the macOS pool.

**0. Read the state** (design L2; keep the output):
```sh
sysctl vm.swap_enabled vm.swapfileprefix vm.swapusage
sysctl machdep.piano_data_io            # ends in store_state=2
ls -ld /System/Volumes/VM /private/var/vm
mount | grep -e /System/Volumes -e apfs
diskutil apfs list
launchctl print system/com.apple.dynamic_pager | grep -e 'state =' -e 'runs =' -e 'last exit'
```
Expected: prefix `/System/Volumes/VM/swapfile`, `total = 0.00M`, `/System/Volumes/VM` a directory of the root, no VM volume
in the pool. If `/System/Volumes/VM` does not exist, S2 is not possible on this root: do steps 1 to 4 only (the unit would
always take the fallback there).

**1. S1: the prefix on the Data volume** (the kernel path, the encryption and NativeUfs under swap I/O, no volume):
```sh
sysctl -w vm.swapfileprefix=/private/var/vm/swapfile && sysctl -n vm.swapfileprefix
```

**2. Pressure**, in a second shell; hold it two minutes, stop it with Control-C:
```sh
memory_pressure -l critical        # allocates until the kernel's critical notification, then waits
```
With swap available the compressor may absorb all of it: if step 3 shows `used = 0.00M` after a minute, use
`memory_pressure -p 2` instead (allocate until 2 % of memory is free), and expect the pressure notifications and idle
processes to exit: that is the pressure working, not a failure.

**3. Watch while it runs** (a third shell):
```sh
sysctl vm.swapusage; ls -l /private/var/vm
sysctl machdep.piano_data_io            # store_wr grows; the line never says "writes refused"
log show --last 3m --style compact --predicate 'eventMessage CONTAINS[c] "swap" OR eventMessage CONTAINS "I/O error"' | tail -20
vm_stat | grep -e Pageouts -e Swapouts -e Swapins
```
Pass: `swapfile0` appears (mode `-rw-------`, 256 MiB to 1 GiB), `vm.swapusage` `total` and `used` above 0, `store_wr` grows,
no `writes refused`, no I/O error, no `Failed to open swap file`. Stop the pressure with Control-C: the apps come back without
`call failed`. **Stop at once** on a panic, a reset, `writes refused` above 0 or a NativeUfs error line, and keep the log.

**4. Revert S1**: the prefix is not changed back while swap files are in use. Reboot, then look and clean:
```sh
ls -l /private/var/vm; rm -f /private/var/vm/swapfile*
```
(The unit's next pass retires regular `swapfile0..99` there, and in `/System/Volumes/VM`, while swap is unused: §2, item 5.)

**5. S2 by hand: the VM volume**, the unit's own commands:
```sh
C=$(diskutil info -plist /System/Volumes/Data | plutil -extract APFSContainerReference raw -o - -)      # the pool, e.g. disk3
diskutil apfs list "$C" | grep -e 'Volume' -e 'Name'                                                     # no VM volume yet
D=$(diskutil apfs addVolume "$C" APFS VM -role V -nomount | sed -n 's/^Created new APFS Volume \(disk[0-9]*s[0-9]*\).*/\1/p')
echo "$D"                                                                                                 # e.g. disk3s6; empty: read the error
diskutil apfs list -plist "$C" | plutil -p - | grep -B6 '"VM"'                                            # Roles => VM, CapacityQuota 0
mount -t apfs -o noexec,noatime,nobrowse "/dev/$D" /System/Volumes/VM
mount | grep /System/Volumes/VM; ( : > /System/Volumes/VM/.probe && rm /System/Volumes/VM/.probe ) && echo writable
```
(`$D` is the volume `addVolume` just made; if the variable is empty, its output named the error: the unit would take the
fallback for it.) Then pressure again as in steps 2 and 3, with `ls -l /System/Volumes/VM` for the files. Pass: the same, with
`sysctl -n vm.swapfileprefix` still `/System/Volumes/VM/swapfile` and the files on the VM volume, none under `/private/var/vm`.

**6. Reboot** and read what DiskArbitration did with the volume on its own: `mount | grep -e VM -e apfs; diskutil apfs list`.
Write down which of the three cases of section 4 it is.

**7. Then the unit itself**: deploy the layer. Its step finds the by-hand volume (`adopted (no record of it)`), its job
mounts it or finds it mounted:
```sh
cat /private/var/run/piano-swap-vm.status; cat /private/var/db/piano-swap-vm/volume
sh /usr/local/libexec/piano-swap-vm --check; echo "exit $?"        # 0
sh /private/var/piano/userland/install.sh --check | grep -e 'swap'   # no FAILED line
```
Pressure once more (steps 2 and 3): this boot's swap files are on the VM volume.

**8. Wake with pages swapped out** (Q12): with `vm.swapusage` `used` above 0, `pmset sleepnow`, wake with the power button,
then `sysctl vm.swapusage`, use the apps that were swapped out, `sysctl machdep.piano_data_io` (no refusal), no panic.

**Revert S2** (only while nothing of this boot uses swap; after a reboot with the unit's job booted out):
```sh
launchctl bootout system/com.unixnu.piano-swap-vm; umount /System/Volumes/VM; diskutil apfs deleteVolume "/dev/$D"
```

## 7. After an install: the swap check (Q12 of the design)

`vm.swapusage` under pressure: `used` above 0; `ls -l /System/Volumes/VM` (or `/private/var/vm` in the fallback) shows the
files; 0 I/O errors; `--check` exit 0; wake after swap. In a RAM test image the unit prints `none volatile` and that is the
pass: a RAM disk must not carry swap.

The session runner for this check is `tooling/native/swap-pressure-run.sh` with `piano-anonhog` (`make -C tooling/native/piano-anonhog`;
host proof `make -C tooling/native/piano-anonhog smoke`): on the pad, as root, `bash swap-pressure-run.sh --anonhog ./piano-anonhog`;
it ends in one `SWAPRUN VERDICT` line (PASS, FAIL, VOID-no-swap, INCONCLUSIVE) and keeps its record in `--out`.

## 8. Files

- `tooling/userland/piano-swap-vm`, its row in `tooling/userland/startup-jobs/tasks.h` (docs/startup-jobs.md), the unit `piano-swap-vm` of
  `configs/userland.toml`;
- `tooling/userland/install.sh` (the step after the file receipt, the check, the revert before the files go);
- `tooling/userland/test-swap-vm.py`, `tooling/userland/test-stage.py` (the unit among the loaded jobs).

DONE
