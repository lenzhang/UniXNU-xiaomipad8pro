English | [简体中文](STATUS.zh-CN.md)

# Support status (v1.3.9, 2027-01-02)

**New in v1.3.9**: fingerprint unlock, a faster kernel, and a split on-screen keyboard that loses no letters. What was measured is in the rows
below; the rest is in the [release notes](release-notes/v1.3.9.en.md).

One row per feature. ✅ works, measured on a tablet · 🟡 works, with the gap named · ❌ does not work. "Tablet 1" has 16 GB, "tablet 2" 24 GB.
Older builds and their tables are in Git's history and in the `results-*.md` pages. Open problems in plain words: [Known issues](known-issues.md).

## System

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| ✅ | Installation, update, start from the internal storage | tablets of users with 12, 16 and 24 GB; an update takes about 45 s from "confirm" to the restart (tablet 1, 12-31) | no confirmed installation on 8 GB / 128 GB |
| ✅ | Start menu and change between systems | touch, volume keys and the keyboard cover (tablet 2, 12-31) | |
| ✅ | Mac identity of its own for each tablet | 12-28 | |
| ✅ | 16 KiB pages for 64-bit apps | Safari, Chrome, Edge, Firefox, VS Code, Discord and Bun start and run (tablet 1, 12-28) | |
| ✅ | Disks with exFAT or FAT | disk images of both formats and of HFS+ work (tablet 2, 01-01) | a real USB stick is not tried yet; NTFS does not open |
| ✅ | Linux virtual machines | 5 of 5 starts with 1 GiB (tablet 1, 12-28) | |
| ✅ | Clock after a start | right within 24 s in 51 of 52 starts of users' tablets | |

## Display and graphics

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| ✅ | 60, 90, 120 and 144 Hz | 59, 89, 118 and 143 pictures a second while a window is dragged (tablet 1, 01-01) | with "More Space" the panel uses 120 Hz instead of 144 |
| ✅ | Display off and on | 80 of 80 (tablet 1, 12-31); no failure in users' reports | |
| 🟡 | Display sizes | sizes from 5/8 to 9/8 | some are less smooth than the default |
| ✅ | GPU (DirectMetal) | 1100 MHz kept after 7.5 hours of sleep and after 94 °C; no GPU recovery in any of 23 users' reports | threadgroup memory in tile shaders and ray tracing in render passes do not work |
| ✅ | Computing with OpenCL | 5 of 5 parts of the check program (tablet 2, 01-01) | its speed is not measured |
| 🟡 | External display (USB-C) | picture, touch and extended desktop | frame timing at 60 Hz and mirroring are changed in v1.3.8, not verified on a tablet yet |
| ✅ | Brightness, automatic brightness, rotation | confirmed by hand (12-31) | |

## Input

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| ✅ | Touch | 15 to 17 ms from touch to picture at 120 Hz (tablet 1, 01-01) | |
| ✅ | Keyboard cover and trackpad | daily use; users' reports | |
| ✅ | On-screen keyboard, touch lock (PIN, pattern) | tablet 1, 12-31 and 01-01 | its new place on the password page is not verified on a tablet yet |
| 🟡 | Face unlock | since `v1.3.4` | a photo can fool it |
| 🟡 | Xiaomi Focus Pen | host tests only | waits for a user with the pen |
| 🟡 | Fingerprint (Touch ID) | the service starts, stops and falls back; the page that adds a finger opens and cancels (tablet 1, 01-02) | adding a finger and unlocking are not verified with our version yet |

## Media and wireless

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| ✅ | Hardware video decoding (H.264, HEVC) | 255 decoding sessions in 7.6 hours without a stop (a user's tablet) | an app must ask for it: some bring their own software decoder |
| 🟡 | Hardware video decoding (VP9, AV1) | works in browsers | not measured again after hours of use |
| ❌ | FairPlay (Apple Music, protected video) | fails at the key request | not possible without Apple's hardware keys |
| ✅ | Front and rear camera, flashlight | tablets 1 and 2, 12-31 and 01-01 | |
| 🟡 | Speakers | play, with volume keys | as loud as HyperOS since v1.3.8, not verified on a tablet yet; no Dolby |
| ✅ | Microphone | both tablets | |
| ✅ | Wi-Fi | 346 MB in 5 s (tablet 1, 12-27); connected 2.26 to 2.43 s after a wake, 5 of 5 (01-01) | |
| 🟡 | Bluetooth | keyboard and mouse (tablet 2, 12-06); still announced to AirDrop, Handoff and Find My after two sleeps (tablet 2, 01-01) | headphones not measured again |
| ❌ | Infrared | | sending is off |

## Power

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| 🟡 | Sleep | 33 sleeps in one night, every one woke (a user's tablet); the chip's main supply off for 94.3 % and the memory's for 95.6 % of sleeps of 30 to 710 s (01-01) | the use of a whole night is not measured yet; USB does not wake it |
| ✅ | Charging | USB-PD 9 V: 14 W (tablet 1, 12-31); original Xiaomi charger: 48 to 76 % in 15 minutes, 50 to 52 W (tablet 2, 01-01) | some Xiaomi USB-A chargers give 15 W at most |
| 🟡 | Charging while switched off | host tests only | in v1.3.8, not verified on a tablet yet |
| ✅ | Low use at rest | the kernel takes about 7 % of one core (tablet 1, 01-01) | deep CPU idle is off |

## AI

| | Feature | Measured | Gap |
| :---: | --- | --- | --- |
| 🟡 | NPU | Live Text and subject lifting run on it (both tablets, 12-27) | not for every Core ML model |
| ✅ | Language models on the GPU | see [DirectMetal and DirectInfer](directmetal-directinfer.md) | |
