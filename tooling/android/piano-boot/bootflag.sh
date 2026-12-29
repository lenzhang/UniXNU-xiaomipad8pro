#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano's Android/macOS/Ubuntu boot flag from a shell: Android (Magisk module, root) through the SDAM nvmem file, and, once the kext
# sysctl exists, macOS through `sysctl machdep.piano_bootflag`. The codec is firmware/selector/bootflag.h's v2, byte for byte (the
# host test compares both over every value and request).
#   bootflag.sh show | once-android | once-macos | once-clear | default-android | default-macos | reset | once-ubuntu | default-ubuntu
#   bootflag.sh ... | once-windows | default-windows: RESERVED for the coming Windows picker - piano_bootflag_apply refuses them
#   today (request numbers 9/10), so they are refused here too, exit 3; they land together with the picker.
#   bootflag.sh ... | once-maintenance: the next boot starts the ESP's maintenance Linux (request 11, docs/tablet-update.md)
#   bootflag.sh --dry-run [--mock-byte DECIMAL] [REQUEST] (uses a synthetic byte, with no backend access)
# Backends: PIANO_BOOTFLAG_NVMEM=FILE (Android; default: the nvmem device whose of_node is sdam@7100), or
# PIANO_BOOTFLAG_BACKEND=sysctl (macOS, root): `sysctl machdep.piano_bootflag` reads the byte, writing a request number (1..8, 11; 9/10
# pass the kext's range gate and piano_bootflag_apply refuses them: package/include/PianoBootFlagSdam.h) needs the boot argument
# piano-bootflag-write=1.
# PIANO_BOOTFLAG_BACKEND=regmap (read-only): the SPMI regmap's debugfs address/count/data files (debugfs mounted privately and
# unmounted again when it is not mounted). The nvmem backend falls back to it automatically when the auto-detected sdam@7100
# nvmem file reads nothing: stock HyperOS 3 (GKI 6.6.77, vendor nvmem_qcom_spmi_sdam) registers every SDAM nvmem device with
# size 0, so its sysfs file reads EOF and refuses writes, while the PMIC's SDAM_SIZE says 128 bytes. That kernel has no write
# path (regmap debugfs data is 0400, raw SPMI is out: docs/spmi-lock.md), so a write request there fails closed (exit 4)
# before anything is written. PIANO_BOOTFLAG_SYS=DIR replaces /sys (host fixtures).
# Offset 0x49 (73). A byte that is not ours is never written (exit 3). Writers store the 0xE0 family (or 0x00); the frozen legacy
# 0xA0 family is still honoured as input and decoded through the v2 fields.
OFF=73

is_byte() {
  case "$1" in
    0|[1-9]|[1-9][0-9]|[1-9][0-9][0-9]) [ "$1" -le 255 ] ;;
    *) return 1 ;;
  esac
}

ours() {  # $1 decimal byte (bootflag.h piano_bootflag_ours)
  is_byte "$1" || return 1
  v=$1
  [ "$v" -eq 0 ] && return 0
  [ $((v & 240)) -eq 224 ] && return 0                      # the v2 0xE0 family, what every writer stores
  [ $((v & 243)) -eq 176 ] && return 0                      # 0xB0 | default << 2: once maintenance
  [ $((v & 248)) -eq 160 ] || return 1                      # the frozen v1 0xA0 family, honoured as input
  [ $((v & 3)) -ne 3 ]                                      # 0xA3 and 0xA7 (both ONCE bits) stay foreign
}

once_field() {  # $1 ours byte -> the v2 ONCE field 0..3, 4 = maintenance (bootflag.h piano_bootflag_decode; the legacy bits 0/1 carry the same values)
  v=$1
  [ "$v" -eq 0 ] && { echo 0; return; }
  [ $((v & 243)) -eq 176 ] && { echo 4; return; }
  echo $((v & 3))
}

def_field() {  # $1 ours byte -> the v2 DEFAULT field 0..3 (0 macOS, 1 Android, 2 Ubuntu, 3 Windows reserved)
  v=$1
  [ "$v" -eq 0 ] && { echo 0; return; }
  if [ $((v & 240)) -eq 224 ] || [ $((v & 243)) -eq 176 ]; then echo $(((v >> 2) & 3)); return; fi
  [ $((v & 4)) -ne 0 ] && echo 1 || echo 0                  # legacy bit 2 = default Android
}

encode() {  # $1 once, $2 default -> the stored byte: 0x00 when nothing is pending (bootflag.h piano_bootflag_encode)
  o=$1; d=$2
  [ "$o" -eq 0 ] && [ "$d" -eq 0 ] && { echo 0; return; }
  [ "$o" -eq 4 ] && { echo $((176 | (d << 2))); return; }
  echo $((224 | o | (d << 2)))
}

