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
- Piano panic caller trace, from `yzddmr6/onepluspad-2pro-macos` at
  `8ba1bacd308cd8c9f370867ffa0f331450a854c4`, revisions
  `9b2322938c7506d9e78bb9fc5c4ef1160293f4bc`,
  `1005031379c1f384fd4d13e76e45047933ab3ddc` and
  `0956dd10b5876157e260d8e8125748e267a17bc2`.
  The frame walk and trace formatter from
  `kernel/patches/xnu-12377.121.6/local/arm64-keep-the-panic-string-and-the-console-before-it-across.patch`
  became `patches/k27/0196-k27-piano-panic-trace.patch` (APSL-2.0, copyright
  2026 yzddmr6, with the BSD-2-Clause-Patent inline formatter). The trace
  cases from `tests/kernel/test_panic_record.c` became
  `tooling/k27/piano-panic-record/test_piano_trace.c` (BSD-2-Clause-Patent,
  copyright (c) 2026 yzddMr6 and contributors). The writer uses Piano's
  existing CVP record, first storing the panic and then adding unslid calls
  while preserving the newest console bytes. See the patch's `.license`
  sidecar, `LICENSES/APSL-2.0.txt` and `tooling/k27/piano-panic-record/LICENSE.trace`.
