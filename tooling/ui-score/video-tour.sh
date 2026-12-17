#!/bin/bash
# SPDX-License-Identifier: MIT
# video-tour.sh PAD OUT: the video check of a pad gate (owner 2026-12-16): the iPhone Continuity Camera records a scripted
# HID-only UI tour (ui-score scenario VT: idle across a minute change, Finder scroll + select, window drag, Notification Center,
# Mission Control, OSK typing, lock + login) at its highest offered rate, while ui-score measures the compositor's presented
# frames per step (flip ring). Then video-tour-review.py writes OUT/VIDEO-REVIEW.md (FRAMERATE table, visible hitches, frames).
# Hold /tmp/PAD.lock around it. The login secret goes by absolute path (PIANO_LOGIN_SECRET_FILE or --secret in UI_ARGS).
# Exit: 0 done, 3 camera not usable, 4 camera paused/blurred (row FAIL), 5 tour error, 2 usage.
set -uo pipefail
PAD=${1:?pad}; OUT=${2:?out}; mkdir -p "$OUT"
HERE=$(cd "$(dirname "$0")" && pwd)
CAM=${VT_CAMERA:?VT_CAMERA (the avfoundation device name of the recording camera, from the local env)}
SECRET=${PIANO_LOGIN_SECRET_FILE:?PIANO_LOGIN_SECRET_FILE (absolute path of the login secret)}
log() { echo "[$(date +%T)] $*" | tee -a "$OUT/video-tour.log"; }
camidx() { ffmpeg -hide_banner -f avfoundation -list_devices true -i "" </dev/null 2>&1 | awk -v c="$1" '/video devices/{v=1;next} /audio devices/{v=0} v && match($0,/\] \[[0-9]+\] /){ n=substr($0,RSTART+RLENGTH); i=substr($0,RSTART+3,RLENGTH-5); if(n==c){print i; exit}}'; }
I=$(camidx "$CAM"); [ -n "$I" ] || { log "CAMERA row FAIL: no video device named $CAM"; echo "VT-END rc=3 camera=absent" > "$OUT/end"; exit 3; }
# usable:1 (ContinuityCaptureAgent) when the agent runs; then a 2 s known-positive grab: a sharp frame (edge density >= 0.5)
cp=$(pgrep -x ContinuityCaptureAgent | head -1); u=none
[ -n "$cp" ] && u=$(/usr/bin/log show --last 2m --style compact --predicate "processID == $cp AND eventMessage CONTAINS \"usable:\"" 2>/dev/null | grep -o 'usable:[01]' | tail -1)
u=${u:-none}; log "camera $CAM index $I, $u"
CAMFAIL=""
[ "$u" = usable:0 ] && { log "CAMERA row FAIL: usable:0 (the owner must wake the phone); the tour runs for the frame rows"; CAMFAIL="rc=3 camera=usable:0"; }
[ -z "$CAMFAIL" ] && timeout 30 ffmpeg -hide_banner -loglevel error -f avfoundation -framerate 60 -video_size 1920x1080 -i "$CAM:none" -t 2 -y "$OUT/precheck.mp4" </dev/null
E=$(ffmpeg -hide_banner -nostdin -sseof -0.5 -i "$OUT/precheck.mp4" -frames:v 1 -vf "format=gray,edgedetect=low=0.02:high=0.08,signalstats,metadata=print" -f null - 2>&1 | grep -oE 'YAVG=[0-9.]+' | tail -1 | cut -d= -f2)
log "precheck edge density ${E:-none} (sharp >= 0.5)"
[ -z "$CAMFAIL" ] && { awk -v e="${E:-0}" 'BEGIN{exit !(e>=0.5)}' || { log "CAMERA row FAIL: paused or blurred stream (edge ${E:-none}); the tour runs for the frame rows"; CAMFAIL="rc=4 camera=paused edge=${E:-none}"; }; }
FP=""
if [ -z "$CAMFAIL" ]; then
# the device by NAME, not index: 12-17 21:14 the index moved between the precheck and the recording (another camera
# enumerated), so the recording opened a stale index and failed with an I/O error
# record: wall-clock timestamps (the "start:" line = the wall time of the first frame); SIGINT finalizes the mp4
ffmpeg -hide_banner -use_wallclock_as_timestamps 1 -f avfoundation -framerate 60 -video_size 1920x1080 -i "$CAM:none" \
  -c:v h264_videotoolbox -b:v 16M -y "$OUT/tour.mp4" </dev/null > "$OUT/ffmpeg.log" 2>&1 &
FP=$!
sleep 3
kill -0 $FP 2>/dev/null || { log "ffmpeg did not start: $(tail -3 "$OUT/ffmpeg.log")"; CAMFAIL="rc=3 camera=record-failed"; FP=""; }
fi
log "recording (ffmpeg pid ${FP:-none}); tour"
bash "$HERE/ui-score.sh" run --pad "$PAD" --out "$OUT/ui" --only VT --secret "$SECRET" > "$OUT/ui-score.out" 2>&1; urc=$?
sleep 2; [ -n "$FP" ] && { kill -INT $FP; wait $FP; }; log "recording stopped (ui-score rc $urc)"
python3 "$HERE/video-tour-review.py" "$OUT" > "$OUT/review.out" 2>&1; rrc=$?
log "review rc $rrc: $(tail -2 "$OUT/review.out" | tr '\n' ' ')"
[ $urc = 0 ] && [ -s "$OUT/ui/VT/metrics.json" ] || { echo "VT-END rc=5 tour=error ui=$urc review=$rrc" > "$OUT/end"; exit 5; }
[ -n "$CAMFAIL" ] && { echo "VT-END $CAMFAIL $(tail -1 "$OUT/review.out")" > "$OUT/end"; exit ${CAMFAIL:3:1}; }
echo "VT-END rc=0 $(tail -1 "$OUT/review.out")" > "$OUT/end"
