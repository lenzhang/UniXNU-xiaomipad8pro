## Piano foreground torch

[yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), final source snapshot
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. BSD-2-Clause-Patent.
Copyright (c) 2026, Leo Zhang. All rights reserved.
Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, `751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb`.
Retain the notices, terms, patent grant and disclaimers in
`package/PianoTorch/LICENSE.torch-upstream` and `package/PianoTorch/LICENSE.project-upstream`.
The original driver provenance is in `package/PianoTorch/UPSTREAM.torch` and its licence sidecar.
Piano modifications and existing code retain their file licences.

- `drivers/common/log/{LogLine.h,tests/log_line.cpp}` at `51393eeb3ad14939e3e0c4823488e025b998e46d`
  and its driver integration at `9c992f06f6f22175b5aa57d80136b499ead59ba6` go to
  `package/PianoTorch/{LogLine.h,tests/log_line.inc,PianoTorch.cpp}` with the PianoTorch prefix.
- `drivers/common/privilege/CallerPrivilege.h` at `c3fdbb9ff853100af1d4471143fb9e86842a22a2`
  goes to `package/PianoTorch/CallerPrivilege.h` for the root and console task checks.
- `drivers/soc/torch/Sm8750Torch.cpp`, `Sm8750TorchClient.h`, `TorchCore.h` and `tests/torch_host.cpp`
  in that directory go to `package/PianoTorch/{PianoTorch.cpp,PianoTorchClient.h,TorchCore.h,tests/pm8550.inc}`.
  The initial service and tests come from `bf587a795bea7fddea0913980cc49eb57ce881d2`,
  renamed at `b029257b4515ee4cd3b08d1bc3c2b27b2723c406`. The changes remove diagnostics
  (`1549b77d46e4b8a9c259c5693a31af85214f7101`), sample and restore the PM8550 thermal thresholds
  (`c2c8ba10d3b8145b9e80a14a407a45d228569b4a`), distinguish opens from shorts
  (`d6366a9b497a5df414f4d2ed9b250f29922cd0e8`) and publish level changes to console clients
  (`0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e`). The adaptation uses Piano's paired channels,
  current, sensor readings, power contract and SPMI headers. Console ownership follows queued and active requests.
- `userland/torch/{erhai-torch.c,erhai-torch-args.h,tests/args_host.c}` goes to
  `tooling/native/piano-torch/{piano-torch.c,piano-torch-client.h,piano-torch-args.h,tests/args_host.c}`.
  The same initial, rename, duration and console revisions above include program-name support from
  `05b83742ce1ac6935336eb9eaa279bd16723111a` and comment edits from `41927073d73dd91db3998168c6c1fe659d311170`.
  The CLI and Swift panel share the Piano registry request and read back the effective current.
- The flashlight control from `boards/erhai/status-profile.json5` at
  `0d45a3ca0b1c706ce2630391a283fd5cd7fdd72e` and `9d43b5998d5703e84f4711585e1496449c71a7a7`
  maps to `tooling/native/piano-torch/{TorchCommands.swift,TorchPanel.swift}` and the
  `tooling/native/piano-monitor-app/PianoMonitorApp.swift` popover using Piano's four levels.
  The SwiftUI implementation uses the profile contract. No external application binary or source is included.
