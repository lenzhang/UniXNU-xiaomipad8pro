#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos image/project-links.sh
# 041e13e343ff6f7f0d35d805c07a1eae7eb6d418 (AirPlay sender preference)
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# PianoHelper runs this system task at boot and when its payload is replaced.
# The Iris decoder rejects tiled 4:4:4 HEVC ('444f'). Keep classic receiving and mirroring.
# A Mac that accepts 4:4:4 can also cause AirPlay to request an encoder profile Iris lacks.
# The sender capability is an integer. The receiver and AVConf switches are booleans.
# Merge only the changed keys through cfprefsd, leaving all other preferences alone.
#
# piano-airplay-420 --observe [minutes]: report what the last minutes (10) of screen sending really used, and change nothing.
# A preference is a wish; the encoder's own lines (PianoVideoVTEncoder.h) are the evidence. No AirPlay log is read.
D=/Library/Preferences/com.apple.airplay
keys='receiverSupports444 AVConfBasedMirroringReceiverAllowAllDevices AVConfBasedMirroringSenderAllowAllDevices senderSupports4k60444'
if [ "${1:-}" = --observe ]; then
  m=${2:-10}
  case $m in '' | *[!0-9]*) echo 'usage: piano-airplay-420 --observe [minutes]' >&2; exit 64 ;; esac
  for k in $keys; do
    v=$(/usr/bin/defaults read "$D" "$k" 2> /dev/null) || v='unset'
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
for k in $keys; do
  v=$(/usr/bin/defaults read "$D" "$k" 2> /dev/null) || :
  [ "$v" = 0 ] && continue
  case $k in
    senderSupports4k60444) type=-int value=0 ;;
    *) type=-bool value=false ;;
  esac
  if /usr/bin/defaults write "$D" "$k" "$type" "$value"; then
    /usr/bin/logger -t piano-airplay-420 "$k: ${v:-unset} -> $value" || :
  else
    /usr/bin/logger -t piano-airplay-420 "$k: write failed" || :
  fi
done
exit 0
