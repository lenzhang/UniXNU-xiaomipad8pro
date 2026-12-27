<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Attribution: Screen Sharing in Standard mode

Source: `yzddmr6/onepluspad-2pro-macos`, BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors. Imported revision:
`46ac874ab34fbddc088c3e74c7f4db29247c1ef2` ("image: keep Screen Sharing from offering High Performance mode"), read again at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, where these lines are unchanged.

| Piano file | Upstream path | Adaptation |
|---|---|---|
| `piano-screen-sharing.sh` | `image/project-links.sh` (the `ss=` lines and the comment on High Performance mode) | the preference check and write as they are; a boot task of its own under PianoHelper instead of a part of the `org.erhai.project-links` job; reports to the system log instead of the console; the encoder named is Piano's |
| `test-screen-sharing.py` | `tests/image/test_project_links.py` (`test_screen_sharing_offers_no_high_performance_mode` and the recorded `defaults` calls) | also runs the real `defaults` on a scratch domain and the real PianoHelper |

The licence text is `LICENSES/BSD-2-Clause-Patent.txt`.
