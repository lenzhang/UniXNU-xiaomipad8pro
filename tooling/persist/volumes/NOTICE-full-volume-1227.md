### N14 · Shared APFS volumes and offline System replacement

Source repository `yzddmr6/onepluspad-2pro-macos`, pinned tree `8ba1bacd308cd8c9f370867ffa0f331450a854c4` for **every** import below.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
The original BSD terms are in `tooling/persist/volumes/LICENSE.onepluspad`. The revision column gives the last upstream change of the named path through that tree. The same source path and licence apply to companion `.license` files, retained alongside the copies.

| Upstream path | Revision | Licence | Piano destination | Adaptation |
|---|---|---|---|---|
| `LICENSE` | `d6ecf1defbb9bfba307c3325df04db50d251b84b` | BSD-2-Clause-Patent | `tooling/persist/volumes/LICENSE.onepluspad` | Original terms |
| `boards/erhai/board.toml` | `6a54c5e7bd811de79a84e3c77da35f79b83ba870` | BSD-2-Clause-Patent | `tooling/persist/volumes/build_volumes.py` | Logical Preboot and group UUIDs only |
| `image/macos_release.py` | `ce052afba45b2ff1ff082cac90779c1208b5616b` | BSD-2-Clause-Patent | `tooling/persist/volumes/macos_release.py` | Release identity supplied by the verified caller |
| `tests/image/test_macos_release.py` | `ce052afba45b2ff1ff082cac90779c1208b5616b` | BSD-2-Clause-Patent | `tooling/persist/volumes/tests/test_macos_release.py` | Identity regression using a synthetic pin |
| `image/system_disk.py` | `b541988e616aa3b8a72cb663dcdf00082fddd042` | BSD-2-Clause-Patent | `tooling/persist/volumes/system_disk.py` | Piano LBA binding, scoped mappings, short I/O and slot identity checks |
| `image/build_volumes.py` | `90273fc3d346dea1167642719b0fdb3df0f2ec5c` | BSD-2-Clause-Patent | `tooling/persist/volumes/build_volumes.py` | Final group, cryptex, Data and inventory on the Piano seed |
| `image/system-cryptex.sh` | `3102c9e96e1015eab984278d1c96588cf775960c` | BSD-2-Clause-Patent | `tooling/persist/volumes/system-cryptex.sh` | Preboot copies |
| `image/data-template.sh` | `3102c9e96e1015eab984278d1c96588cf775960c` | BSD-2-Clause-Patent | `tooling/persist/volumes/data-template.sh` | Desktop seed or setup overlay |
| `image/apfs_vm.py` | `eff9d0b89717b607ac945ba07cacfbc38d3bb1e8` | GPL-2.0-only | `tooling/persist/volumes/apfs_vm.py` | Private lock path and Linux jobs |
| `image/packed_ramdisk.py` | `eaf71d13e9a9424b8c13e146bfeb39a2d732d4be` | GPL-2.0-or-later | `tooling/persist/volumes/packed_ramdisk.py` | DBRDISK1 and extent reader |
| `image/packed_ramdisk.py` | `eaf71d13e9a9424b8c13e146bfeb39a2d732d4be` | GPL-2.0-or-later | `tooling/bootimg/darwinboot/packed_ramdisk.py` | Buffered descriptor offset fix only |
| `image/project-links.sh` | `041e13e343ff6f7f0d35d805c07a1eae7eb6d418` | BSD-2-Clause-Patent | `tooling/persist/volumes/follow-template.sh` | Per-build Data template section and Piano stamp |
| `pins/image-tools.lock.toml` | `90273fc3d346dea1167642719b0fdb3df0f2ec5c` | BSD-2-Clause-Patent | `tooling/persist/volumes/image-tools.lock.toml` | Local paths |
| `image/apfs-tools/ORIGIN.toml` | `2b7c160dc30b3672f45d383232ef2ae1113e9597` | BSD-2-Clause-Patent | `tooling/persist/volumes/apfs-tools/ORIGIN.toml` | Preserve paths, sidecars and origins |
| `image/apfs-tools/patches/apfsprogs/0001-apfsck-weird-compressed-metadata.patch` | `2b7c160dc30b3672f45d383232ef2ae1113e9597` | GPL-2.0-or-later | `tooling/persist/volumes/apfs-tools/patches/apfsprogs/0001-apfsck-weird-compressed-metadata.patch` | Preserve paths, sidecars and origins |
| `image/apfs-tools/scripts/apfs-add-volumes.py` | `90273fc3d346dea1167642719b0fdb3df0f2ec5c` | GPL-2.0-or-later | `tooling/persist/volumes/apfs-tools/scripts/apfs-add-volumes.py` | Preserve paths, sidecars and origins |
| `image/apfs-tools/scripts/data_store.py` | `2b7c160dc30b3672f45d383232ef2ae1113e9597` | GPL-2.0-or-later | `tooling/persist/volumes/apfs-tools/scripts/data_store.py` | Preserve paths, sidecars and origins |
| `image/apfs-tools/scripts/grow-data-store.py` | `2b7c160dc30b3672f45d383232ef2ae1113e9597` | GPL-2.0-or-later | `tooling/persist/volumes/apfs-tools/scripts/grow-data-store.py` | Preserve paths, sidecars and origins |
| `image/patches/apfsprogs-root-owner.patch` | `57251ca69ae894fa94869aa5df09fa1905360bf7` | GPL-2.0-only | `tooling/persist/volumes/patches/apfsprogs-root-owner.patch` | Preserve paths, sidecars and origins |
| `image/patches/apfsprogs-volume-limit.patch` | `90273fc3d346dea1167642719b0fdb3df0f2ec5c` | GPL-2.0-only | `tooling/persist/volumes/patches/apfsprogs-volume-limit.patch` | Preserve paths, sidecars and origins |
| `image/patches/linux-apfs-rw-archive-flags.patch` | `57251ca69ae894fa94869aa5df09fa1905360bf7` | GPL-2.0-only | `tooling/persist/volumes/patches/linux-apfs-rw-archive-flags.patch` | Preserve paths, sidecars and origins |
| `image/patches/linux-apfs-rw-user-data-block-counters.patch` | `57251ca69ae894fa94869aa5df09fa1905360bf7` | GPL-2.0-only | `tooling/persist/volumes/patches/linux-apfs-rw-user-data-block-counters.patch` | Preserve paths, sidecars and origins |
| `tools/build-support/volumes.py` | `b541988e616aa3b8a72cb663dcdf00082fddd042` | BSD-2-Clause-Patent | `tooling/persist/volumes/guest.py` | Use verified local guest packages and Piano build stamps |
| `tools/build-support/tablet.py` | `8cbc202725c5405303e51d6f6a4baa6a322665d9` | BSD-2-Clause-Patent | `tooling/persist/volumes/direct.py` | Workspace, scratch, in-place growth and assembly beside the live group |
| `tools/installer/main.py` | `cdb8e6247eadd6cd1fdeeded7b14ab3a9f132ea2` | GPL-2.0-only | `tooling/persist/volumes/installation.py` | Window I/O, ESP staging, readback and recovery |
| `tools/installer/tablet.py` | `d7aff8f2edccd2b8fd72963f6c1c68cc58cc4231` | BSD-2-Clause-Patent | `tooling/persist/full_volume.py` | Exclusive local partition and mounted ESP interface |
| `tests/image/test_system_swap.py` | `b541988e616aa3b8a72cb663dcdf00082fddd042` | BSD-2-Clause-Patent | `tooling/persist/volumes/tests/test_system_swap.py` | Package imports and pin location |
| `drivers/common/ramblock/PersistOverlay.h` | `53b9753f1cfb2e8e32b07d500eb0849184a320dc` | BSD-2-Clause-Patent | `package/NativeRamBlock/PersistOverlay.h` | System seed policy and existing LBA binding |
| `drivers/common/ramblock/NativeRamBlock.cpp` | `d8d0ec452de7340a68c874816431e26f5aea784d` | BSD-2-Clause-Patent | `package/NativeRamBlock/NativeRamBlock.cpp` | Resource wait, attach, discard and admission fence |
| `drivers/common/ramblock/DirectUnmap.h` | `c7c8bc3c40e627668345686c4714264a855904aa` | BSD-2-Clause-Patent | `package/NativeRamBlock/DirectUnmap.h` | Map whole pages |
| `drivers/common/ramblock/tests/data-unmap.cpp` | `19397db8663fcf988e9e94a579aa6c155366c2dd` | BSD-2-Clause-Patent | `package/NativeRamBlock/tests/data-unmap.cpp` | Relative includes |
| `drivers/common/ramblock/tests/persist_system.cpp` | `0be521a9acfd3e90456f8d474515682605856ede` | BSD-2-Clause-Patent | `package/NativeRamBlock/tests/persist_system.cpp` | Use Piano policy and header |
| `drivers/common/ramblock/tests/persist_writeback.cpp` | `d8d0ec452de7340a68c874816431e26f5aea784d` | BSD-2-Clause-Patent | `package/NativeRamBlock/tests/persist_writeback.cpp` | Command reset case through DirectBatch and FUA |
| `drivers/soc/ufs/NativeUfs.cpp` | `475653fff3f05d32dcf4785e2523919161131dea` | BSD-2-Clause-Patent | `package/NativeUfs/NativeUfs.cpp` | Root outcome, store opening and UNMAP |
| `drivers/soc/ufs/RootCommands.h` | `21140f70a4fe0f8a0c559c88b2d87a7b43c229b1` | BSD-2-Clause-Patent | `package/NativeUfs/RootCommands.h` | Short SCSI replies and guarded UNMAP |
| `drivers/soc/ufs/RootLayout.h` | `f9c99b240c90e363ed2cece27c084a4a85c00749` | BSD-2-Clause-Patent | `package/NativeUfs/RootLayout.h` | Dedicated macos alongside Piano partitions |
| `drivers/soc/ufs/RootUnmap.h` | `c7c8bc3c40e627668345686c4714264a855904aa` | BSD-2-Clause-Patent | `package/NativeRamBlock/RootUnmap.h` | Descriptor and provisioning checks |
| `drivers/common/ramblock/LICENSE` | `19f23120fc0c3237cd4418a692ac57f5c283caae` | BSD-2-Clause-Patent | `package/NativeRamBlock/LICENSE` | Existing identical licence with sidecar |
| `drivers/soc/ufs/LICENSE` | `19f23120fc0c3237cd4418a692ac57f5c283caae` | BSD-2-Clause | `package/NativeUfs/LICENSE` | Existing identical licence with sidecar |
| `kernel/patches/xnu-12377.121.6/local/bsd-mount-the-Preboot-volume-before-launchd-instead-of-a-Sys.patch` | `cf3b9c2f2faad4447b2fdb3a8cf56ef5333829c9` | APSL-2.0 | `patches/k27-full-volume/0001-preboot-mounts-before-launchd.patch` | Piano union compatibility, real volume IDs, cache and mount lifetime |

