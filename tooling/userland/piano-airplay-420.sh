#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-airplay-420: AirPlay negotiates 4:2:0 video, the only chroma format this tablet's video decoder (Qualcomm Iris, SM8750)
# accepts. Stock senders otherwise send 4-tile 4:4:4 HEVC ('444f'), which the decoder refuses with -12910
# (kVTVideoDecoderUnsupportedDataFormatErr). Three stock AirPlay preferences in the system-wide domain
# /Library/Preferences/com.apple.airplay select classic 4:2:0 receiving and mirroring; no Apple binary is changed.
# Installed as /usr/local/libexec/piano-airplay-420 and run by the one-shot LaunchDaemon com.unixnu.piano-airplay-420 (RunAtLoad,
# LaunchOnlyOnce: once per boot).
#
# The keys are merged through cfprefsd (defaults), never by replacing the file: every other key of the domain stays as the system
# or the owner left it, and cfprefsd's cached copy cannot write an old file back over ours. Idempotent: a key that already reads
# false is not written, so a run with nothing to change writes and logs nothing.
D=/Library/Preferences/com.apple.airplay
for k in receiverSupports444 AVConfBasedMirroringReceiverAllowAllDevices AVConfBasedMirroringSenderAllowAllDevices; do
  v=$(/usr/bin/defaults read "$D" "$k" 2> /dev/null)
  [ "$v" = 0 ] && continue
  if /usr/bin/defaults write "$D" "$k" -bool false; then
    /usr/bin/logger -t piano-airplay-420 "$k: ${v:-unset} -> false"
  else
    /usr/bin/logger -t piano-airplay-420 "$k: write failed"
  fi
done
exit 0
