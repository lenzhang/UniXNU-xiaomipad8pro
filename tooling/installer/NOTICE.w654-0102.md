# W-654: fixes of yzddmr6/onepluspad-2pro-macos after v1.0.0, adapted

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. BSD-2-Clause-Patent (LICENSE.maintenance-1228), and GPL-2.0-only where a
file's header says so.

| Piano paths | Upstream revision | What was taken |
|---|---|---|
| `gpt_write.py`, `device` (`write-table`), `tests/test_gpt_write.py` | `6609bc54`, `cbbc5e1e` (`tools/installer/gpt_write.py`, `boot/installer/device`, `tests/installer/test_gpt_write.py`) | The partition table's copies are written and flushed one after the other and name each other. Ours asks the kernel for its partitions before and after (`tablet.py`), and puts the old table back the same way. The copies recorded from one Xiaomi Pad 8 Pro named each other already |
| `piano-net`, `tests/test_piano_net.py`, `../update/wifi.py`, `../update/tests/test_wifi.py` | `03964590`, `5671e13d` (`boot/installer/erhai-net`, `tests/installer/test_erhai_net.py`) | The password goes to wpa_supplicant as typed, and the last name of a scan keeps its spaces |
| `network.py`, `setup_server.py`, `ui/{ui.c,samples.jsonl,test-protocol}`, `tests/{test_session_network,test_setup_server}.py` | `9127ee31`, `aff1b63f`, `c761a702` (`tools/installer/setup_server.py`, `boot/installer/ui/*`, `tests/installer/{test_network,test_tablet}.py`) | The Wi-Fi screen: a proxy goes with the attempt that failed, taps count only on their own screen, Back before an installation has begun and after a retry. Ours also ignores Enter while it connects |
| `tablet.py` (`power`), `tests/test_tablet.py` | `b626e614` (`tools/installer/tablet.py`, `tests/installer/test_tablet.py`) | A supply of the scope "Device" is not the tablet's |
| `tablet.py` (`repartition`, `empty_esp`, `format_esp`), `tests/{test_tablet,test_healthy_tablets,tablet_files}.py` | `c074e228`, `f5c773a6` (`tools/installer/tablet.py`, `tests/installer/test_tablet.py`) | The backup of Android's boot images is on the tablet at each moment of an installation over an earlier one. Ours removes the boot menu of the earlier one as before, and keeps an ESP only where it holds a backup |
