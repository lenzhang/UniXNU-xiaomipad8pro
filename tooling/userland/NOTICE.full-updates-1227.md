<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Attribution: macOS update notices (full-updates-1227, row N10)

Upstream: `yzddmr6/onepluspad-2pro-macos` (https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Licence: BSD-2-Clause-Patent (`LICENSES/BSD-2-Clause-Patent.txt`).
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

| Upstream path and revision | Piano destination | Adaptation |
|---|---|---|
| `image/seed_settings.py`, `d5f2616c19fa2a17c73c7f644d54fc39778e1e5f` (four software update keys) and `15f6f524e0d85c13b97e2f4e4e39b756022689f4` (without `AutomaticCheckEnabled`, which macOS 27 deletes) | `tooling/userland/piano-update-notices.sh`, `seed_settings` | written on the tablet with `defaults`, once per Data store, so an installed store gets them too; security data somebody turned off stays off |
| `image/disabled-jobs`, `15f6f524e0d85c13b97e2f4e4e39b756022689f4` (`gui/com.apple.SoftwareUpdateNotificationManager`) | the same file, `JOB` | the one label of this row |
| `image/project-links.sh`, `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (accounts, `override`: `disabled.<uid>.plist` without a session, `launchctl` with one, unloading) | the same file, `silence` | also through `user/<uid>` when only that domain exists; an override somebody set stays; runs as a PianoHelper task |
| `tests/image/test_project_links.py`, `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`launchctl` stand-in, account cases) | `tooling/userland/test-update-notices.py` | real `defaults` and `PlistBuddy`; preference stores, PianoHelper and the installer added |