The APFS scripts and apfsck patch retain the distribution terms and ORIGIN.toml of
Droid-VM/macOS-DroidVM `524d27bf57ae92375aa39e3a81e11727c08973ff` (lateautumn233 and contributors,
GPL-2.0-or-later as distributed by yzddmr6/GunyahVM). Their original import under
`image/macOS-DroidVM/` moved to `image/apfs-tools/`. The helper pattern, root-owner patch,
lateautumn233 block-counter patch and packed disk reader retain the origins from
yzddMr6/GunyahVM `5ba760ec9fb0e2694f452699f6941527df7d1c04` and Droid-VM/UniXNU contributors.
The patch targets are linux-apfs/linux-apfs-rw `03187127cd2e62cf78321cdb942eb3a7b17981f9`
and linux-apfs/apfsprogs `1bd1c1c2140d13d1b6d2e03379316572bee70aa3`. No binaries are included.
The ESP transaction is adapted from tools/installer/main.py, copyright (c) 2026 yzddmr6, whose workflow originates in
yzddmr6/onepluspad-2pro-mainline `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf`, tools/install.py.
The driver origins include lenzhang/UniXNU-xiaomipad8pro `2438556c77c90c22c7b76e57eb8b40c44b35f1af`,
UniXNU contributors and blu-sharky. Piano retains their local licences and UPSTREAM records.

