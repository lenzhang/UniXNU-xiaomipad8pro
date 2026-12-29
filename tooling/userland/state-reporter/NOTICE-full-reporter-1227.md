- Piano session reporter, from `yzddmr6/onepluspad-2pro-macos` at
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, copyright (c) 2026 yzddMr6 and
  contributors, BSD-2-Clause-Patent (`tooling/userland/state-reporter/LICENSE`).
  `image/bringup/erhai-state.sh` and `tests/image/test_state_reporter.py` became
  `tooling/userland/state-reporter/piano-state.pl` and
  `tooling/userland/state-reporter/test_state_reporter.py`. Revisions
  `57251ca69ae894fa94869aa5df09fa1905360bf7`,
  `dde337cc14a29c88355392b3c8c810784d0c9813`,
  `1d3ecf083a96f963ee833a0ec8e0ebc63daf996c`,
  `139cc09e576d7f177c87c20d1f088b9378cd30d9` and
  `b3cc783050adddcb01551703459627564d32957f`. The foreground watcher uses
  PianoHelper's startup and completion records and Piano's read-only reset
  evidence. The host fixtures exercise that task with synthetic reports.

- Deferred crash reporting in the same scanner and tests follows
  `onepluspad-2pro-macos` at `469beef79fdf819c4d27d479ba54c1f25a0948cd`.
  BSD-2-Clause-Patent, see `UPSTREAM` and `LICENSE`.
