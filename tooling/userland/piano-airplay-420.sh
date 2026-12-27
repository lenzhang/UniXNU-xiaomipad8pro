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
# Merge the three keys through cfprefsd (defaults), preserving every other key. A key that already reads false is skipped,
# so a run with nothing to change writes and logs nothing.
#
# piano-airplay-420 --observe [minutes]: report what the last minutes (10) of screen sending really used, and change nothing.
# A preference is a wish; the encoder's own lines (PianoVideoVTEncoder.h) are the evidence. No AirPlay log is read.
D=/Library/Preferences/com.apple.airplay
if [ "${1:-}" = --observe ]; then
  m=${2:-10}
  case $m in '' | *[!0-9]*) echo 'usage: piano-airplay-420 --observe [minutes]' >&2; exit 64 ;; esac
  for k in receiverSupports444 AVConfBasedMirroringReceiverAllowAllDevices AVConfBasedMirroringSenderAllowAllDevices senderSupports4k60444; do
    v=$(/usr/bin/defaults read "$D" "$k" 2> /dev/null) || v=unset
    echo "preference $k: $v (not a negotiation result)"
  done
  /usr/sbin/sysctl -n machdep.piano_video_vt_state 2> /dev/null | /usr/bin/grep '^encoder_' || echo 'encoder inputs since boot: unknown'
  if ! t=$(/usr/bin/log show --last "${m}m" --style compact --predicate 'process == "kernel" AND eventMessage CONTAINS "PianoVideoVT encoder"'); then
    echo 'negotiated chroma: unknown (the kernel log cannot be read)'
    exit 1
  fi
  printf '%s\n' "$t" | /usr/bin/awk '
    !match($0, /PianoVideoVT encoder (stream|pid) /) { next }
    { line = substr($0, RSTART + 21) }
    line ~ /^stream [0-9a-f]+ pid [0-9]+ first picture after / {
      print line; n++; hevc += line ~ / HEVC /
      if (match(line, /[0-9]:[0-9]:[0-9]/)) seen[substr(line, RSTART, RLENGTH)]++
    }
    line ~ /^stream [0-9a-f]+ pid [0-9]+ end: / {
      split(line, v, " pts span "); split(v[2], pts, " "); split(v[2], wall, " wall span "); split(wall[2], w, " ")
      print line "; picture times lead the wall clock by " pts[1] - w[1] " ms"
      ended++
    }
    line ~ /^pid [0-9]+ refused setting / { print line; asked += line ~ /444/ }
    END {
      if (asked) print "the sender asked the encoder for 4:4:4 and was refused: " asked
      if (!n) { print "negotiated chroma: unknown (the hardware encoded no picture in this time)"; exit }
      for (c in seen) list = list (list ? ", " : "") c " in " seen[c]
      print "hardware streams: " n " (HEVC " hevc + 0 ", ended " ended + 0 ")"
      print "chroma sent by the hardware: " list "; the negotiated one if screen sending was the only encoder client"
      print "sound: not visible here"
    }'
  exit 0
fi
for k in receiverSupports444 AVConfBasedMirroringReceiverAllowAllDevices AVConfBasedMirroringSenderAllowAllDevices; do
  v=$(/usr/bin/defaults read "$D" "$k" 2> /dev/null) || :
  [ "$v" = 0 ] && continue
  if /usr/bin/defaults write "$D" "$k" -bool false; then
    /usr/bin/logger -t piano-airplay-420 "$k: ${v:-unset} -> false" || :
  else
    /usr/bin/logger -t piano-airplay-420 "$k: write failed" || :
  fi
done
exit 0