apply() {  # $1 old, $2 request -> prints the new byte (always 0x00, the 0xE0 family or once maintenance); 1 = refuse: a foreign byte, an unknown
           # request, or the reserved once-/default-windows (9/10), which piano_bootflag_apply refuses today
  ours "$1" || return 1
  o=$(once_field "$1"); d=$(def_field "$1")
  case "$2" in
    once-android) o=1 ;;
    once-macos) o=2 ;;
    once-ubuntu) o=3 ;;
    once-maintenance) o=4 ;;
    once-clear) o=0 ;;
    default-android) d=1 ;;
    default-macos) d=0 ;;
    default-ubuntu) d=2 ;;
    reset) o=0; d=0 ;;
    *) return 1 ;;
  esac
  encode "$o" "$d"
}

reserved() {  # $1 request name: the 9/10 requests reserved for the Windows picker
  case "$1" in once-windows|default-windows) return 0 ;; esac
  return 1
}

describe() {
  v=$1
  if ! ours "$v"; then echo "not ours ($(printf '0x%02x' "$v")): untouched, the selector boots macOS"; return; fi
  d=$(def_field "$v")
  case "$d" in
    0) d=macOS ;; 1) d=Android ;; 2) d=Ubuntu ;;
    3) d="Windows (reserved, boots macOS)" ;;               # DEFAULT field 3: reserved, the selector falls back to macOS
  esac
  o=$(once_field "$v")
  case "$o" in
    0) o=none ;; 1) o=Android ;; 2) o=macOS ;; 3) o=Ubuntu ;; 4) o="maintenance Linux" ;;
  esac
  echo "flag $(printf '0x%02x' "$v"): default $d, next boot once: $o"
}

SYS=${PIANO_BOOTFLAG_SYS:-/sys}

nvmem_dev() {  # the auto-detected sdam@7100 (or Linux 7.4 nvram@7100) nvmem device directory
  for d in "$SYS"/bus/nvmem/devices/*; do
    case "$(readlink -f "$d/of_node" 2>/dev/null)" in *sdam@7100|*nvram@7100) echo "$d"; return ;; esac
  done
  return 1
}

nvmem() {
  if [ -n "${PIANO_BOOTFLAG_NVMEM:-}" ]; then echo "$PIANO_BOOTFLAG_NVMEM"; return; fi
  for d in "$SYS"/bus/nvmem/devices/*; do
    case "$(readlink -f "$d/of_node" 2>/dev/null)" in *sdam@7100|*nvram@7100) echo "$d/nvmem"; return ;; esac
  done
  return 1
}

rd_nvmem() {
  f=$(nvmem) || { echo "no sdam@7100 nvmem device" >&2; return 1; }
  [ -f "$f" ] || return 1
  # The error marker makes a failed dd invalid even if it emitted a byte.
  x=$({ dd if="$f" bs=1 skip=$OFF count=1 2>/dev/null || printf 'XX'; } | od -An -tu1 | tr -d ' \n')
  is_byte "$x" || return 1
  echo "$x"
}

rd_regmap() {  # read-only: SDAM base (from the of_node name sdam@BASE) + 0x49 through the parent SPMI device's debugfs regmap
  d=$(nvmem_dev) || { echo "no sdam@7100 nvmem device" >&2; return 1; }
  base=$(readlink -f "$d/of_node" 2>/dev/null); base=${base##*@}
  case "$base" in 7100) ;; *) return 1 ;; esac
  spmi=$(readlink -f "$d" 2>/dev/null) || return 1
  spmi=${spmi%/*}; spmi=${spmi%/*}; spmi=${spmi##*/}        # .../spmi-0/0-00/<sdam platform device>/spmi_sdam1 -> 0-00
  case "$spmi" in [0-9]*-[0-9a-f][0-9a-f]) ;; *) return 1 ;; esac
  dbg=$SYS/kernel/debug; mnt=""
  if [ ! -d "$dbg/regmap" ]; then
    [ -n "${PIANO_BOOTFLAG_SYS:-}" ] && return 1               # fixtures never mount
    t=${TMPDIR:-/tmp}; [ -d "$t" ] && [ -w "$t" ] || t=/data/local/tmp
    mnt=$(mktemp -d "$t/piano-bootflag.XXXXXX") || return 1
    mount -t debugfs none "$mnt" 2>/dev/null || { rmdir "$mnt"; echo "bootflag: cannot mount debugfs" >&2; return 1; }
    dbg=$mnt
  fi
  r=$dbg/regmap/$spmi; x=""
  addr=$(printf '%x' $((0x7100 + OFF)))
  if [ -f "$r/data" ] && printf '0x%s\n' "$addr" > "$r/address" && echo 1 > "$r/count"; then
    line=$(head -n 1 "$r/data" 2>/dev/null)
    case "$line" in "$addr: "[0-9a-f][0-9a-f]) x=$((0x${line#"$addr: "})) ;; esac
  fi
  [ -n "$mnt" ] && { umount "$mnt" 2>/dev/null; rmdir "$mnt" 2>/dev/null; }
  is_byte "$x" || return 1
  echo "$x"
}

backend() {  # sysctl | regmap | nvmem: the nvmem backend falls back to the read-only regmap one when its file reads nothing
  case "${PIANO_BOOTFLAG_BACKEND:-}" in sysctl|regmap) echo "$PIANO_BOOTFLAG_BACKEND"; return ;; esac
  if [ -z "${PIANO_BOOTFLAG_NVMEM:-}" ] && ! rd_nvmem > /dev/null 2>&1 && rd_regmap > /dev/null 2>&1; then echo regmap; return; fi
  echo nvmem
}

rd() {
  case "${PIANO_BOOTFLAG_BACKEND:-}" in
    sysctl) x=$(sysctl -n machdep.piano_bootflag) || return 1 ;;
    regmap) x=$(rd_regmap) || return 1 ;;
    *) x=$(rd_nvmem) || return 1 ;;
  esac
  is_byte "$x" || return 1
  echo "$x"
}

