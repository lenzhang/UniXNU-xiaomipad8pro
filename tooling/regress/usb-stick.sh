#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
# W-585: does the tablet see a USB stick? Watches the USB-C port for 90 s while you put a stick in. No root, no lock handling.
#
#   usb-stick.sh pad1|pad2       start it on that tablet, through the ssh helper in PIANO_PSSH (default /tmp/pssh.sh), and show it
#   usb-stick.sh pad1|pad2 log   show the newest log of that tablet
#   usb-stick.sh here            run it on this computer
#
# The stick needs the port the Mac's cable is in: once started, the row runs on by itself (nohup) and writes its log to
# /private/var/tmp/usb-stick-TIME.log. Use a helper that goes over Wi-Fi to watch it live, or read the log when the cable is back.
# It writes 64 MB into a new folder of its own on the stick, reads them back and removes file and folder. It never formats, and it
# opens no other file. One line a second, then one line "ROW PASS|FAIL name: detail" per step. Exit 0: all passed.
set -uo pipefail
TMP=/private/var/tmp
case ${1:-} in
  pad1|pad2)
    SSH=${PIANO_PSSH:-/tmp/pssh.sh}
    if [ "${2:-}" = log ]; then
      # shellcheck disable=SC2016  # the tablet's shell expands it
      exec "$SSH" "$1" 'log=$(ls -t '$TMP'/usb-stick-*.log 2>/dev/null | head -1); [ -n "$log" ] || { echo "no log" >&2; exit 2; }; echo "$log"; cat "$log"; tail -1 "$log" | grep -q "^RESULT PASS"'
    fi
    # shellcheck disable=SC2016
    log=$("$SSH" "$1" 'f='$TMP'/usb-stick-$(date +%Y%m%d-%H%M%S); cat > "$f.sh" && { nohup caffeinate -i /bin/bash "$f.sh" here > "$f.log" 2>&1 < /dev/null & echo "$f.log"; }' < "$0")
    case $log in $TMP/usb-stick-*.log) ;; *) echo "it did not start: ${log:-no answer}" >&2; exit 2 ;; esac
    echo "running on $1, log $log. Without Wi-Fi: change the cable now, later: $0 $1 log"
    exec "$SSH" "$1" "tail -n +1 -f $log & until grep -q '^RESULT ' $log; do sleep 1; done; sleep 1; kill \$!; grep -q '^RESULT PASS' $log" ;;
  here) ;;
  *) echo "usage: $0 pad1|pad2 [log] | here" >&2; exit 2 ;;
esac
trap '' HUP
SECONDS_TO_WATCH=${USB_STICK_SECONDS:-90} TICK=${USB_STICK_TICK:-1} MB=${USB_STICK_MB:-64}
W=$(mktemp -d "${TMPDIR:-/tmp}/usb-stick.XXXXXX") || exit 2
trap 'rm -rf "$W"' EXIT
trap 'exit 1' INT TERM
FAILED=0
row() { [ "$1" = PASS ] || FAILED=1; printf 'ROW %s %s: %s\n' "$1" "$2" "$3"; }
bounded() { perl -e 'alarm shift; exec @ARGV or exit 127' "$@"; }       # bounded SECONDS COMMAND...
number() { case $1 in ''|*[!0-9]*) return 1 ;; esac; }

