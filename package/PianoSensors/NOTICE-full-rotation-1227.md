## Piano sensor recovery and rotation

The following adaptations come from yzddmr6/onepluspad-2pro-macos at
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`. Copyright (c) 2026, Leo Zhang.
All rights reserved. Copyright (c) 2026, UniXNU contributors. All rights reserved.
The imported portions retain BSD-2-Clause-Patent (full terms in
`package/PianoSensors/LICENSE`). Existing Piano GPL-2.0-or-later files retain
their local headers and the upstream notices for imported portions.

- `drivers/common/include/Sm8750DisplayFollow.h` and
  `drivers/common/include/tests/display_follow_fixture.h` supply publication
  callbacks, cleanup and the host fixture for `package/include/PianoDisplayFollow.h`
  and `package/PianoSensors/tests/display_follow_fixture.h`. Piano retains its
  panel selection and serialized power reads.
- `drivers/soc/sensors/Sm8750Sensors/{SensorsWatch.h,Sm8750Sensors.cpp,SensorsClient.h,SensorsGuard.c,SensorsGuard.h,SensorsHealth.h,SensorsRpc.c,SensorsRpc.h,SensorsStream.c,SensorsStream.h}`,
  the associated `tests/{bringup.c,erhai_board.c,rpc.c,streams.c}` and
  `drivers/soc/sensors/tests/{condition_watch.cpp,lifecycle.c}` supply
  notification, wait, session recovery and replay logic for `package/PianoSensors`
  and its tests. The driver is split across `PianoSensors.cpp`, `SensorsConditions.h`,
  `SensorsWorker.h` and `SensorsService.h`. The board tests map to `tests/piano.c`.
  Piano uses its own keyboard, backlight, DSP, audio and QRTR contracts.
- `drivers/soc/sensors/Sm8750Rotate/{AutoRotate.c,AutoRotate.h,AutoStream.c,AutoStream.h,daemon/sm8750-rotated.m,tests/auto_host.c,tests/stream_tests.h}`
  supplies retry and service notification changes for `package/PianoAuto`,
  including `daemon/piano-rotated.m`. Piano keeps its display, touch, speaker
  and login session integration.
