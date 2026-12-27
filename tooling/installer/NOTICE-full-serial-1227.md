# Origin of the installer's serial transport (`tooling/installer`, `tooling/persist/maint-session.py`)

These files come from [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos) at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, Copyright (c) 2026 yzddmr6 and contributors. Each file keeps its SPDX line and names
its source; the licence texts are in `LICENSES/`.

| File here | Source there | Licence | Adaptation |
| --- | --- | --- | --- |
| `transport.py` | `tools/installer/transport.py` | BSD-2-Clause-Patent | names; `kUSBSerialNumberString` beside `USB Serial Number`; each open names its commands apart (`session`) and settles the server first (`settle`), and an upload's reader stops at the line's end, since the environment here outlives the host's process; `read()` split from `download()` for regions |
| `server` | `boot/installer/server` | BSD-2-Clause-Patent | also keeps `piano-maint`'s idle limit from running out |
| `sparse.py` | `tools/installer/sparse.py` | BSD-2-Clause-Patent | none |
| `70-unixnu-piano-installer.rules` | `tools/installer/70-onepluspad-2pro-macos-installer.rules` | BSD-2-Clause-Patent | product names |
| `maintenance/installer-channel` | `boot/installer/init` (waits, channel loop) | GPL-2.0-only | the partitions a maintenance session uses; a file of its own that the maintenance image's `/init` starts |
| `maintenance/usb-diag` | the maintenance image's `initramfs/usb-diag` (xiaomipad-8pro-mainline `9654edb8c`); `boot/installer/init` (serial function, Type-C wait) | GPL-2.0-only | NCM and ACM in one gadget, bound once; the Type-C wait only where the kernel has UCSI |
| `maintenance/reboot-bootloader` | the command's name | GPL-2.0-or-later (our own) | calls `piano-maint fastboot` |
| `tests/test_transport.py` | `tests/installer/test_transport.py` | BSD-2-Clause-Patent | the channel and gadget cases run the files above |

## Revisions taken

| Commit | Subject | Here | Adaptation |
| --- | --- | --- | --- |
| `929b7fdfe42deae3ccf787113c53d20c619f4f25` | install: ship a udev rule for the installer serial port and check it first | `70-unixnu-piano-installer.rules`, `transport.preflight()` | product names |
| `0087ab418f9a450bb8578350289bacf8295e68b0` | installer: keep ModemManager off the tablet's serial ports | the same | product names |
| `15387dccbca948d22c3bfae27c4489c4a9cd58b5` | installer: map the retained boot mailbox when clearing and reading it | row 31 (`device`) | the maintenance session clears no mailbox; `tooling/native/xnu-log.py` reads it through an O_SYNC mapping already |
| `1f3dfde56b6216c419d8b020540796276ae6d6f4` | installer: pick the RAM installer port by the tablet serial | `transport.installer_ports()`, `maint-session.py` `port_attached()`, `on_port()` | serial `piano-<serial>` |
| `3b2ebd95635166b5764def1ee7d75e04b2b55e47` | installer: accept stray bytes in serial replies | `transport.Serial.run()` | none |
| `87e61c9d25e7b34c2f3b3b641886a361b5428142` | installer: pick the RAM installer serial port by tablet serial on macOS | `transport.macos_serial_ports()` | the second property name |
| `36625139c99e8f8cab24ae7a49b8e995e84778a5` | installer: open the RAM installer's serial port once udev is done with it | `transport.py` | none |
| `36bdb8d7fa62a4d1220b5d8c1f2c0d818797d4b3` | installer: back up stock Android images without hard links | `maint-session.py` `store_chunks()` | every destination gets the bytes as they arrive |
| `20c1f383f34b198bf1f98527e4e4d73c4f4f7243` | installer: set raw framing on every reopen of the RAM installer's ttyGS0 | `maintenance/installer-channel` | none |
| `5750583e4c18f0256f3e675f401d8d4f50fd6b76` | boot/menu: turn the USB debug channel on per device in the macOS entry | the boot menu's row | nothing of the installer's port in it |
| `6d67a128b68ca55221e4eca4207d9b06955326cf` | installer: bind the USB gadget once the Type-C host is registered | `maintenance/usb-diag` | only where the kernel has UCSI |
| `2ef83b3b91435cc3369a746a52d8136175ce9700` | installer: open the disk of boot_a before its table is written | row 31 (`boot_slot.py`) | `maint-session.py` finds that disk through `tablet.sh map` |
| `47c79691ea5aec00eea9b3cda12cc7fc61147e69` | installer: read the tablet over the serial port in pieces | `transport.intact()`, `maint-session.py` `region_pieces()` | a piece is also asked for again when the link broke |
| `24a568751efa34c197008de8026cca82c9ac41f6` | installer: find the disk by its partition, not as /dev/sda | `maintenance/installer-channel`, `maint-session.py` `maint_bootstrap()` | the names are mapped again for every environment |