# The registry, once: PORT (PianoUsbHost's line), MV and READING (PianoPower's VBUS and the number of its report, about every 5 s).
look() {
  local charge valid
  PORT=$(bounded 5 ioreg -rc PianoUsbHost -d1 -l -w0 | sed -n 's/.*"piano-usbhost-port" = "\(.*\)"$/\1/p' | head -1)
  charge=$(bounded 5 ioreg -rc PianoPower -d1 -l -w0 | grep '"PianoCharge" = ')
  MV=$(printf '%s\n' "$charge" | sed -n 's/.*"VBUS"=\([0-9]*\).*/\1/p')
  valid=$(printf '%s\n' "$charge" | sed -n 's/.*"InputValid"=\([0-9]*\).*/\1/p')
  number "$valid" && [ $((valid & 1)) = 1 ] || MV=''                    # bit 0: VBUS was read
  READING=$(printf '%s\n' "$charge" | sed -n 's/.*[{,]"Seq"=\([0-9]*\).*/\1/p')
  ROLE=${PORT##*controller: }
  bounded 5 ioreg -rc IOUSBHostDevice -l -w0 > "$W/usb"
  # A hub's devices are inside the hub's own part, and ioreg prints none of them twice.
  DEVICES=$(grep -c '+-o .*<class IOUSBHostDevice,' "$W/usb")
  NAMES=$(sed -n 's/.*+-o \(.*\)@[0-9a-f]* *<class IOUSBHostDevice,.*/\1/p' "$W/usb" | paste -sd, -)
  DISKS=$(sed -n 's/.*"BSD Name" = "\(disk[0-9s]*\)"$/\1/p' "$W/usb" | sort -u | paste -sd' ' -)   # only disks that hang on a USB device
  VOLUMES='' VOLUME=''
  mount > "$W/mount"
  local disk line place
  for disk in $DISKS; do
    line=$(grep -E "^([^ ]*/)?$disk/? on /" "$W/mount" | head -1)
    [ -n "$line" ] || continue
    place=${line#* on }; place=${place% (*}
    VOLUMES="$VOLUMES${VOLUMES:+, }$place (${line##* (}"
    case $line in *'read-only'*) ;; *) [ -n "$VOLUME" ] || VOLUME=$place ;; esac
  done
}
# A device of ours is on the port: a stick, a drive, a hub. A computer or a charger reads DFP.
device_on_port() {
  case $PORT in *'UFP'*|*', we source,'*) return 0 ;; esac
  case $ROLE in *host*) return 0 ;; esac
  return 1
}
# 64 MB into a folder of ours on the volume $1, past the cache both ways, then file and folder removed.
write_and_read() {
  local folder free
  free=$(df -k "$1" | awk 'NR == 2 { print $4 }')
  number "$free" && [ "$free" -ge $(((MB + 16) * 1024)) ] || { echo "FAIL not enough room on $1 (${free:-?} KB free): nothing written"; return; }
  folder=$(mktemp -d "$1/piano-w585-XXXXXX") || { echo "FAIL no folder could be made on $1"; return; }
  # shellcheck disable=SC2016  # perl's variables
  bounded 90 perl -MFcntl -MDigest::SHA -MTime::HiRes=time -MIO::Handle -e '
    my ($path, $mb) = @ARGV; my ($block, $buffer);
    my $past = sub { fcntl($_[0], 48, 1) if $^O eq "darwin" };   # F_NOCACHE
    open my $random, "<", "/dev/urandom" or die "urandom: $!"; read($random, $block, 1 << 20) == 1 << 20 or die "urandom";
    my ($want, $have) = (Digest::SHA->new(256), Digest::SHA->new(256)); my $start = time;
    sysopen my $out, $path, O_WRONLY | O_CREAT | O_EXCL or die "create: $!\n"; $past->($out);
    for my $i (1 .. $mb) { substr($block, 0, 4) = pack "N", $i; $want->add($block);
      (syswrite($out, $block) // 0) == length $block or die "write at $i MB: $!\n" }
    $out->sync or die "sync: $!\n"; close $out or die "close: $!\n"; my $middle = time;
    sysopen my $in, $path, O_RDONLY or die "open: $!\n"; $past->($in);
    while (my $n = sysread($in, $buffer, 1 << 20) // die "read: $!\n") { $have->add($buffer) }
    my $end = time; $want->hexdigest eq $have->hexdigest or die "the file read back differs\n";
    printf "PASS %d MB written at %.0f MB/s, read back at %.0f MB/s, the same\n", $mb, $mb / ($middle - $start + 1e-6), $mb / ($end - $middle + 1e-6);
  ' "$folder/data.bin" "$MB" > "$W/verdict" 2> "$W/error" || echo "FAIL $(tail -1 "$W/error" | grep . || echo 'stopped after 90 s')" > "$W/verdict"
  rm -f "$folder/data.bin" "$folder/._data.bin"
  rmdir "$folder" 2>/dev/null; rm -f "$1/._${folder##*/}"
  if [ ! -e "$folder" ]; then sed "s|\$| ($1, removed again)|" "$W/verdict"
  else echo "FAIL $(cut -d' ' -f2- "$W/verdict"); our folder is still there: $folder"; fi
}

echo "system $(sw_vers -buildVersion 2>/dev/null), kernel $(sysctl -n kern.uuid 2>/dev/null), $(date '+%F %T')"
echo "put the USB stick into the USB-C port within the next $((SECONDS_TO_WATCH - 30)) s and leave it in"
plug='' volts='' host='' enumerated='' disk='' volume='' low='' early='' names='' shown='' writer=''
start=$(date +%s)
for ((i = 0; i < SECONDS_TO_WATCH; i++)); do
  look
  now=$(($(date +%s) - start))
  printf '%3d s | port %s | VBUS %s mV | %s | USB devices %s%s | disks %s | volumes %s\n' "$now" "${PORT:-no line}" "${MV:-?}" \
    "${ROLE:-no role}" "$DEVICES" "${NAMES:+ ($NAMES)}" "${DISKS:-none}" "${VOLUMES:-none}"
  if [ -z "$plug" ] && device_on_port; then plug=$now; [ "$i" != 0 ] || shown=' (it was in before the start: no time measured)'; fi
  if [ -n "$plug" ]; then
    since=$((now - plug))
    # VBUS comes with a report about every 5 s: only one that is made later than 3 s after the plug can say that 5 V are late.
    [ $since -gt 3 ] || early=$READING
    if [ -z "$volts" ] && number "$MV"; then
      if [ "$MV" -ge 4500 ] && [ "$MV" -le 5600 ]; then volts=$since
      elif [ $since -gt 3 ] && [ "$READING" != "$early" ]; then
        [ -n "$low" ] || low="$MV mV $since s after the plug"
      fi
    fi
    case $ROLE in *host*) [ -n "$host" ] || host=$since kind=$ROLE ;; esac
    if [ "$DEVICES" -gt 0 ]; then [ -n "$enumerated" ] || enumerated=$since; names=$NAMES; fi
    if [ -n "$DISKS" ]; then [ -n "$disk" ] || disk=$since; disks=$DISKS; fi
    if [ -n "$VOLUMES" ]; then [ -n "$volume" ] || volume=$since; volumes=$VOLUMES; fi
    if [ -n "$VOLUME" ] && [ -z "$writer" ]; then write_and_read "$VOLUME" > "$W/written" 2>&1 & writer=$!; fi
  fi
  sleep "$TICK"
done
[ -z "$writer" ] || wait "$writer"

if [ -z "$plug" ]; then
  why="the port never saw a device in $SECONDS_TO_WATCH s (last: ${PORT:-no line}, VBUS ${MV:-?} mV)"
  for step in '5 V' 'host mode' device disk volume 'write and read'; do row FAIL "$step" "$why"; done
else
  echo "the port saw a device at $plug s$shown"
  if [ -n "$volts" ] && [ -z "$low" ]; then row PASS '5 V' "reported $volts s after the plug (a report about every 5 s, none of them low after 3 s)"
  else row FAIL '5 V' "${low:-no 5 V reported, last ${MV:-?} mV}${volts:+; 5 V after $volts s}"; fi
  if [ -n "$host" ] && [ "$host" -le 5 ]; then row PASS 'host mode' "$kind after $host s"
  else row FAIL 'host mode' "${host:+only after $host s}${host:-never}"; fi
  if [ -n "$enumerated" ]; then row PASS device "$names, after $enumerated s"; else row FAIL device 'no USB device appeared'; fi
  if [ -n "$disk" ]; then row PASS disk "$disks, after $disk s"; else row FAIL disk 'no disk on a USB device'; fi
  if [ -n "$volume" ]; then row PASS volume "$volumes, after $volume s"; else row FAIL volume 'nothing mounted'; fi
  if [ -s "$W/written" ]; then read -r result detail < <(tail -1 "$W/written"); row "$result" 'write and read' "$detail"
  else row FAIL 'write and read' 'no volume that can be written'; fi
fi
echo "last loan: $(bounded 5 ioreg -rc PianoUsbHost -d1 -l -w0 | sed -n 's/.*"piano-usbhost-last-loan" = "\(.*\)"$/\1/p' | head -1)"
if command -v log > /dev/null; then
  echo 'the drivers, last 3 minutes:'
  bounded 40 log show --last 3m --style compact --predicate 'sender CONTAINS "PianoUsbHost" || sender CONTAINS "PianoDwc3"' 2>/dev/null |
    grep -E 'USB-C port|override|port: |host session|link watch' | tail -40
fi
[ $FAILED = 0 ] && echo 'RESULT PASS' || echo 'RESULT FAIL'
exit $FAILED
