# Notice fragment: partition sizes, stock restore and recoverable boot updates (N15)

Upstream repository: https://github.com/yzddmr6/onepluspad-2pro-macos, read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Copyright (c) 2026 yzddmr6. `tools/installer/layout.py` itself is adapted from https://github.com/yzddmr6/onepluspad-2pro-mainline
`0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf`, `tools/prepare-dualboot.py` (GPL-2.0-only). Each file below keeps its licence header and an
`Origin:` line. The revisions are those that changed the path for this feature; the last one holds the text that was read.

## `tools/installer/layout.py` (GPL-2.0-only)

- To: `tooling/persist/layout_plan.py`; the sizes policy and `macos_nvram` in `tooling/persist/layout_pad2.py`
- How: code, adapted: this tablet's table, names and default sizes; macOS between the ESP and Linux; `macos_nvram` last, in the free tail; raw GPT copies read and rendered on the computer
- Revisions:
  - `8e8feb4dc116912942403dc32bb3132acb1c774a` install: one host command installs macOS without an installed Linux
  - `d2839e0e64583c304a9b9b038bd4c2daecfb3400` install: land every interrupted step in fastboot and resume from there
  - `f99efaffaccfce9bc02844ed6562e41d2165c235` installer: support four BM3 layouts, trial-boot gate, and ESP-only update
  - `bbe13b8ceadf73105914a84f5a4abad12d032c90` installer: add 8 MiB macos_nvram partition
  - `488129407b0df4ad53a4ce6d47c4ea21591d1fda` installer: support 256 GB layout, custom partitions and boot_a upgrade
  - `3102c9e96e1015eab984278d1c96588cf775960c` image, installer: build and install one system disk in Apple's layout
  - `3517c69ac8fcb186751b82500b37bad020512c46` installer: read a tablet of the earlier layout and install over it
  - `54649c2ac0f71afd26aa3901cfb503dd0495802e` installer: install --keep-android-linux replaces only the macOS partitions
  - `b306dfad91e840481745c624cd6d57e2c854d3b2` installer: drop the earlier two-partition layout
  - `287b3318d7df6a496c9eca446c1bff7151edd5dc` installer: OPPO Pad 4 Pro and OnePlus Pad 3 as models of the board
  - `5cfc27fc7208fafcb7ebfcfa81b678738291a8c3` installer: accept existing custom Linux root partition sizes
  - `abf02ef627b2ca08a5ffedd1201d4dbeda991bbd` installer: accept --linux-gib below 68, for tablets laid out by older versions
  - `ec4a3471006ac34664e688f23706257677647ffc` installer: accept an installed layout whose partitions were resized
  - `3394a690427c9d740f5f212ffcdc88d104887760` installer: Android goes back to the stock table when macOS was in the saved one
  - `d7aff8f2edccd2b8fd72963f6c1c68cc58cc4231` installer: choose how much each system gets on the tablet
  - `60d54ad1589256fadbfffdb1f388250937088d41` installer: reserve 48 GiB for macos_root
  - `2796f17f083899c619e35ce083e097d54ce9a2b1` firmware: freeze BootShim FDT handoff, expose XNU_RAM, and add Ext4Dxe
  - `b24c691669b1c478cadd1490e9e0c62d295526c7` Merge 0.4.0: boot menu, Bluetooth pairing, native touch, HiDPI and USB peripherals
  - `370ce43fab40bf0174cedc32ec43b6059679d942` installer-build: the image check makes an ESP; the RAM installer drops mtools
  - `b14ad703f5a2105d81817601f5b419d788b95c3e` build: take the board from one module, or from --board-dir
  - `f151b78077cd55162a1d8532addc9f555a387f1c` boards: keep the firmware window, panel reset pin and disk sizes in board.toml
  - `24a568751efa34c197008de8026cca82c9ac41f6` installer: find the disk by its partition, not as /dev/sda

## `tools/boot-hook.py` (BSD-2-Clause-Patent)

