- Piano board profiles and WCN7860 resources (N60), adapted from
  `yzddmr6/onepluspad-2pro-macos` at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
  BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  The Wi-Fi driver additionally carries Copyright (c) 2026, Leo Zhang. All rights reserved.
  See `LICENSES/BSD-2-Clause-Patent.txt` and `package/PianoWifi/LICENSE`.
  - `boards/erhai/board.toml` and `tests/installer/test_install.py` at
    `114a05f0fdb85d7e46afa9a89c68aafd5bb7b1a0`,
    `287b3318d7df6a496c9eca446c1bff7151edd5dc` and
    `72a11de7a5edd37191f1b81d4ab09d8ffe6ac651` inform
    `tooling/persist/{board_profile,unit_profile,unit_probe,test_board_profile}.py`.
    Match Piano's protected prefix independently of storage policy and optional IDs.
    `tools/installer/{main,layout}.py` (GPL-2.0-only, Copyright (c) 2026 yzddmr6,
    Origin `yzddmr6/onepluspad-2pro-mainline` `0d1d32e870c94e5aff06f5b5b01aa5f3372ceaaf`,
    `tools/{install,prepare-dualboot}.py`) supplied workflow context only, no source copied.
  - `tools/build-support/wifi.py`, `drivers/soc/wifi/{board-header.py,WifiFirmware.cpp,tests/model_firmware.py}`
    at `287b3318d7df6a496c9eca446c1bff7151edd5dc` and
    `0abc9192d4300af94680d0034687f04a8b6ef63a` inform the named member substitutions
    in `tooling/persist/board_profile.py` and their host tests. Piano reads its local modem volume.
    No donor firmware, board IDs or calibration are included.
  - `boards/erhai/board.toml`, `tools/{boot-hook.py,boot-build-kc.py,installer-build}`,
    `tests/boot/test_boot_compose.py` at `45add43b1d77e21c234e519525937ba9425ae84d`
    and `boot/darwin/ErhaiMemoryFdt.c` at `0bdbf2e421405c4e066af21f1519ccc29edb7ac6`
    supply the ABL tuple edit and bounded token walk adapted in
    `tooling/persist/{board_fdt,test_board_fdt,build-boot}.py` and
    `tooling/bootimg/{build,verify}-ram-images.py`. Piano keeps its live DarwinBoot memory plan.
    `drivers/soc/gpu/erhai/ErhaiGpuInputs.h` and `drivers/soc/gpu/tests/bin-selection.c`
    at `a05111264281281c1b7beaa0c1cbf38224d9cbaf` (header moved to
    `drivers/board/erhai/gpu/ErhaiGpuInputs.h` by `1ba3a506533f10e7d4def3985d04cf5f81bb86a4`)
    informed `tooling/k27/gen-piano-gpu-inputs.py` and the SoC cases. Piano's own GPU
    input set and measured default supply the IDs.
  - `drivers/soc/wifi/Sm8750Wifi/{WifiHw.h,WifiWlfw.h,Sm8750Wifi.cpp,tests/qmi_host.cpp}`
    at `75c8154c82aeff43d3efc27f21cd2e33bbb4d777` supply the chip-bit and file
    availability selection in `package/PianoWifi/{WifiHw.h,WifiWlfw.h,PianoWifi.cpp,tests/qmi_host.cpp}`.
    The membership and digest logic above is adapted in
    `tooling/persist/{wifi_board_header,test_wifi_board_header}.py`, `WifiWlfw.h` and
    `tooling/k27/build-native-piano-wifi.sh`. One generated table drives DMA sizing,
    logging and WLFW downloads. Only the sourced Piano API-1 name is configured.
    The firmware-optional header correction in `drivers/soc/wifi/{board-header.py,tests/model_firmware.py}`
    at `1dffac8659f57de3fa0c19a119fe46060cfe6199` is retained by keeping the
    Wi-Fi table separate from shared pins and rails.
