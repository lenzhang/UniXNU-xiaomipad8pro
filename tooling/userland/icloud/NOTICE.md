<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Attribution: Apple Account and iCloud (full-account-1227, row 32)

Upstream: `yzddmr6/onepluspad-2pro-macos` (https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Licence: BSD-2-Clause-Patent (`LICENSES/BSD-2-Clause-Patent.txt`).
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

| Upstream path and revision | Piano destination | Adaptation |
| --- | --- | --- |
| `image/project-links.sh`, `46288ee7ea4c0cc7259c56dc7d84f4b97cf900fb` (accounts, `override`: `disabled.<uid>.plist` before the session, `launchctl` with one) and `image/disabled-jobs`, `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (no iCloud or Find My agent is on it) | `piano-account-agents.sh` | gives back what a Piano seed had off instead of applying a list; a record for each account before the first change; `user/<uid>` too; `--rollback`; a PianoHelper task |
| `image/erhai-persist.sh`, `d1a5973c485aaa1561314a8c45beb81eb17af7e3` (the name) | `piano-computer-name.sh` | only over the product name, so a chosen name stays; the shared placeholder address counts as none; a hash of the hardware serial in place of the hardware UUID |
| `tests/image/test_project_links.py`, `8ba1bacd308cd8c9f370867ffa0f331450a854c4` (`DisabledJobs`, the `launchctl` stand-in) | `tests/test_account_agents.py` | macOS's own `PlistBuddy` and `lockf`; sessions, cuts, the earlier login task and the name added |

`piano-icloud.sh`, `round_trip.py` and their tests are Piano's own.
