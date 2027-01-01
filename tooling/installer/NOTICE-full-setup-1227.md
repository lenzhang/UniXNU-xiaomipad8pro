# Origin of the installer on the tablet (`tooling/installer`)

Most of these files come from [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, Copyright (c) 2026 yzddMr6 and contributors. Each file keeps its SPDX line and
names its source; the licence texts are in `LICENSES/`.

| File here | Source there | Licence | Adaptation |
| --- | --- | --- | --- |
| `init` | `boot/installer/init` | GPL-2.0-only | names; drivers as modules, the touch program, the bootloader's arguments from the menu's device tree |
| `device` | `boot/installer/device` | BSD-2-Clause-Patent | this tablet's compatible; the boot request is `tooling/switch/bootflag.sh`; what only a computer asked is left out |
| `installer-mark`, `reboot-bootloader.S`, `piano-setup` | `boot/installer/installer-mark`, `boot/installer/reboot-bootloader.S`, `tools/installer/erhai-setup` | BSD-2-Clause-Patent | names |
| `ui/{build,lv_conf.h,main.c,samples.jsonl,shots,test-protocol,ui.c,ui.h}` | `boot/installer/ui/` | BSD-2-Clause-Patent | names, this panel's 3200x2136, the volume Shared among the sizes, the default account |
| `ui/ui.lock.toml` | `pins/installer-ui.lock.toml` | BSD-2-Clause-Patent | none |
| `patches/linux-apfs-rw-linux-7.4.patch` | `boot/installer/patches/` | GPL-2.0-only | none |
| `setup_server.py` | `tools/installer/setup_server.py` | BSD-2-Clause-Patent | network and progress are `network.py` and `progress.py`; Shared among the parts |
| `tablet.py` | `tools/installer/tablet.py`, `tools/installer/main.py` | BSD-2-Clause-Patent AND GPL-2.0-only | one class; this board's partitions, ESP and first backup |
| `assembly.py` | `tools/build-support/tablet.py` | BSD-2-Clause-Patent | this repository's payload folder, volumes and programs; vendor images from the tablet's own Android |
| `layout.py` | `tools/installer/layout.py` | GPL-2.0-only | this tablet's table and names, Shared; `macos_nvram` last, in the free tail |
| `identity.py`, `boot_slot.py`, `sensors.py` | the same names in `tools/installer/` | BSD-2-Clause-Patent; `sensors.py` GPL-2.0-only | this repository's identity and sensor pack |
| `local.py` | `tools/installer/transport.py` (`LocalSerial`, `LocalFastboot`), `tools/installer/sparse.py` (`write`) | BSD-2-Clause-Patent | raw partition images |
| `account_recipe.py` | `tools/installer/tablet.py` (`REGIONS`, `recipe`), `tools/build-support/desktop.py` (`save_private`) | BSD-2-Clause-Patent | this repository's default account |
| `boot-hook.py` | `tools/boot-hook.py` | BSD-2-Clause-Patent | the image is `tooling/switch/pack-selector.py`'s |
| `menu_config.py` | `boot/menu/config.py` | BSD-2-Clause-Patent | this repository's entries and paths |
| `macos_release.py` | `image/macos_release.py` | BSD-2-Clause-Patent | this repository's pins |
| `build-environment`, `environment.lock.toml` | `tools/installer-build`, `pins/installer.lock.toml` | BSD-2-Clause-Patent | the Linux port's packages, this repository's sources |
| `build_inputs.py` | `tools/build` (`container_image`, `build_jobs`) | BSD-2-Clause-Patent | this repository's container |
| `../build/support/deb_extract.py` | `tools/build-support/deb_extract.py` | BSD-2-Clause-Patent | none |
| `tests/test_tablet.py`, `test_setup_server.py`, `tablet_files.py`, `test_boot_slot.py` | `tests/installer/test_tablet.py`, `test_boot_slot.py` | BSD-2-Clause-Patent | a real partition table in a file, a cut at every change of the storage |

## Other sources

| File here | Source | Licence | Adaptation |
| --- | --- | --- | --- |
| `init`, `layout.py`, `tablet.py` | [yzddmr6/onepluspad-2pro-mainline](https://github.com/yzddmr6/onepluspad-2pro-mainline) `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf`, `initramfs/{init,usb-acm}`, `tools/prepare-dualboot.py`, `tools/install.py`, as adapted by the repository above | GPL-2.0-only | as above |
| `extract-thp-config.py` | [yzddmr6/xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) `9eb9c44709af2bf0518d8037fae3e7ae3cf96f8c`, `tools/extract-thp-calibration.py` | MIT | none |
| `sensors.py` (platform names) | [MiCode/Xiaomi_Kernel_OpenSource](https://github.com/MiCode/Xiaomi_Kernel_OpenSource) `45fb9bd6ae5ba2942fc1d53e4b6b46ef76992f71`, `drivers/soc/qcom/socinfo.c` | GPL-2.0-only | tables and formats alone |
| `patches/linux-apfs-rw-linux-7.4.patch` | against [linux-apfs/linux-apfs-rw](https://github.com/linux-apfs/linux-apfs-rw) `03187127cd2e62cf78321cdb942eb3a7b17981f9` | GPL-2.0-only | none |
| `../build/support/avbtool.py` | [Android platform/external/avb](https://android.googlesource.com/platform/external/avb) `c92ce4cb9a1b6d20a1bc11b7e5864af9f78615bb` | MIT | none |

Fetched by pin at build time, not in this repository: LVGL 9.6.1 (MIT), cJSON (MIT) and Noto Sans CJK SC (OFL-1.1), whose licences
`ui/build` puts beside the program; the Linux port's packages and Ubuntu's, whose copyright files the environment carries. This
repository's own files, `board.py`, `device_tree.py`, `stock_firmware.py`, `userland_seed.py`, `release_files.py`, `touch.py`, `panel_numbers.py`, `speaker_tuning.py`,
`../build/support/data_object.py` and the tests not named above, are not from there.

## Revisions taken

The files were taken as they stand at `8ba1bacd`. These are the revisions of their history in this feature, and the files here whose source
each one changed.

| Commit | Subject | Here |
| --- | --- | --- |
| `8e8feb4dc116912942403dc32bb3132acb1c774a` | install: one host command installs macOS without an installed Linux | `device`, `init`, `reboot-bootloader.S`, `environment.lock.toml`, `build-environment`, `layout.py`, `tablet.py`, `local.py` |
| `d2839e0e64583c304a9b9b038bd4c2daecfb3400` | install: land every interrupted step in fastboot and resume from there | `layout.py`, `tablet.py` |
| `929b7fdfe42deae3ccf787113c53d20c619f4f25` | install: ship a udev rule for the installer serial port and check it first | `tablet.py`, `local.py` |
| `9d61e473b550f81fdfc6fcc169f3f324be37bcd6` | installer-build: keep the loader executable and refuse images that cannot run | `build-environment` |
| `60d54ad1589256fadbfffdb1f388250937088d41` | installer: reserve 48 GiB for macos_root | `layout.py` |
| `0087ab418f9a450bb8578350289bacf8295e68b0` | installer: keep ModemManager off the tablet's serial ports | `local.py` |
| `5fbdfa6010a9f47d71b6015b433e11c5603467f5` | installer: hash the bundle before the RAM session starts | `tablet.py` |
| `ecac3398199ce04f29a659a7f03b85ea585800e7` | installer: check that boot_a is erased before the table changes | `tablet.py` |
| `92f4f3644ad62cabd6fd41cef6ad1deef6861308` | installer: read boot_a back positively after the erase | `tablet.py` |
| `d6a6e6909c24ecdd15b9130decaa05af5677fdf8` | installer: print fastboot output before raising | `local.py` |
| `bcaa46ee75135ee502c4d694762060a334ba43a4` | installer: park the sealed RAM installer in boot_a instead of erasing it | `init`, `build-environment`, `tablet.py` |
| `faaa3232ad1c3fb140f7846575301e30a7d0f6f8` | installer: span the whole data partition with the initial sparse image | `tablet.py`, `local.py` |
| `d332be7bd7a7928bd4ebaafd3c089a8640565a71` | installer: finish both install paths and upgrade by the system volume's code | `device`, `environment.lock.toml`, `build-environment`, `tablet.py`, `sensors.py` |
| `ad2e583103387f0d28f2463c453e7dd0822603d1` | installer: bind bundles to the tablet, pin the system volume's inputs, faster sessions | `init`, `build-environment`, `tablet.py`, `local.py` |
| `0dc84957f685416f3e6f1a27cd8b71b29c3f6c9b` | installer: clear the Data store header where the driver keeps it | `tablet.py`, `local.py` |
| `ef43dec73201043bde2c6c4bdfe515b677976ec7` | installer: keep each update's backup in its own directory | `tablet.py` |
| `5630e11fbf21e563864ca36fd10aa07ce27b633b` | installer: strip the reboot helper so it does not carry the compiler's temporary file name | `build-environment` |
| `6db8b799f749fda814c616f1d9c42471eb59c13e` | installer: generate each tablet's identity and write it to the ESP | `identity.py`, `tablet.py` |
| `ffac79ec4878b2543574df2bf0db66e7693e918e` | installer: unmount the ESP without mountpoint, which the RAM installer lacks | `build-environment`, `tablet.py` |
| `8f8bcf45a3eedb12fe0aee3cba637cb8440540a7` | installer: point dual boot to the new composer after an update | `tablet.py` |
| `f99efaffaccfce9bc02844ed6562e41d2165c235` | installer: support four BM3 layouts, trial-boot gate, and ESP-only update | `device`, `boot-hook.py`, `build-environment`, `layout.py`, `tablet.py` |
| `15387dccbca948d22c3bfae27c4489c4a9cd58b5` | installer: map the retained boot mailbox when clearing and reading it | `device`, `build-environment`, `tablet.py` |
| `bbe13b8ceadf73105914a84f5a4abad12d032c90` | installer: add 8 MiB macos_nvram partition | `layout.py`, `tablet.py`, `local.py` |
| `0feb2c83a317b6e46d26c70edd964d95b2855f9d` | installer: add --next-boot for the first boot after install | `device`, `tablet.py` |
| `1f3dfde56b6216c419d8b020540796276ae6d6f4` | installer: pick the RAM installer port by the tablet serial | `tablet.py`, `local.py` |
| `3b2ebd95635166b5764def1ee7d75e04b2b55e47` | installer: accept stray bytes in serial replies | `local.py` |
| `87e61c9d25e7b34c2f3b3b641886a361b5428142` | installer: pick the RAM installer serial port by tablet serial on macOS | `tablet.py`, `local.py` |
| `054a3fd50bf0a25b901dfb147d638c9b95edb4ae` | installer: validate the work identity before reusing it | `tablet.py` |
| `488129407b0df4ad53a4ce6d47c4ea21591d1fda` | installer: support 256 GB layout, custom partitions and boot_a upgrade | `layout.py`, `tablet.py` |
| `3102c9e96e1015eab984278d1c96588cf775960c` | image, installer: build and install one system disk in Apple's layout | `layout.py`, `tablet.py`, `local.py` |
| `9f821c01db98db9949d51173904ee0b2fa0be1ab` | image, installer: flash the system disk store's header last | `tablet.py` |
| `3517c69ac8fcb186751b82500b37bad020512c46` | installer: read a tablet of the earlier layout and install over it | `layout.py`, `tablet.py` |
| `54649c2ac0f71afd26aa3901cfb503dd0495802e` | installer: install --keep-android-linux replaces only the macOS partitions | `layout.py`, `tablet.py` |
| `36625139c99e8f8cab24ae7a49b8e995e84778a5` | installer: open the RAM installer's serial port once udev is done with it | `local.py` |
| `b306dfad91e840481745c624cd6d57e2c854d3b2` | installer: drop the earlier two-partition layout | `layout.py`, `tablet.py` |
| `b75cc1dc1fa4151f76989182a7cf54e47ab5b105` | installer: stop rewriting the identity older installations left | `identity.py`, `tablet.py` |
| `f7c47d4c74916f554ab46a3701a64392cb4dfc2c` | installer: take only --execute to run an update | `tablet.py` |
| `114a05f0fdb85d7e46afa9a89c68aafd5bb7b1a0` | installer: accept OPD2415 (project 24976) alongside OPD2413 (24926) | `tablet.py` |
| `d43162456d3812491a8edeb067794e54d45f3ab9` | installer: check the installed system and boot layout before update preview | `tablet.py` |
| `4073dce2c01d91ba47b879eb4e18da5745b062a0` | build: package boot components separately for in-place updates | `tablet.py` |
| `ad791c9b28c60609a4d58a9046bdbe057093ebc6` | installer: an update hashes only the files it writes, of either bundle | `tablet.py` |
| `5223e427d76213d11729a796b5b473ca1fed174d` | installer: the parked RAM installer carries the trial image's boot version | `boot-hook.py`, `tablet.py` |
| `36bdb8d7fa62a4d1220b5d8c1f2c0d818797d4b3` | installer: back up stock Android images without hard links | `tablet.py` |
| `9d30d5840b5e995073f692744c58e5d59a19f433` | installer: replace the system on update and keep the Data volume | `tablet.py` |
| `2dd53c615d3c5d25c579c5448addbfb09742ecfb` | installer: touch front end for the on-tablet installer | `ui/build`, `ui/lv_conf.h`, `ui/main.c`, `ui/samples.jsonl`, `ui/shots`, `ui/test-protocol`, `ui/ui.c`, `ui/ui.h`, `ui/ui.lock.toml` |
| `05212f7001d121b90e319359451e04e7fb701fad` | installer: the interface build creates its output directory | `ui/build` |
| `38dce0d146a2335a6bae0786535bb8e3098bad37` | build: assemble and update on the tablet itself | `assembly.py` |
| `724aac6b2a4689f680946fec2af08eef52ee57f7` | installer: one image to install from the tablet | `init`, `installer-mark`, `patches/linux-apfs-rw-linux-7.4.patch`, `environment.lock.toml`, `build-environment` |
| `1bb5278f2e6984ce555c8bb31dca056147b01fbc` | installer: install, reinstall, update and restore from the tablet itself | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `piano-setup`, `tablet.py`, `setup_server.py`, `local.py` |
| `67192047a92818fb9e92cf5e9b5c28411f61c68b` | installer: an unpublished version fetches its assets from a given base | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `build-environment`, `tablet.py` |
| `75e5a49bff64bcb3347a5d20e9ecc4261d844157` | installer: read erhai-net's status and pass the region as it takes them | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `f9beee5b1aa957545cf755bd6e6ef5301bb0f355` | installer: offer the tablet update only where the ESP holds the install scan | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `9ba2f9caf3e28a4cbf971e60c7ab68278cc849c6` | installer-ui: the author's ID once, in a larger footer without a year | `ui/ui.c` |
| `50e3acebfe3b596b862869c3aace03cb08dccd1f` | installer-build: key and carry the same git-tracked sources | `build-environment` |
| `d0d9e8133e8f60d4348ccb3df0d6dc06d6f01444` | installer-build: /usr/bin/env in the image; script interpreters checked | `build-environment` |
| `8165a3a3774ce60b2eb2e1777c48097dfff2dde9` | installer: a fault in any interface action ends on the error screen | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py` |
| `20c1f383f34b198bf1f98527e4e4d73c4f4f7243` | installer: set raw framing on every reopen of the RAM installer's ttyGS0 | `init` |
| `347b0471bd0b8a490a1a788b04ca5b665fcbe2e5` | installer: OpenSSL providers in the image; assembly modules load at the check | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `build-environment`, `tablet.py` |
| `cada3f4f9261b7021de89e4c36d1468c0ca4008f` | installer: the download step shows while the assembly downloads | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `e6ee3fe013cd589de1d0426833959a354fda70a4` | installer-ui: a Wi-Fi error shows only with the network it came from | `ui/ui.c` |
| `c89fdbd75f8995d08df91e6697d142895dd4545b` | erhai-net: the radio keeps the firmware's regulatory domain | `setup_server.py` |
| `724158588aa732e94cee789df65a57336d17ba16` | tablet: a failed installation keeps its downloads for the next attempt | `assembly.py` |
| `a64007f666df0e7d1e03ec525d5520792bbf2a3f` | installer-build: run the image's arm64 user space under qemu-user | `environment.lock.toml`, `build-environment` |
| `9dba154c709a5b457bc83b9d90f1ff06bd835c67` | tablet: a finished install drops its scratch marker; a failed pin restarts | `assembly.py` |
| `0f22d68e039cd6d8cf6e794544c9f604114246f0` | tablet: the assembly reports its stages after its downloads | `assembly.py` |
| `54631d7c22f910b38c0900de89d6c895a003783c` | installer: no device-mapper | `init`, `environment.lock.toml`, `build-environment` |
| `18827a5f4ba8987babaf6e19f3201d0f20f6346c` | installer-build: modules with the released kernel's toolchain | `environment.lock.toml`, `build-environment` |
| `9c2426358ff8fba6238a7ca2640b24ef2fb4f53d` | installer: the active slot from the GPT, the unlock from the running environment | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `local.py` |
| `743761bdac04076371a031f7dd556b916ded35cc` | installer: install macOS only; the Linux partitions stay empty | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `environment.lock.toml`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `build-environment`, `setup_server.py`, `tablet.py` |
| `4e7a98b2be96152055de46bdacee2e65cd4068e0` | installer: a full install erases the partitions it reserves for Ubuntu | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `8bfbf2a9629a1ce6c442141fe99b7af94a198f57` | installer-build: programs at their Ubuntu paths, on PATH through /bin | `build-environment` |
| `e54297342be047537b185389c5df8c1cf49c96be` | installer-build: the image's commit is not part of its key | `build-environment` |
| `fd9dc1c78b5df6459632873cf357c617e7a77a74` | installer: show the download rate of the last 10 seconds | `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `setup_server.py` |
| `358e6bc2e924bfd10bca3a23e64333b048b2ef17` | installer: an HTTP proxy typed on the Wi-Fi screen carries every download | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py` |
| `5750583e4c18f0256f3e675f401d8d4f50fd6b76` | boot/menu: turn the USB debug channel on per device in the macOS entry | `menu_config.py`, `tests/test_board_files.py` |
| `13dc5089b5224d2cdfd1ddb52fd09f0e6e7cec11` | installer: a reinstall on the tablet keeps its debug channel setting | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `6d67a128b68ca55221e4eca4207d9b06955326cf` | installer: bind the USB gadget once the Type-C host is registered | `init` |
| `f52740a399db77ba176a69619e2ba2557076eb1a` | installer: format the tablet ESP with mkfs.fat | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `6d93a3f4fd2db6e0be9f8c436dc9aa343a2f8472` | installer: fall back when linux_rootfs has no Android switch archive | `device`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `5cfc27fc7208fafcb7ebfcfa81b678738291a8c3` | installer: accept existing custom Linux root partition sizes | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `layout.py` |
| `370ce43fab40bf0174cedc32ec43b6059679d942` | installer-build: the image check makes an ESP; the RAM installer drops mtools | `environment.lock.toml`, `build-environment`, `layout.py`, `tablet.py` |
| `abf02ef627b2ca08a5ffedd1201d4dbeda991bbd` | installer: accept --linux-gib below 68, for tablets laid out by older versions | `layout.py` |
| `aac844b5d5732d6065cea1c945383bd5d7b2f38e` | installer: unreadable battery, and a computer working on the same tablet | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py`, `setup_server.py` |
| `282e91deea022337a7bb760a5c55632900edda69` | installer: retry Apple's decryption key, and say what is missing | `assembly.py` |
| `a0e7c9abd6881f1aeeaa9ef27247520f3309d655` | installer: a resumed installation assembles again as its own step | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `ec4a3471006ac34664e688f23706257677647ffc` | installer: accept an installed layout whose partitions were resized | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `layout.py` |
| `65e9150eeab07c93a6c334876e0a27bf30f2fbfc` | installer: mark boot_a as started successfully | `init`, `ui/samples.jsonl`, `ui/ui.c`, `tests/test_boot_slot.py`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `boot_slot.py`, `tablet.py`, `setup_server.py` |
| `a78bbb4b53f0ff3a2e7a809f0a96bc22c6a93df2` | installer: a stopped reinstall of macOS carries on from any point | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `13e244a42ce89c6bec7b0708a8424a5b1581f470` | installer: a stopped installation goes on with the layout and region chosen now | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `fbae050744f7661da9fce8d2730b2808e36bf3cd` | installer: re-run assembly cleanly when resuming before ESP files finish | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `45add43b1d77e21c234e519525937ba9425ae84d` | boot: list every SoC of the board in the tree the bootloader checks | `boot-hook.py`, `build-environment` |
| `392d33695f5660ab60d2cd649268b35eae30265e` | installer: let tablet users choose a macOS administrator | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `setup_server.py`, `tablet.py` |
| `693959b46934e3aa5a50d1bc13fae209bdc0b55b` | installer: an account set while resuming is the account installed | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `setup_server.py`, `tablet.py` |
| `b47d64334381dc6cf01f10ad671ca60ed2a841f0` | installer: name the sector count a bundle must be built for | `tablet.py` |
| `4994846af73cd5e6f299393ef4ceab3e820ee9c6` | installer: a new ESP gets back the backup the old one held | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `3394a690427c9d740f5f212ffcdc88d104887760` | installer: Android goes back to the stock table when macOS was in the saved one | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `layout.py`, `tablet.py` |
| `653c99b7165613951f7b8b410b1c658726a07e53` | installer: carry on after a power cut while boot_a is written | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `2a72a2294a98213665f2022c0a95c946eb1ce1df` | installer: fetch installer.img before the assembly, and resume it (#578) | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `build-environment`, `tablet.py` |
| `624299c631e3b19c22bb7bf1ebf1aed77982fbb7` | installer: restoring Android says so on its screens | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py` |
| `2ea92241619fe15cf8cc3de6290d2bb258019a2f` | installer: a board without the sensor driver has no sensor pack | `tablet.py` |
| `2ef83b3b91435cc3369a746a52d8136175ce9700` | installer: open the disk of boot_a before its table is written | `tests/test_boot_slot.py`, `boot_slot.py` |
| `5af0779d216c2f5b9e7bdc624de7340a13752b45` | installer: an update cut off with boot_a in hand goes on when run again | `tablet.py` |
| `a3aaf0b5919fc5c71d57953d3a04732894a30188` | build: the installer takes boot_a's size from the board | `build-environment` |
| `ce052afba45b2ff1ff082cac90779c1208b5616b` | installer: a version names its macOS, and the tablet refuses another one | `macos_release.py`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `build-environment`, `tablet.py`, `setup_server.py` |
| `5df4833a86385c3a1e9a0346400386be31599088` | installer: the scan on the ESP follows the system a computer installs | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `tablet.py` |
| `47c79691ea5aec00eea9b3cda12cc7fc61147e69` | installer: read the tablet over the serial port in pieces | `tablet.py`, `local.py` |
| `24a568751efa34c197008de8026cca82c9ac41f6` | installer: find the disk by its partition, not as /dev/sda | `init`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `build-environment`, `layout.py` |
| `4a1ab764b9c08a54a5acf5949e434b55fd6d8407` | installer: what the ESP needs is staged before a new system is committed | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `10eff4ddb3f5e48a5337ecbe782427341ffc6fc1` | installer: an update on the tablet changes macOS and keeps the data | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `setup_server.py`, `tablet.py` |
| `827676b3d06555418bc06c50286b9da31532fecc` | installer: the shown duration counts the assembly's real time | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py` |
| `9ff549a12939ac04e1ab5bd7f6a29539f9ecc542` | installer: say when the last installation did not finish | `ui/samples.jsonl`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py`, `local.py` |
| `37de7dc0707bf099d98c438b760c7b71dca2f81f` | boot: give an installation without Android the same memory | `boot-hook.py` |
| `73d6cfa9cbcdaf5fdc07a5ee06fda7dbda638ea1` | installer: create EFI/erhai-installer before fetching env on update | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
| `e3919a5c3e7d012f5cb2321f6a3a731ef5f641ec` | installer: allow on-tablet Wi-Fi self-update of installer environment | `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `assembly.py`, `setup_server.py`, `tablet.py` |
| `e50eb889e57b2ece6c46cb3b446c2e228c6140e4` | installer: switch environments in one rename, check releases in a thread | `device`, `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `menu_config.py`, `tests/test_board_files.py`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `setup_server.py`, `tablet.py` |
| `a0e8420cfc715f0d0b6f43e7f4b22e3a449b9034` | installer: a release's files come over eight connections | `assembly.py` |
| `65739f14ca0638ff6f057bafe6eb867806f1d7e6` | installer: allow non-range downloads without Content-Length | `assembly.py` |
| `8f714e7a78d3e3139ec11073d5e9b1288d260133` | menu: recognize indented table headers in set_installer | `menu_config.py`, `tests/test_board_files.py` |
| `c945fe2230f71a9f1f06116d58a2af33787152af` | installer: roll back boot_a on OSError as well as ValueError | `tablet.py` |
| `cdb8e6247eadd6cd1fdeeded7b14ab3a9f132ea2` | installer: write boot_a whenever this release changes it | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `boot-hook.py`, `tablet.py` |
| `eb9659ba89c3d1021c868fda248ccd9644bd151c` | installer: a way out of the first screen | `ui/ui.c` |
| `d7aff8f2edccd2b8fd72963f6c1c68cc58cc4231` | installer: choose how much each system gets on the tablet | `ui/main.c`, `ui/samples.jsonl`, `ui/test-protocol`, `ui/ui.c`, `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `layout.py`, `setup_server.py`, `tablet.py` |
| `8cbc202725c5405303e51d6f6a4baa6a322665d9` | installer: assemble in what the downloads leave of a small partition | `assembly.py` |
| `c152cdb2d7c6405583479f418004c1792d0a7dfc` | coexistence: keep Ubuntu kernel upgrades from removing the macOS entry | `tablet.py` |
| `eda726f9c65b1677b48062ce1d141386fa2f81e8` | image: ship the project's userland in a read-only image inside BOOT.BIN | `tablet.py` |
| `10154088fa6f8e8057bb27ea64af5ae35f677967` | docs: merge the user documentation into one install guide and one FAQ | `tablet.py` |
| `758a52e89cdb02c668bb194f12a62d2fa57c3061` | tools: import the container recipe, kdk-headers.py, openstep_parser and avbtool | `build-environment` |
| `834dac7f26b7df506817039ee56314bbb0de790d` | bundle: build no Linux kernel; ship the macOS entry file for dual boot | `environment.lock.toml`, `build-environment`, `tablet.py` |
| `67f9df5581ec94717b527701ec815e240e6809ff` | Merge: dual boot composes its entry from the released Ubuntu kernel | `environment.lock.toml`, `build-environment`, `tablet.py` |
| `c48b728dfd95eae650ec0cc3c85c9a8c817c42fd` | installer: mount pstore | `init` |
| `c91fa2f2dbd4e4cc2fac1cd3d609fe7593f2ea01` | build: verify pinned checkouts, toolchains and staged inputs before reuse | `build-environment` |
| `9f915d1cc8dcfacad73c8232a26d07086ed7ffbd` | build: add shared content-addressed product cache and scoped build keys | `local.py` |
| `19397db8663fcf988e9e94a579aa6c155366c2dd` | ufs: start the Data store window at the partition's first block | `local.py` |
| `8ffbc3ad9475e1a110f3c0a78938f07b9a8594f5` | boot: add Stage 0 mailbox selector, boot.img hook, and menu config | `menu_config.py`, `tests/test_board_files.py`, `boot-hook.py` |
| `c7b82ff2516f494162f003162b2e5ec1a64a022b` | firmware: move boot manager to ESP and keep only drivers in board FD | `identity.py` |
| `2796f17f083899c619e35ce083e097d54ce9a2b1` | firmware: freeze BootShim FDT handoff, expose XNU_RAM, and add Ext4Dxe | `layout.py` |
| `54c2bee4363e634c5ac051e9592f11af1fa653d1` | boot: transplant ABL FDT nodes, pet watchdog, and stage ESP files | `menu_config.py`, `tests/test_board_files.py` |
| `b24c691669b1c478cadd1490e9e0c62d295526c7` | Merge 0.4.0: boot menu, Bluetooth pairing, native touch, HiDPI and USB peripherals | `device`, `menu_config.py`, `tests/test_board_files.py`, `boot-hook.py`, `build-environment`, `identity.py`, `layout.py`, `tablet.py`, `local.py` |
| `417aacceafbaa5fa72efb350584205afc12aa1e7` | tools: replace internal BM3 wording with public boot-manager phrasing | `boot-hook.py`, `tablet.py` |
| `747d59d6a01542fa80371e0482455a824db1b3c6` | boot/darwin: add v2 IDENTITY.BIN serial/MLB and NVRAM MLB/ROM injection | `identity.py`, `tablet.py` |
| `2bf78f56fb33f355d574b75137af610f5ea1348b` | tests: round-trip empty_nvram_proxy output through V3 NVRAM writer | `identity.py` |
| `bb781a74f8602d712e31cb486fc8bfd5281d7d44` | boot: move cross-reset mailbox and boot guard to PMIC SDAM2 | `device`, `boot-hook.py`, `build-environment`, `tablet.py` |
| `32fecb8bd203b98459b96282801df073f1391b21` | firmware/boot-manager, boot/menu: bound menu waits and recover failures | `menu_config.py`, `tests/test_board_files.py` |
| `a12704a16de7497ae66e0114b85e5d318f108dd3` | boot, boot-switch: publish installed-os in Linux FDT and gate Ubuntu boot-switch | `menu_config.py` |
| `c284ae3b7482f6733d325f9087d8059c5ebd92c5` | build: support Apple Silicon macOS hosts | `../build/support/deb_extract.py`, `build-environment` |
| `2c2a1f145101b2967e499a1d44aa5522e25c9828` | boot: count the menu down 5 seconds before the default entry | `menu_config.py` |
| `1005031379c1f384fd4d13e76e45047933ab3ddc` | drivers, kernel, userland: rename Piano* to Sm8750*/Erhai*, drop ORIGIN.toml | `tablet.py` |
| `e61a3f4f3df697c3b07b31e289f2fbc5a42db945` | build: remove disabled macOS-host build code | `build-environment` |
| `35e7ab1fcfa86676e30d41c308da25b330072641` | build: replace Darling/CLTools/26A434 with native ld64-957.1 container | `build-environment` |
| `0b989dfd7bd9014c5ef3a0c5c1e4d164608b5339` | boot: compute UEFI and ADT memory maps dynamically from live ABL FDT | `tablet.py` |
| `89751fa93240ae8feb0897985385eed7e13a0e94` | boot: keep only the memory map computed at boot | `tablet.py` |
| `f9c99b240c90e363ed2cece27c084a4a85c00749` | boot: keep the boot guard counters in macos_nvram | `device`, `boot-hook.py`, `tablet.py` |
| `287b3318d7df6a496c9eca446c1bff7151edd5dc` | installer: OPPO Pad 4 Pro and OnePlus Pad 3 as models of the board | `layout.py`, `tablet.py` |
| `e3baad6af3f133a85b0cba436d5419546e04c9b8` | build: key the products by what a build reads, by one rule | `build-environment` |
| `1ba3a506533f10e7d4def3985d04cf5f81bb86a4` | drivers: keep the tablet's pump, cell curves and GPU inputs with its board | `build-environment` |
| `b14ad703f5a2105d81817601f5b419d788b95c3e` | build: take the board from one module, or from --board-dir | `menu_config.py`, `boot-hook.py`, `build-environment`, `layout.py`, `tablet.py` |
| `f151b78077cd55162a1d8532addc9f555a387f1c` | boards: keep the firmware window, panel reset pin and disk sizes in board.toml | `layout.py` |
| `5b9963ced5759feaf18935c2f136b104ec93a083` | build: move the desktop from macOS 27.3 to 27.3.1 | `assembly.py` |
| `90273fc3d346dea1167642719b0fdb3df0f2ec5c` | image: macOS starts 30 seconds sooner | `tests/test_tablet.py`, `tests/test_setup_server.py`, `tests/tablet_files.py`, `tablet.py` |