- To: `tooling/persist/boot_hook.py`; step `boot-compose` of `tooling/persist/maint-session.py`
- How: code, adapted: the image around the Android kernel is this repository's (`tooling/switch/pack-selector.py`)
- Revisions:
  - `f99efaffaccfce9bc02844ed6562e41d2165c235` installer: support four BM3 layouts, trial-boot gate, and ESP-only update
  - `bb781a74f8602d712e31cb486fc8bfd5281d7d44` boot: move cross-reset mailbox and boot guard to PMIC SDAM2
  - `5223e427d76213d11729a796b5b473ca1fed174d` installer: the parked RAM installer carries the trial image's boot version
  - `f9c99b240c90e363ed2cece27c084a4a85c00749` boot: keep the boot guard counters in macos_nvram
  - `45add43b1d77e21c234e519525937ba9425ae84d` boot: list every SoC of the board in the tree the bootloader checks
  - `d2222920af8719ef61606ae632a2b80963b99fb5` boot: take the boot image header and its device tree from the board
  - `37de7dc0707bf099d98c438b760c7b71dca2f81f` boot: give an installation without Android the same memory
  - `cdb8e6247eadd6cd1fdeeded7b14ab3a9f132ea2` installer: write boot_a whenever this release changes it
  - `8ffbc3ad9475e1a110f3c0a78938f07b9a8594f5` boot: add Stage 0 mailbox selector, boot.img hook, and menu config
  - `b24c691669b1c478cadd1490e9e0c62d295526c7` Merge 0.4.0: boot menu, Bluetooth pairing, native touch, HiDPI and USB peripherals
  - `417aacceafbaa5fa72efb350584205afc12aa1e7` tools: replace internal BM3 wording with public boot-manager phrasing
  - `68c84d4bffaf5bf05b147a7c45486799f8817227` boot: record current and previous macOS boot stages in PMIC SDAM2
  - `f879a6fe72791b35555ccf683801fdf71536afd9` boot: a development RAM image carries its bundle and boot manager
  - `b14ad703f5a2105d81817601f5b419d788b95c3e` build: take the board from one module, or from --board-dir
  - `034b9333044f383b4ef32d8bb94dbdfd5dfae4e4` build: leave out what a board does not have

## `tools/installer/boot_slot.py` (BSD-2-Clause-Patent)

- To: `tooling/persist/slot_mark.py`, `tooling/persist/test_slot_mark.py`; step `slot-success-crc`
- How: code, adapted: the disk is an object the maintenance shell serves; `boot_b` is on another LUN on this tablet
- Revisions:
  - `65e9150eeab07c93a6c334876e0a27bf30f2fbfc` installer: mark boot_a as started successfully
  - `2ef83b3b91435cc3369a746a52d8136175ce9700` installer: open the disk of boot_a before its table is written

## `tools/installer/tablet.py` (BSD-2-Clause-Patent)