reqnum() {
  case "$1" in once-android) echo 1;; once-macos) echo 2;; once-clear) echo 3;; default-android) echo 4;; default-macos) echo 5;;
    reset) echo 6;; once-ubuntu) echo 7;; default-ubuntu) echo 8;; once-windows) echo 9;; default-windows) echo 10;; once-maintenance) echo 11;;
    *) return 1;; esac
}

wrt() {  # $1 decimal (nvmem backend)
  f=$(nvmem) || return 1
  [ -f "$f" ] || return 1   # sysfs nvmem attributes and host fixtures, never block devices
  printf "\\$(printf '%03o' "$1")" | dd of="$f" bs=1 seek=$OFF count=1 conv=notrunc 2>/dev/null
}

dry_run() {
  old=0
  if [ "${1:-}" = --mock-byte ]; then
    old=${2:-}
    if ! is_byte "$old"; then
      echo "bootflag: --mock-byte requires a decimal byte (0 through 255)" >&2
      return 2
    fi
    shift 2
  fi
  if [ "$#" -gt 1 ]; then
    echo "bootflag: expected one dry-run request" >&2
    return 3
  fi
  req=${1:-show}
  if [ "$req" = show ]; then describe "$old"; return 0; fi
  if ! ours "$old"; then
    echo "bootflag: $(describe "$old"); refused" >&2
    return 3
  fi
  if ! new=$(apply "$old" "$req"); then
    reserved "$req" && echo "bootflag: $req is reserved for the Windows picker; refused" >&2 \
      || echo "bootflag: unknown request $req" >&2
    return 3
  fi
  describe "$new"
}

main() {
  if [ "${1:-}" = --dry-run ]; then
    shift
    dry_run "$@"
    return
  fi
  [ "${1:-}" = __apply ] && { apply "$2" "$3"; return; }
  [ "${1:-}" = __ours ] && { ours "$2"; return; }
  if [ "$#" -gt 1 ]; then
    echo "bootflag: expected one request" >&2
    return 3
  fi
  req=${1:-show}
  PIANO_BOOTFLAG_BACKEND=$(backend)
  old=$(rd) || { echo "bootflag: cannot read the flag" >&2; return 2; }
  if [ "$req" = show ]; then describe "$old"; return 0; fi
  if ! new=$(apply "$old" "$req"); then
    if ours "$old"; then
      reserved "$req" && echo "bootflag: $req is reserved for the Windows picker; refused" >&2 \
        || echo "bootflag: unknown request $req" >&2
    else
      echo "bootflag: $(describe "$old"); refused" >&2
    fi
    return 3
  fi
  if [ "$PIANO_BOOTFLAG_BACKEND" = sysctl ]; then   # the kext applies the request under its lock and reads it back
    sysctl -w machdep.piano_bootflag="$(reqnum "$req")" >/dev/null 2>&1 || { echo "bootflag: the kext refused (piano-bootflag-write=1? root?)" >&2; return 4; }
    now=$(rd)
    [ "$now" = "$new" ] || { echo "bootflag: read back $now, want $new" >&2; return 5; }
    describe "$now"; return 0
  fi
  if [ "$PIANO_BOOTFLAG_BACKEND" = regmap ] && [ "$new" -ne "$old" ]; then
    echo "bootflag: this kernel has no SDAM write path (the sdam@7100 nvmem file has size 0, the regmap debugfs is read-only); nothing written" >&2
    return 4
  fi
  if [ "$new" -ne "$old" ]; then
    wrt "$new" || { echo "bootflag: write failed" >&2; return 4; }
    now=$(rd)
    [ "$now" = "$new" ] || { echo "bootflag: read back $now, want $new" >&2; return 5; }
  fi
  describe "$new"
}

main "$@"