The following source history identifies the feature revisions behind the imported portions.
The table above identifies the final blobs. Unrelated changes in mixed revisions are excluded.

- `1f8a32bcf5011c23f2d5fe72b23071bb6058ba8b` storage: report the UFS and RAM disks as internal storage
- `0dc84957f685416f3e6f1a27cd8b71b29c3f6c9b` installer: clear the Data store header where the driver keeps it
- `1679b7f5315b0ce97988b18c8b622b3d24856ace` storage: report our disks as internal solid-state media
- `c7c8bc3c40e627668345686c4714264a855904aa` storage: unmap the Data store's freed pages on UFS
- `19397db8663fcf988e9e94a579aa6c155366c2dd` ufs: start the Data store window at the partition's first block
- `47bb61bf886c4047b21b314a09341cd0636bf227` image: import the offline APFS volume tools of macOS-DroidVM
- `3102c9e96e1015eab984278d1c96588cf775960c` image, installer: build and install one system disk in Apple's layout
- `129adaee4ab2b2c7fd739fcc680b0491a711a8b2` ramblock, ufs: open the system disk's store on the macos partition
- `cf3b9c2f2faad4447b2fdb3a8cf56ef5333829c9` kernel: mount the Preboot volume before launchd instead of a SystemOS union
- `de8574748743d8818a8d1a113fbe5fb27da7844b` image: end the data ranges only at the end of the data
- `9f821c01db98db9949d51173904ee0b2fa0be1ab` image, installer: flash the system disk store's header last
- `a77e1f5b668eae678b91b21f9f82f0f0ed9bc35a` ramblock: open the macos partition only with a system disk's seed
- `4fabf07da9260bcb7332a843cdc9620685cc8179` board, tests: keep the volume group UUID the same in its three places
- `54649c2ac0f71afd26aa3901cfb503dd0495802e` installer: install --keep-android-linux replaces only the macOS partitions
- `eaf71d13e9a9424b8c13e146bfeb39a2d732d4be` image: keep the reader's position while finding a disk's data ranges
- `876bca87fde2357627e08b26938fa9e494221ba7` ramblock, tests: reset the store after every command of writes and flushes
- `2b7c160dc30b3672f45d383232ef2ae1113e9597` image: name the imported APFS volume tools for what they do
- `6236eca438600b65dfdf76d7dc6f55fb8b66979d` storage: open the Data store when NativeUfs decides, not after a 60 s poll
- `4e11491d83aeea80d7557820139876d1d62c96c1` image: move volumes into an APFS container in a new checkpoint
- `09034653d912ae291ee5832837287618dc0f9ff7` image: key the system disk's layout values by their source text
- `333df290a8e29e56c4f503e0b6bed25ee25ce156` image: the Data volume follows a new system's template of it
- `9d30d5840b5e995073f692744c58e5d59a19f433` installer: replace the system on update and keep the Data volume
- `eff9d0b89717b607ac945ba07cacfbc38d3bb1e8` image: run the APFS jobs on the Linux the build runs on, too
- `81649a867c2ceb0fc37b72061a353a1faf48d6dd` image: assemble the system disk in place on a block device
- `d77c771d76c0db1fc5a3a1689e58cf49ddcc4514` image: refuse an installed volume only for a feature nobody knows
- `5df4833a86385c3a1e9a0346400386be31599088` installer: the scan on the ESP follows the system a computer installs
- `4a1ab764b9c08a54a5acf5949e434b55fd6d8407` installer: what the ESP needs is staged before a new system is committed
- `10eff4ddb3f5e48a5337ecbe782427341ffc6fc1` installer: an update on the tablet changes macOS and keeps the data
- `90273fc3d346dea1167642719b0fdb3df0f2ec5c` image: macOS starts 30 seconds sooner
- `3495f9054bf332f330ba3d6d3e53203a0f0c967d` image: write backup GPT when assembling full host disk
- `b541988e616aa3b8a72cb663dcdf00082fddd042` image: the partition table is written up to the end of the container
