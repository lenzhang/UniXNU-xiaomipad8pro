### Piano Monitor panel (N05)

Copyright (c) 2026 yzddMr6 and contributors. AppIcon © 2026 yzddmr6.
BSD-2-Clause-Patent. The full terms and disclaimer are in
`tooling/native/piano-monitor-app/Panel/LICENSE`.

From `yzddmr6/onepluspad-2pro-macos`, `userland/menubar/` at
`c5bee20a9044574b9d70caa91ff9fdf89406c2a0` into
`tooling/native/piano-monitor-app/Panel/` with the same names.
This covers BootSwitch, Controls, MenuBarRenderer, Prefs, Profile, Registry,
StatusPopoverView, SystemMetrics and UpdateChecker (.h and .m), main.m,
ErhaiVersion.h, StatusFormat.h, {en,zh-Hans}.lproj/Localizable.strings,
AppIcon.icns and its .license, make-icon.py and tests/{format_test.c,
localization_test.py,popover_test.m,version_test.c}. The source and framework
list from `userland/menubar/build.py` is adapted in `compile-panel.sh` for
Piano Monitor's Swift entry and build. The headless runner compiles the
AppKit test against the macOS SDK as in the test change
`8c51dfaa14715e62648e66b9cab309f8bedb0fb6`. Geometry from StatusPopoverView.m
is also shared with the tests through PanelLayout.h.
The status item uses Piano's samples, login choices, installed ESP targets
and power service. The header and scrolling viewport use AppKit points.

The source history, including intermediate names, is pinned below.

- `ad597581982a379983191fd3abf602203399a425` menubar: a status menu bar app for load, power, switching and updates
- `a3cd71034f7cf50831d2955c81df278d36890c4c` menubar: draw the bar symbols at the menu bar's size; give the app an icon
- `7371c30ce2d3bb2a61e19df690f52d0e44e093a3` menubar: ship the app icon in the bundle; label CPU and memory in text
- `b5e62bedef43d71c2caba17511878b13979093e7` boot, drivers: compute installed-os inventory once in UEFI for menu and macOS
- `07ebd764e763fee4ee63ea4478ebec3eaa6b4d62` menubar: redesign ErhaiStatus with Bento popover and live network rate
- `4212f9a1ec05ed26cb2f1c05616e232e101a9f7b` menubar: redesign ErhaiStatus 2.1 icons, clean bar, and expandable details
- `b029257b4515ee4cd3b08d1bc3c2b27b2723c406` drivers, userland, firmware: rename in-tree Piano* modules to Sm8750*/Erhai*
- `d80e4a4606983220328ca603e699dd406b965530` menubar: show a reset during a USB host session
- `c4d7317a35c2e586d09bc3782ecf16ef8ac2390a` menubar: dispatch thermal state notification updates to the main queue
- `1005031379c1f384fd4d13e76e45047933ab3ddc` drivers, kernel, userland: rename Piano* to Sm8750*/Erhai*, drop ORIGIN.toml
- `d0202f645ea3c8b671b63d7e8e038c5d10fe5e09` menubar: update status bar via CALayer.contents to stop WindowServer errors
- `273d302a147cf9fb5ff03432c00668562177b80d` menubar: check that every string the menu looks up has both translations
- `f8f87096c490754ac1aa1a065577d2d86e7a4ed6` menubar: Lock Rotation in the status menu
- `733e0abca3ed85a3d0033c95dbb9619822dd8787` menubar: preserve the popover content origin during relayout
- `fe4434fc94520ea2dc8d40f8a01900b5266ebb59` menubar: adapt switch card layout to installed systems
- `974a9410d6cc4a40cbe5ef3bc75e8d84665b90ad` menubar: let NSPopover resize content view when expanding details
- `619ba8ccf93c165034b3cedad4f423091b193f53` boot, menubar: add one-shot fastboot target via Stage 0 mailbox and UEFI
- `47a86a1e9adce2f128f09d24399ba7d8707e6d5c` menubar: read device specifics from a profile and run on any Mac
- `e05d7a806fa3997f78a30ee549a6fcd938228482` menubar: keep the panel's 0.14.0 layout; quick controls in one card
- `01507ca51cfbcf970495cdd874804d6e3e89208c` menubar: one More menu, link type as the network title, battery health
- `70ef6ee1fb6c1eb752b5b0d480868f2049c7c21a` menubar: one source for each fact; panel rows by component

