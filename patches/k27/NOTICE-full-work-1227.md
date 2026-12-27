# Upstream notice for k27 patches 0201 and 0202

Source: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. The upstream paths are under `kernel/patches/xnu-12377.121.6/local/`.

| Imported revision | Upstream patch | Piano | Adaptation |
| --- | --- | --- | --- |
| `ce0e012ab5820915762f9698619f57feb693cc1e` (yzddmr6) | `work_interval-serve-instance-start-update-finish.patch` | `0201-k27-work-interval-instance-start-update-finish.patch` | none, the changed lines are the same |
| `7e14606578a65e47869487f514bd60c3036eebf2` (yzddmr6) | `persona-serve-pidinfo-by-audit-token.patch` | `0202-k27-persona-pidinfo-by-audit-token.patch` | none, the changed lines are the same |
| `ad43594151adce5ef4c0b2143ec8626ac384c92c` (yzddmr6) | `sched-keep-the-compositor-s-thread-groups-critical-and-fix-c.patch` | in trunk `0194` (landed with full-spm) | the donor's `sched_clutch` changes and arithmetic header, with the native AMP part in 0195; see `NOTICE-full-spm-1227.md` |
| `5c8098203f74c520ff78fe01370fb05b4c4a7ccb` (yzddmr6) | `0104-priv-let-the-MAC-policies-decide-the-work-interval-privilege.patch` | in trunk `0193` (landed with full-spm) | none, the changed lines are the same; see `NOTICE-full-spm-1227.md` |
| `669f568cc8e844b7a64e0c699f32af220ec691d8` (EnglandLobster) | `0105-work_interval-match-macOS-CREATE2-privilege-selection.patch` | in `0156-k27-shared-auth-and-desktop.patch` since before this change | not touched |
| `983e44799e81f04c1fcda234769eecf9f1a49bce` (EnglandLobster) | `0106-work_interval-release-the-interval-s-thread-group-at-disposa.patch` | in `0156-k27-shared-auth-and-desktop.patch` since before this change | not touched |

The patches change XNU files and are under APSL-2.0, as their upstream sidecars say (`SPDX-License-Identifier: APSL-2.0`).
Sidecar copyright lines: 2026 yzddmr6 (5c809820), 2026 EnglandLobster (669f568c, 983e4479). Authors and dates are kept in each patch.

`osfmk/kern/sched_clutch_interactivity.h`, which trunk 0194 adds, says that it is adapted from
[sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh), revision
`7ad4c767de76f00c24f1a2bb7c5a42847626f017`, `patches/xnu-x1e/0024-x1e-ui-critical-tg-and-strict-timers.patch`. That project is MIT
licensed (Copyright (c) 2026 sqlsec and the Snapdragon Hackintosh contributors); its XNU patches are APSL-2.0.

`tooling/k27/work-interval-upstream/` holds one of the same project's tests, unchanged (BSD-2-Clause-Patent). See its `UPSTREAM`.
The other tests of these patches (`work-interval-*`, `persona-token-*`, `clutch-ageout-*`) are Piano's own, GPL-2.0-or-later.

The licence of onepluspad-2pro-macos:

Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
