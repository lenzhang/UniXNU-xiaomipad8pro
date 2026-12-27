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