The file `status-profile.json5` in the same destination adapts `boards/erhai/status-profile.json5`
from `8ba1bacd308cd8c9f370867ffa0f331450a854c4` to Piano hardware,
rotation preferences, release metadata and boot routing. The external pin
in UPSTREAM records `pins/erhaistatus.lock.toml` at that object.
Profile and pin revisions follow.

- `47a86a1e9adce2f128f09d24399ba7d8707e6d5c` menubar: read device specifics from a profile and run on any Mac
- `e05d7a806fa3997f78a30ee549a6fcd938228482` menubar: keep the panel's 0.14.0 layout; quick controls in one card
- `01507ca51cfbcf970495cdd874804d6e3e89208c` menubar: one More menu, link type as the network title, battery health
- `70ef6ee1fb6c1eb752b5b0d480868f2049c7c21a` menubar: one source for each fact; panel rows by component
- `1f2bcba1ecd4e55041f7b170ed42707c621158e7` userland: take ErhaiStatus from its pinned release
- `0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e` torch: the console user controls it, from the status panel
- `9d43b5998d5703e84f4711585e1496449c71a7a7` userland: ErhaiStatus 1.1.0, with the flashlight's levels in the panel
- `5ade1dbaa01ff59a81bbd97c7b8fc0c0a49e35f8` userland: ErhaiStatus 1.2.0, which restarts into an update

### Unified Liquid Glass Control Center & First-Boot Onboarding (W-403 / U6)

Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
Copyright (c) 2026, Leo Zhang. All rights reserved.
BSD-2-Clause-Patent. The full terms and disclaimer are in
`tooling/native/piano-monitor-app/Panel/LICENSE`.

Adapted from `GuangYiDing/OPPO-Pad-Mini-macOS-Release` at
`c35cf89582a94cb484649b448839ea98672d941d`:

- `tools/tablet/OPDTouchControl/OPDLiquidGlassUI.swift` into
  `Panel/PianoControlCenterCore.swift` and `Panel/PianoLiquidGlassControlCenter.swift`
  (floating Liquid Glass HUD capsule and unified Control Center quick-control grid
  adapted to Xiaomi Pad 8 Pro `PianoMonitor` touch/trackpad mode, `piano-osk` modes,
  `piano-unlock` status, 60/120/144Hz ProMotion presets, 80% battery limit,
  `piano-sleepd` auto deep sleep, automatic brightness, and auto-rotation).
- `tools/tablet/OPDTouchControl/Onboarding/{OPDOnboardingCore,OPDOnboardingAnimations,OPDOnboardingViews,OPDOnboardingWindowController}.swift`
  into `Onboarding/{PianoOnboardingCore,PianoOnboardingAnimations,PianoOnboardingViews}.swift`
  (6-screen Apple Setup Assistant–style `hello / 你好` interactive touch onboarding
  with `uid < 500`, `PIANO_SKIP_ONBOARDING=1`, and automated GUI test guardrails).

### Problem report (W-406)

Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
Copyright (c) 2026, Leo Zhang. All rights reserved.
BSD-2-Clause-Patent. The full terms and disclaimer are in
`tooling/native/piano-monitor-app/Panel/LICENSE`.

Adapted from `GuangYiDing/OPPO-Pad-Mini-macOS-Release` at
`c35cf89582a94cb484649b448839ea98672d941d`:

- `tools/tablet/OPDTouchControl/OPDLogRecorder.swift` into `Feedback/PianoLogRecorder.swift`
  (ten-second ring of three boots, recording from T0 to T1; Piano's sysctls and kept console,
  a bundle made in memory without owner names).
- `tools/tablet/OPDTouchControl/OPDDiagCore.swift` into `Feedback/PianoDiagCore.swift`
  (grouping of crash, panic and hang reports; Piano's log predicate).
- `tools/tablet/OPDTouchControl/OPDLogSanitizer.swift` into `Feedback/PianoLogSanitizer.swift` and the
  rules of `tooling/installer/feedback.py` (Piano's names; the values that name this tablet and its user).
- `tests/diag_core_swift_test.swift`: the crash fixtures of `Feedback/tests/feedback_tests.swift`.
