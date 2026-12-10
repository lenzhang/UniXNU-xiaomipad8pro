#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# One entry for an outside build of the piano 27.3 images (skills/install-piano-macos/SKILL.md): every Apple input fetched from
# Apple on this Mac and checked against tooling/repro/pins.json, then the existing build tools in order. Nothing here touches a
# tablet; nothing from the IPSW is ever written outside out/.
#
#   tooling/repro/fetch-and-build.sh [--dry-run | --check] [STEP ...]
#     STEP: host inputs systemos root kernel fd image (default: all, in this order)
#     --dry-run  print every command a run would execute (read-only probes still run: check-host.sh, fetch-ipsw.py --dry-run)
#     --check    run nothing that writes: each step's outputs checked against the pins (no network)
#
#   host      tooling/repro/check-host.sh: Apple silicon, macOS, Xcode, tools (FAIL stops; GAP lines name local-only inputs)
#   inputs    tooling/repro/fetch-ipsw.py: the K114c members, AEA keys from Apple, decrypted images, the KC base (pins at each step);
#             tooling/repro/boot-dtb.py: out/inputs/piano-boot.dtb from the Ubuntu v1.1.0 maintenance image (PIANO_V110 or MAINT_IMG)
#   systemos  tooling/k273/make-systemos.sh (sudo) -> out/inputs/k273/root/systemos.img, then its file-level manifest against the pin
#             (tooling/repro/volume-manifest.py --compare, sudo): the image bytes are not reproducible, the tree is
#   root      tooling/k273/make-root-image.sh -> root.img, root.json, trust bundle, seed; tooling/repro/verify-root.py (pins)
#             needs out/inputs/kernel.macho.trustcache and a Data seed (K273_SEED or out/inputs/scratch-data.img): Known gaps G2, G3
#   kernel    tooling/k273/prepare-k27-tree.sh: the k27 kernel relinked at the 27.3 KC's addresses (verified standalone inputs)
#   fd        tooling/firmware/build-fd.sh: the UEFI FD from the unixnu.lock checkouts (UNIXNU_RESEARCH)
#   image     tooling/k273/build-k273-image.sh -> out/ram (KC, ADT, RAM images), verified by its own checks
#             K273_ROOT_PART and PIANO_* as documented in the image builder
# Environment: SUDO (default sudo; e.g. 'sudo -A' with SUDO_ASKPASS; make-systemos.sh itself calls sudo: run in a Terminal where sudo
# can ask), REMOVE_AEA=1 (delete the AEA archives once decrypted), QUICK=1 (--check: the root image's structure only).
# K273_PINS selects a different pinned 27.3 build. Use a separate K273_INPUTS directory for each build's KC and root outputs.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
MODE=run
case ${1:-} in --dry-run) MODE=dry; shift ;; --check) MODE=check; shift ;; esac
if [ "$#" -eq 0 ]; then set -- host inputs systemos root kernel fd image; fi
I=${K273_INPUTS:-$D/out/inputs/k273}
P=${K273_PINS:-$D/tooling/repro/pins.json}
R=$I/root
. "$D/tooling/k273/root-inputs.sh"
export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$D/out/kernel-build}
export K273_KC=${K273_KC:-$I/kc/kc273-mac17j.bin}
export K27_KC=${K27_KC:-$D/out/inputs/k27/kc27.bin}
read -r -a SUDO_CMD <<< "${SUDO:-sudo}"
PY=(python3 -I)
die() { echo "FAIL: $*" >&2; exit 1; }
say() { echo "== $*"; }
run() {
  if [ "$MODE" = dry ]; then printf 'would run:'; printf ' %q' "$@"; printf '\n'
  else echo "run: $*"; "$@"; fi
}
maint_img() {
  local c
  for c in "${MAINT_IMG:-}" "${PIANO_V110:+$PIANO_V110/release/boot/boot-ram-maintenance.img}"; do
    [ -n "$c" ] && [ -f "$c" ] && { echo "$c"; return 0; }
  done
  return 1
}
for s; do
  case $s in
    host)
      say "host"
      if ! bash tooling/repro/check-host.sh; then
        [ "$MODE" = dry ] || die "check-host.sh reported FAIL"
        echo "(dry run: a real run stops here)"
      fi
      ;;
    inputs)
      say "inputs: the pinned IPSW members from Apple's CDN"
      input_args=(--inputs "$I" --pins "$P")
      if [ "${REMOVE_AEA:-0}" = 1 ]; then input_args+=(--remove-aea); fi
      case $MODE in
        dry) "${PY[@]}" tooling/repro/fetch-ipsw.py --dry-run "${input_args[@]}" ;;
        check) "${PY[@]}" tooling/repro/fetch-ipsw.py --check --inputs "$I" --pins "$P"; "${PY[@]}" tooling/repro/boot-dtb.py --check ;;
        run) "${PY[@]}" tooling/repro/fetch-ipsw.py "${input_args[@]}"
             if [ -f out/inputs/piano-boot.dtb ] && "${PY[@]}" tooling/repro/boot-dtb.py --check > /dev/null; then echo "ok    out/inputs/piano-boot.dtb"
             else MI=$(maint_img) || die "no maintenance image: set PIANO_V110 (the unpacked Ubuntu v1.1.0 release) or MAINT_IMG"
                  "${PY[@]}" tooling/repro/boot-dtb.py "$MI"; fi ;;
      esac
      ;;
    systemos)
      say "systemos: the SystemOS window, then its file-level manifest against the pin"
      k273_root_inputs
      if [ "$MODE" = check ]; then
        [ -f "$R/systemos.img" ] && [ -f "$R/systemos.img.json" ] || die "no $R/systemos.img(.json)"
        echo "the manifest check needs root: ${SUDO_CMD[*]} ${PY[*]} tooling/repro/volume-manifest.py --image $R/systemos.img --compare $P"
        "${SUDO_CMD[@]}" "${PY[@]}" tooling/repro/volume-manifest.py --image "$R/systemos.img" --compare "$P"
      else
        if [ -f "$R/systemos.img" ] && [ -f "$R/systemos.img.json" ]; then echo "kept: $R/systemos.img (remove it and its .json to rebuild)"
        else run mkdir -p "$R"
             run bash tooling/k273/make-systemos.sh "$OS" "$CX" "$APP" "$R/systemos.img" "$SYSTEMOS_SIZE_MIB"; fi
        run "${SUDO_CMD[@]}" "${PY[@]}" tooling/repro/volume-manifest.py --image "$R/systemos.img" --json "$R/systemos.manifest.json" --compare "$P"
      fi
      ;;
    root)
      say "root: the root image (OS + SystemOS windows), trust bundle and seed"
      root_args=("$R" --pins "$P")
      if [ "$MODE" = check ] && [ "${QUICK:-0}" = 1 ]; then root_args+=(--quick); fi
      if [ -f "$R/systemos.manifest.json" ]; then root_args+=(--manifest-json "$R/systemos.manifest.json"); fi
      if [ "$MODE" = check ]; then "${PY[@]}" tooling/repro/verify-root.py "${root_args[@]}"
      else
        [ -f "${K273_BASE_TRUST:-out/inputs/kernel.macho.trustcache}" ] || [ "$MODE" = dry ] || die "no base trust bundle: set K273_BASE_TRUST (Known gap G2)"
        [ -n "${K273_SEED:-}" ] || [ -f out/inputs/scratch-data.img ] || [ "$MODE" = dry ] || die "no Data seed: K273_SEED or out/inputs/scratch-data.img (Known gap G3)"
        run bash tooling/k273/make-root-image.sh "$R"
        run "${PY[@]}" tooling/repro/verify-root.py "${root_args[@]}"
      fi
      ;;
    kernel)
      say "kernel: the k27 kernel relinked at the 27.3 collection's addresses"
      if [ "$MODE" = check ]; then
        K=${K273_KERNEL:-$(bash tooling/k273/prepare-k27-tree.sh --kernel-path)}
        [ -f "$K" ] || die "no standalone relinked kernel at $K"
        shasum -a 256 "$K"
      else
        run "${PY[@]}" tooling/repro/k27-inputs.py fetch-k27 "$K27_KC"
        if [ -z "${K27_REFERENCE_KERNEL:-}" ]; then
          if [ "$MODE" = dry ]; then
            run bash tooling/ci/k27-kernel.sh
          else
            K27_REFERENCE_KERNEL=$(bash tooling/ci/k27-kernel.sh)
            export K27_REFERENCE_KERNEL K27_REFERENCE_KERNEL_SHA256
            K27_REFERENCE_KERNEL_SHA256=$(shasum -a 256 "$K27_REFERENCE_KERNEL" | cut -d' ' -f1)
          fi
        fi
        run bash tooling/k273/prepare-k27-tree.sh
      fi
      ;;
    fd)
      say "fd: the UEFI firmware volume"
      if [ "$MODE" = check ]; then
        F=out/fd/piano-uefi-A-bundled.fd
        [ -f "$F" ] && [ -f "$F.ram-payload-first" ] \
          && [ "$(cat "$F.ram-payload-first")" = "$(shasum -a 256 "$F" | cut -c1-64)" ] || die "no stamped $F"
        echo "ok    $F (ram-payload-first stamp matches)"
      else run bash tooling/firmware/build-fd.sh; fi
      ;;
    image)
      say "image: KC, ADT and the RAM images in out/ram"
      if [ "$MODE" = check ]; then
        [ -f out/ram/build-A-bundled.json ] || die "no out/ram/build-A-bundled.json"
        image_args=(out/ram/build-A-bundled.json)
        if [ "$P" != "$D/tooling/repro/pins.json" ]; then image_args+=(--root-record "$R/root.json"); fi
        if [ "${PIANO_DESKTOP_USERLAND:-1}" = 1 ]; then image_args+=(--desktop-stage out/k27/desktop-userland); fi
        "${PY[@]}" tooling/bootimg/verify-ram-images.py "${image_args[@]}"
      else
        image_env=(K273_ROOT=k273)
        if [ -n "${K273_ROOT_PART:-}" ]; then image_env+=(K273_ROOT_PART="$K273_ROOT_PART"); fi
        run env "${image_env[@]}" PIANO_GPU="${PIANO_GPU:-2}" \
          PIANO_DATA_PERSIST=0 PIANO_RESET_AFTER="${PIANO_RESET_AFTER:-900}" bash tooling/k273/build-k273-image.sh
      fi
      ;;
    *) die "unknown step $s (host inputs systemos root kernel fd image)" ;;
  esac
done
if [ "$MODE" = dry ]; then echo "dry run: nothing was fetched, built or written"; else echo "PASS: $*"; fi
