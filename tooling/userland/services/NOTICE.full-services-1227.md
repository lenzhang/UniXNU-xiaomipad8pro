# Attribution: launchd job list and its reconciliation (full-services-1227)

Upstream: https://github.com/yzddmr6/onepluspad-2pro-macos, read at `8ba1bacd308cd8c9f370867ffa0f331450a854c4`.
Licence: BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors.

| Upstream path | Revisions | Piano destination | Adaptation |
|---|---|---|---|
| `image/disabled-jobs`, `image/disabled-jobs.license` | `eafb14c8c472b68987cfedef5d3aa38cdf8a05de`, `fa6702add7efe3734188b40fdfab6f810138bb1c`, `e41017e3236349c7870912f3503ccbf500838148`, `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9` | `tooling/userland/services/disabled-jobs` | Format, five system jobs and their harm. Piano's fairplayd and lskdd and four telemetry lines; an IOKit class for jobs that wait for a driver. mediaanalysisd returned to macOS's default on 2026-12-28 after the Metal fix and native Hexagon helper. Without modelcatalogd and ModelCatalogAgent (this tablet's neural-engine work needs them) and SoftwareUpdateNotificationManager (piano-update-notices) |
| `image/project-links.sh`, the disabled-jobs part | `eafb14c8c472b68987cfedef5d3aa38cdf8a05de`, `e41017e3236349c7870912f3503ccbf500838148`, `46288ee7ea4c0cc7259c56dc7d84f4b97cf900fb`, `7e91e2a7e05e0a7e426c2cd835a522e1a3b653d9` | `tooling/userland/piano-boot-quiet.sh` | The list, its applied record, the accounts' override files, the running watchdogd. The record is per domain; systems without one start from Piano's own history (`restored-jobs`); receipt and rollback are Piano's |
| `image/seed_settings.py`, `JOBS` and `launchd_overrides` | `eafb14c8c472b68987cfedef5d3aa38cdf8a05de`, `e41017e3236349c7870912f3503ccbf500838148`, `735ba26d2d2e0e36fd216070479b3a681efb090b`, `1642ed7626ff9fff7429900a0ff41bee67950d90` | `tooling/userland/services/seed.py` | Edits the mounted seed's files in place and keeps their format; also drops the disables of `restored-jobs` |
| `tests/image/test_project_links.py` (`DisabledJobs`), `tests/image/test_seed_settings.py` (launchd overrides) | the revisions above | `tooling/userland/test-boot-quiet.py` | The same cases on a model of launchd |
