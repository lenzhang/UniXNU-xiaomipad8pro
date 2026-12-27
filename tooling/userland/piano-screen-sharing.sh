#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6 and contributors
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos image/project-links.sh, commit 46ac874ab34fbddc088c3e74c7f4db29247c1ef2 (NOTICE.screen-sharing.md)
#
# piano-screen-sharing: a viewer of this tablet's screen connects in Standard mode. Screen Sharing's High Performance mode needs an
# HEVC 4:4:4 encoder, and the video encoder does 4:2:0 only (HEVC Main and Main 10; PianoVideoVTEncodeWire.h): the viewer would stay
# black. With preventHighPerformanceConnections set, screensharingd leaves High Performance out of what it offers viewers. Whether
# Screen Sharing is on, and who may connect, stays the user's choice: nothing here touches either.
#
# Installed as /usr/local/libexec/piano-screen-sharing, a task of PianoHelper once per boot (docs/startup-jobs.md), so new and existing
# installations both get it. Every other key is kept, and a boot with nothing to change writes nothing. The exit status is the write's:
# PianoHelper runs a task that failed again.
ss=/Library/Preferences/com.apple.ScreenSharingServer
/usr/bin/defaults read "$ss" hostSettings 2>/dev/null | /usr/bin/grep -q 'preventHighPerformanceConnections = 1;' ||
    { /usr/bin/defaults write "$ss" hostSettings -dict-add preventHighPerformanceConnections -bool true &&
        /usr/bin/logger -t piano-screen-sharing "$ss preventHighPerformanceConnections"; }