- To: steps `boot-a`, `identity-kept`, `nvram-part`, `restore-android` of `tooling/persist/maint-session.py`; stages `update`, `reinstall-macos`, `restore-android` of `tooling/persist/install-pad2.sh`
- How: behaviour followed, no text copied
- Revisions:
  - `743761bdac04076371a031f7dd556b916ded35cc` installer: install macOS only; the Linux partitions stay empty
  - `4e7a98b2be96152055de46bdacee2e65cd4068e0` installer: a full install erases the partitions it reserves for Ubuntu
  - `13dc5089b5224d2cdfd1ddb52fd09f0e6e7cec11` installer: a reinstall on the tablet keeps its debug channel setting
  - `f52740a399db77ba176a69619e2ba2557076eb1a` installer: format the tablet ESP with mkfs.fat
  - `aac844b5d5732d6065cea1c945383bd5d7b2f38e` installer: unreadable battery, and a computer working on the same tablet
  - `a0e7c9abd6881f1aeeaa9ef27247520f3309d655` installer: a resumed installation assembles again as its own step
  - `65e9150eeab07c93a6c334876e0a27bf30f2fbfc` installer: mark boot_a as started successfully
  - `a78bbb4b53f0ff3a2e7a809f0a96bc22c6a93df2` installer: a stopped reinstall of macOS carries on from any point
  - `13e244a42ce89c6bec7b0708a8424a5b1581f470` installer: a stopped installation goes on with the layout and region chosen now
  - `fbae050744f7661da9fce8d2730b2808e36bf3cd` installer: re-run assembly cleanly when resuming before ESP files finish
  - `4994846af73cd5e6f299393ef4ceab3e820ee9c6` installer: a new ESP gets back the backup the old one held
  - `3394a690427c9d740f5f212ffcdc88d104887760` installer: Android goes back to the stock table when macOS was in the saved one
  - `653c99b7165613951f7b8b410b1c658726a07e53` installer: carry on after a power cut while boot_a is written
  - `5af0779d216c2f5b9e7bdc624de7340a13752b45` installer: an update cut off with boot_a in hand goes on when run again
  - `9ff549a12939ac04e1ab5bd7f6a29539f9ecc542` installer: say when the last installation did not finish
  - `c945fe2230f71a9f1f06116d58a2af33787152af` installer: roll back boot_a on OSError as well as ValueError
  - `cdb8e6247eadd6cd1fdeeded7b14ab3a9f132ea2` installer: write boot_a whenever this release changes it
  - `d7aff8f2edccd2b8fd72963f6c1c68cc58cc4231` installer: choose how much each system gets on the tablet
  - `1bb5278f2e6984ce555c8bb31dca056147b01fbc` installer: install, reinstall, update and restore from the tablet itself
  - `67192047a92818fb9e92cf5e9b5c28411f61c68b` installer: an unpublished version fetches its assets from a given base
  - `75e5a49bff64bcb3347a5d20e9ecc4261d844157` installer: read erhai-net's status and pass the region as it takes them
  - `f9beee5b1aa957545cf755bd6e6ef5301bb0f355` installer: offer the tablet update only where the ESP holds the install scan
  - `347b0471bd0b8a490a1a788b04ca5b665fcbe2e5` installer: OpenSSL providers in the image; assembly modules load at the check
  - `cada3f4f9261b7021de89e4c36d1468c0ca4008f` installer: the download step shows while the assembly downloads
  - `370ce43fab40bf0174cedc32ec43b6059679d942` installer-build: the image check makes an ESP; the RAM installer drops mtools
  - `392d33695f5660ab60d2cd649268b35eae30265e` installer: let tablet users choose a macOS administrator
  - `693959b46934e3aa5a50d1bc13fae209bdc0b55b` installer: an account set while resuming is the account installed
  - `2a72a2294a98213665f2022c0a95c946eb1ce1df` installer: fetch installer.img before the assembly, and resume it (#578)
  - `b14ad703f5a2105d81817601f5b419d788b95c3e` build: take the board from one module, or from --board-dir
  - `ce052afba45b2ff1ff082cac90779c1208b5616b` installer: a version names its macOS, and the tablet refuses another one
  - `5df4833a86385c3a1e9a0346400386be31599088` installer: the scan on the ESP follows the system a computer installs
  - `10eff4ddb3f5e48a5337ecbe782427341ffc6fc1` installer: an update on the tablet changes macOS and keeps the data
  - `73d6cfa9cbcdaf5fdc07a5ee06fda7dbda638ea1` installer: create EFI/erhai-installer before fetching env on update
  - `90273fc3d346dea1167642719b0fdb3df0f2ec5c` image: macOS starts 30 seconds sooner
  - `e3919a5c3e7d012f5cb2321f6a3a731ef5f641ec` installer: allow on-tablet Wi-Fi self-update of installer environment
  - `e50eb889e57b2ece6c46cb3b446c2e228c6140e4` installer: switch environments in one rename, check releases in a thread

## `tools/installer/main.py` (GPL-2.0-only)

- To: steps `trial-arm`, `boot-trial`, `trial-check` of `tooling/persist/maint-session.py`; stage `update`
- How: behaviour followed, no text copied
- Revisions:
  - `8e8feb4dc116912942403dc32bb3132acb1c774a` install: one host command installs macOS without an installed Linux
  - `d2839e0e64583c304a9b9b038bd4c2daecfb3400` install: land every interrupted step in fastboot and resume from there
  - `5fbdfa6010a9f47d71b6015b433e11c5603467f5` installer: hash the bundle before the RAM session starts
  - `ecac3398199ce04f29a659a7f03b85ea585800e7` installer: check that boot_a is erased before the table changes
  - `92f4f3644ad62cabd6fd41cef6ad1deef6861308` installer: read boot_a back positively after the erase
  - `bcaa46ee75135ee502c4d694762060a334ba43a4` installer: park the sealed RAM installer in boot_a instead of erasing it
  - `faaa3232ad1c3fb140f7846575301e30a7d0f6f8` installer: span the whole data partition with the initial sparse image
  - `c152cdb2d7c6405583479f418004c1792d0a7dfc` coexistence: keep Ubuntu kernel upgrades from removing the macOS entry
  - `d332be7bd7a7928bd4ebaafd3c089a8640565a71` installer: finish both install paths and upgrade by the system volume's code
  - `ad2e583103387f0d28f2463c453e7dd0822603d1` installer: bind bundles to the tablet, pin the system volume's inputs, faster sessions
  - `ef43dec73201043bde2c6c4bdfe515b677976ec7` installer: keep each update's backup in its own directory
  - `6db8b799f749fda814c616f1d9c42471eb59c13e` installer: generate each tablet's identity and write it to the ESP
  - `ffac79ec4878b2543574df2bf0db66e7693e918e` installer: unmount the ESP without mountpoint, which the RAM installer lacks
  - `8f8bcf45a3eedb12fe0aee3cba637cb8440540a7` installer: point dual boot to the new composer after an update
  - `f99efaffaccfce9bc02844ed6562e41d2165c235` installer: support four BM3 layouts, trial-boot gate, and ESP-only update
  - `bb781a74f8602d712e31cb486fc8bfd5281d7d44` boot: move cross-reset mailbox and boot guard to PMIC SDAM2
  - `bbe13b8ceadf73105914a84f5a4abad12d032c90` installer: add 8 MiB macos_nvram partition
  - `0feb2c83a317b6e46d26c70edd964d95b2855f9d` installer: add --next-boot for the first boot after install
  - `054a3fd50bf0a25b901dfb147d638c9b95edb4ae` installer: validate the work identity before reusing it
  - `488129407b0df4ad53a4ce6d47c4ea21591d1fda` installer: support 256 GB layout, custom partitions and boot_a upgrade
  - `3102c9e96e1015eab984278d1c96588cf775960c` image, installer: build and install one system disk in Apple's layout
  - `3517c69ac8fcb186751b82500b37bad020512c46` installer: read a tablet of the earlier layout and install over it
  - `54649c2ac0f71afd26aa3901cfb503dd0495802e` installer: install --keep-android-linux replaces only the macOS partitions
  - `b306dfad91e840481745c624cd6d57e2c854d3b2` installer: drop the earlier two-partition layout
  - `b75cc1dc1fa4151f76989182a7cf54e47ab5b105` installer: stop rewriting the identity older installations left
  - `f7c47d4c74916f554ab46a3701a64392cb4dfc2c` installer: take only --execute to run an update
  - `114a05f0fdb85d7e46afa9a89c68aafd5bb7b1a0` installer: accept OPD2415 (project 24976) alongside OPD2413 (24926)
  - `d43162456d3812491a8edeb067794e54d45f3ab9` installer: check the installed system and boot layout before update preview
  - `4073dce2c01d91ba47b879eb4e18da5745b062a0` build: package boot components separately for in-place updates
  - `ad791c9b28c60609a4d58a9046bdbe057093ebc6` installer: an update hashes only the files it writes, of either bundle
  - `5223e427d76213d11729a796b5b473ca1fed174d` installer: the parked RAM installer carries the trial image's boot version
  - `36bdb8d7fa62a4d1220b5d8c1f2c0d818797d4b3` installer: back up stock Android images without hard links
  - `f9c99b240c90e363ed2cece27c084a4a85c00749` boot: keep the boot guard counters in macos_nvram
  - `287b3318d7df6a496c9eca446c1bff7151edd5dc` installer: OPPO Pad 4 Pro and OnePlus Pad 3 as models of the board
  - `9d30d5840b5e995073f692744c58e5d59a19f433` installer: replace the system on update and keep the Data volume
  - `6d93a3f4fd2db6e0be9f8c436dc9aa343a2f8472` installer: fall back when linux_rootfs has no Android switch archive
  - `aac844b5d5732d6065cea1c945383bd5d7b2f38e` installer: unreadable battery, and a computer working on the same tablet
  - `65e9150eeab07c93a6c334876e0a27bf30f2fbfc` installer: mark boot_a as started successfully
  - `b47d64334381dc6cf01f10ad671ca60ed2a841f0` installer: name the sector count a bundle must be built for
  - `3394a690427c9d740f5f212ffcdc88d104887760` installer: Android goes back to the stock table when macOS was in the saved one
  - `5af0779d216c2f5b9e7bdc624de7340a13752b45` installer: an update cut off with boot_a in hand goes on when run again
  - `4a1ab764b9c08a54a5acf5949e434b55fd6d8407` installer: what the ESP needs is staged before a new system is committed
  - `cdb8e6247eadd6cd1fdeeded7b14ab3a9f132ea2` installer: write boot_a whenever this release changes it
  - `929b7fdfe42deae3ccf787113c53d20c619f4f25` install: ship a udev rule for the installer serial port and check it first
  - `eda726f9c65b1677b48062ce1d141386fa2f81e8` image: ship the project's userland in a read-only image inside BOOT.BIN
  - `0dc84957f685416f3e6f1a27cd8b71b29c3f6c9b` installer: clear the Data store header where the driver keeps it
  - `10154088fa6f8e8057bb27ea64af5ae35f677967` docs: merge the user documentation into one install guide and one FAQ
  - `834dac7f26b7df506817039ee56314bbb0de790d` bundle: build no Linux kernel; ship the macOS entry file for dual boot
  - `67f9df5581ec94717b527701ec815e240e6809ff` Merge: dual boot composes its entry from the released Ubuntu kernel
  - `b24c691669b1c478cadd1490e9e0c62d295526c7` Merge 0.4.0: boot menu, Bluetooth pairing, native touch, HiDPI and USB peripherals
  - `417aacceafbaa5fa72efb350584205afc12aa1e7` tools: replace internal BM3 wording with public boot-manager phrasing
  - `15387dccbca948d22c3bfae27c4489c4a9cd58b5` installer: map the retained boot mailbox when clearing and reading it
  - `747d59d6a01542fa80371e0482455a824db1b3c6` boot/darwin: add v2 IDENTITY.BIN serial/MLB and NVRAM MLB/ROM injection
  - `1f3dfde56b6216c419d8b020540796276ae6d6f4` installer: pick the RAM installer port by the tablet serial
  - `87e61c9d25e7b34c2f3b3b641886a361b5428142` installer: pick the RAM installer serial port by tablet serial on macOS
  - `9f821c01db98db9949d51173904ee0b2fa0be1ab` image, installer: flash the system disk store's header last
  - `1005031379c1f384fd4d13e76e45047933ab3ddc` drivers, kernel, userland: rename Piano* to Sm8750*/Erhai*, drop ORIGIN.toml
  - `0b989dfd7bd9014c5ef3a0c5c1e4d164608b5339` boot: compute UEFI and ADT memory maps dynamically from live ABL FDT
  - `89751fa93240ae8feb0897985385eed7e13a0e94` boot: keep only the memory map computed at boot
  - `1bb5278f2e6984ce555c8bb31dca056147b01fbc` installer: install, reinstall, update and restore from the tablet itself
  - `b14ad703f5a2105d81817601f5b419d788b95c3e` build: take the board from one module, or from --board-dir
  - `2ea92241619fe15cf8cc3de6290d2bb258019a2f` installer: a board without the sensor driver has no sensor pack
  - `ce052afba45b2ff1ff082cac90779c1208b5616b` installer: a version names its macOS, and the tablet refuses another one
  - `5df4833a86385c3a1e9a0346400386be31599088` installer: the scan on the ESP follows the system a computer installs
  - `47c79691ea5aec00eea9b3cda12cc7fc61147e69` installer: read the tablet over the serial port in pieces

## `tooling/build/support/avbtool.py` (MIT)

- From: https://android.googlesource.com/platform/external/avb `c92ce4cb9a1b6d20a1bc11b7e5864af9f78615bb`, `avbtool.py`, unchanged; the
  same file the donor keeps since `758a52e89cdb02c668bb194f12a62d2fa57c3061` `tools: import the container recipe, kdk-headers.py, openstep_parser and avbtool`.
- Sidecar: `tooling/build/support/avbtool.py.license`
