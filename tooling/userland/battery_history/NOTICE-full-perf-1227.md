- **Battery usage history on Piano (N22)**. Adapted from
  `yzddmr6/onepluspad-2pro-macos`, final tree
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent.
  Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
  See `tooling/userland/battery_history/LICENSE` and `UPSTREAM`.
  - `image/disabled-jobs` (two former entries from
    `fc83b45e7eafa1c785d87881a8370ae8b4d68cbd`, removed in
    `a5214df97c30a3f8647263793d6be8e6ced1a8a6`, with its licence sidecar),
    `image/seed_settings.py` (`e41017e3236349c7870912f3503ccbf500838148`)
    and `image/project-links.sh` (`a5214df97c30a3f8647263793d6be8e6ced1a8a6`,
    `46288ee7ea4c0cc7259c56dc7d84f4b97cf900fb`,
    `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9`) map to
    `tooling/userland/battery_history/{retired-jobs,seed.py,piano-battery-history.sh}`,
    `tooling/k27/build-desktop-images.sh` and the Piano userland stager and
    startup table. Restore the power log jobs in copied seeds and retire
    inherited system overrides once through launchd on retained Data.
  - `drivers/soc/power/{AppleSMCBridge.cpp,AppleSMCBridge.h,SmcChargeLimit.h,tests/smc.cpp}`
    (`7f7a2c92dd990a89c26da10727a86767869d284c`,
    `721bf5596bfd1a11ff98d55ec6244d4c886cf708`,
    `7c40bbe96f74dff9dc4e0356670258a181b3ed81`) map to
    `package/PianoPolicy/{AppleSmc.cpp,Smc.h,tests/}` and the host tests in
    `tooling/userland/battery_history/`. Reuse Piano's class, client types,
    permissions and charge interface. Adapt the empty enumeration response
    and wire tests to its inline buffers and battery publisher.
