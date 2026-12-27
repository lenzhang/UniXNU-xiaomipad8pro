# Attribution: PianoWifi's parked radio, log helper and bring-up sleeps

Source: [yzddmr6/onepluspad-2pro-macos](https://github.com/yzddmr6/onepluspad-2pro-macos), read at commit
`8ba1bacd308cd8c9f370867ffa0f331450a854c4`, BSD-2-Clause-Patent, Copyright (c) 2026 yzddMr6 and contributors.

| Upstream path (`drivers/soc/wifi/Sm8750Wifi/`) | Commit | Here (`package/PianoWifi/`) | Adaptation |
| --- | --- | --- | --- |
| `Sm8750Wifi.cpp`: the parked radio's wait | `d98f342d614676700365d8fedf32eae9388cb543` | `PianoWifi.cpp` `restartWait` | a wake word of its own; a request also ends the power-down's retry |
| `Sm8750Wifi.cpp`: `deferPrinter` | `6619c95c0471ab63c856fe42df525c47915cc22e` | `PianoWifi.cpp` `deferPrinter` | `pianoirq::Waiter`; an untimed wait where the source has a long one |
| `Sm8750Wifi.cpp`: `eventSleep`, `linkSleep`; `WifiMhi.h`: `mhiEventPending`; `tests/qmi_host.cpp` | `f5787f23a80ae1f2520624d6ac3680b9395ac0fb` | `PianoWifi.cpp`, `WifiMhi.h`, `tests/qmi_host.cpp` | the MSI-X route is programmed before level 5's waits; Piano's own deadlines |
| `WifiMhi.h`: `load64` | `eba9f391cec01274abf18d6aa03e3864b9fd3d83` | `WifiMhi.h`, `WifiChannels.h` `ipcrPollRing` | the barrier is inside `load64` |

The licence text is in `package/PianoWifi/LICENSE`.
