#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The release's assets around the built binaries (release.yml): the recipes, the install skill, the FD's hash, notes and one
# SHA-256 manifest over everything. Run from the tagged checkout.
#
#   tooling/ci/release-assets.sh ASSETS FD_HASH_DIR
#   ASSETS holds build.yml's kernel-kexts artifact (kernel-k27-native.macho, kernel-k273-native.macho, piano-kexts.tar.gz,
#   SHA256SUMS, BUILD-INFO.txt) and its maint-release artifact, the set a tablet installs macOS from (docs/maintenance-release.md).
#   That set goes in whole, and only through its own gate. ALLOW_NO_INSTALLER=1 lets a release go without it, ALLOW_NO_SKILL=1
#   without skills/install-piano-macos (each is refused otherwise).
set -euo pipefail
A=${1:?ASSETS}; F=${2:?FD_HASH_DIR}
TAG=${TAG:-$(git describe --tags --exact-match 2>/dev/null || git rev-parse --short HEAD)}
die() { echo "$*" >&2; exit 1; }
binaries=(kernel-k27-native.macho kernel-k273-native.macho piano-kexts.tar.gz)
maintenance=(installer.img PREBUILT-SHA256SUMS prebuilt-manifest.json piano-prebuilt-kernel.tar.zst piano-prebuilt-kexts.tar.zst
  piano-prebuilt-setup.tar.zst piano-prebuilt-userland.tar.zst)
for f in "${binaries[@]}" BUILD-INFO.txt; do
  [ -f "$A/$f" ] || { echo "no $A/$f (build.yml's kernel-kexts artifact)" >&2; exit 1; }
done
# The upload step takes the whole assets directory. Admit the build inputs and the outputs of an earlier run.
previous_packs=()
launchers=()
host_bundles=()
shopt -s dotglob
for f in "$A"/*; do
  [ -f "$f" ] && [ ! -L "$f" ] || die "not a regular release asset: ${f##*/}"
  case ${f##*/} in
    kernel-k27-native.macho|kernel-k273-native.macho|piano-kexts.tar.gz|BUILD-INFO.txt|SHA256SUMS|BUILD-SHA256SUMS|\
      piano-recipes.tar.gz|install-piano-macos-skill.tar.gz|FD-SHA256.txt|RELEASE-NOTES.md|HOST-BUNDLES-SHA256SUMS|\
      installer.img|PREBUILT-SHA256SUMS|prebuilt-manifest.json|piano-prebuilt-kernel.tar.zst|piano-prebuilt-kexts.tar.zst|\
      piano-prebuilt-setup.tar.zst|piano-prebuilt-userland.tar.zst) ;;
    install.sh|install.cmd)
      launchers+=("${f##*/}") ;;
    UniXNU-piano-*-windows.zip|UniXNU-piano-*-macos.zip|UniXNU-piano-*-linux.zip)
      host_bundles+=("${f##*/}") ;;
    directmetal-*.tar.gz|directinfer-*.tar.gz|directmetal.manifest.json|directinfer.manifest.json)
      previous_packs+=("${f##*/}") ;;
    *) die "unexpected release asset: ${f##*/}" ;;
  esac
done
shopt -u dotglob
build_sums=SHA256SUMS
[ ! -f "$A/BUILD-SHA256SUMS" ] || build_sums=BUILD-SHA256SUMS
[ -f "$A/$build_sums" ] || die "no $build_sums (build.yml's kernel-kexts artifact)"
skill=skills/install-piano-macos
has_skill=0
if [ "$(git cat-file -t "HEAD:$skill" 2>/dev/null)" = tree ]; then
  has_skill=1
elif [ "${ALLOW_NO_SKILL:-0}" != 1 ]; then
  die "skills/install-piano-macos is not in $TAG: a release without the install skill is refused (ALLOW_NO_SKILL=1 to override)"
fi

have=()
for f in "${maintenance[@]}"; do [ ! -f "$A/$f" ] || have+=("$f"); done
if [ "${#have[@]}" -gt 0 ]; then
  [ "${#have[@]}" = "${#maintenance[@]}" ] || die "the maintenance release is not whole: only ${have[*]}"
  set_dir=$(mktemp -d)
  trap 'rm -rf -- "$set_dir"' EXIT
  for f in "${maintenance[@]}"; do ln -s -- "$(cd -- "$A" && pwd)/$f" "$set_dir/$f"; done
  python3 -B "$(dirname "$0")/../release/pack-maint-release.py" check --dist "$set_dir" >/dev/null || die "the maintenance release did not pass its gate"
elif [ "${ALLOW_NO_INSTALLER:-0}" != 1 ]; then
  die "no installer.img and archives (build.yml's maint-release artifact): a release a tablet cannot install from is refused (ALLOW_NO_INSTALLER=1 to override)"
fi

# Require a checksum for each binary before asking shasum to read any of the named files.
python3 - "$A" "$build_sums" "${binaries[@]}" <<'PY'
import re
import struct
import sys
from pathlib import Path

assets = Path(sys.argv[1])
manifest, *binaries = sys.argv[2:]
entries = []
for line in (assets / manifest).read_bytes().splitlines():
    match = re.fullmatch(rb'[0-9a-fA-F]{64} [ *](.+)', line)
    if not match:
        sys.exit(f'{manifest}: invalid build checksum line')
    entries.append(match[1])
if sorted(entries) != sorted(name.encode() for name in binaries):
    sys.exit(f'{manifest}: expected one checksum for each kernel and the kext archive')

for name in binaries[:2]:
    with (assets / name).open('rb') as f:
        header = f.read(32)
    if len(header) != 32:
        sys.exit(f'{name}: truncated Mach-O header')
    magic, _, _, filetype = struct.unpack_from('<IiiI', header)
    if magic != 0xfeedfacf or filetype != 2:
        sys.exit(f'{name}: not a kernel Mach-O (filetype {filetype})')
PY
( cd -- "$A" && shasum -a 256 -c "$build_sums" )

stage=$(mktemp -d "$A/.release-assets.XXXXXX")
trap 'rm -rf -- "$stage" ${set_dir:+"$set_dir"}' EXIT
cp -- "$A/$build_sums" "$stage/BUILD-SHA256SUMS"
# Keep the upstream archive and manifest digests intact.
packs=()
if [ "${INCLUDE_ENHANCEMENT_PACKS:-0}" = 1 ]; then
  python3 -B "$(dirname "$0")/../build/fetch-enhancement-packs.py" --dist "$stage"
  for f in "$stage"/direct*.tar.gz "$stage"/direct*.manifest.json; do packs+=("${f##*/}"); done
fi
for f in ${previous_packs[@]+"${previous_packs[@]}"}; do
  [ -f "$stage/$f" ] || die "unexpected release asset: $f"
done
# Take recipes and the skill from the release commit so local files and edits stay out of the archives.
git archive --format=tar.gz -o "$stage/piano-recipes.tar.gz" HEAD -- \
  unixnu.lock feeds.toml board.toml patches configs tooling package firmware dts scripts docs
# The install skill (skills/install-piano-macos): the user side builds the root image and the kernel collection with it.
if [ "$has_skill" = 1 ]; then
  git archive --format=tar.gz -o "$stage/install-piano-macos-skill.tar.gz" HEAD -- "$skill"
fi
[ -f "$F/fd.sha256" ] && cp -- "$F/fd.sha256" "$stage/FD-SHA256.txt"
{
  echo "# UniXNU-piano $TAG"
  echo
  echo "Built by GitHub Actions on hosted runners from the tagged commit; qualified on the tablet before tagging."
  echo
  if [ "${#have[@]}" -gt 0 ]; then
    echo "To install macOS on a tablet, start \`installer.img\` with \`fastboot boot installer.img\`: the tablet fetches the other files it needs."
    echo
  fi
  echo "| Asset | What |"
  echo "| --- | --- |"
  echo "| \`kernel-k27-native.macho\` | the k27 native kernel (xnu-12377.121.6 + SHA-256-pinned baseline + patches/k27), built from source |"
  echo "| \`kernel-k273-native.macho\` | the same kernel relinked at the macOS 27.3 collection's addresses (+ patches/k273, patches/k27 past 0066) |"
  echo "| \`piano-kexts.tar.gz\` | our native kexts' objects and descriptors (the kernel collection is linked on your side) |"
  echo "| \`piano-recipes.tar.gz\` | the pins, patches and build scripts these were built from |"
  [ -f "$stage/install-piano-macos-skill.tar.gz" ] && echo "| \`install-piano-macos-skill.tar.gz\` | the install skill: builds the root image and the kernel collection from your own IPSW and installs |"
  [ -f "$stage/FD-SHA256.txt" ] && echo "| \`FD-SHA256.txt\` | the SHA-256 of the FD the CI built from this tag, for reference only: FD builds are not bit-reproducible (EDK II timestamps), so a local build differs (the FD itself is built on your side) |"
  if [ "${#have[@]}" -gt 0 ]; then
    echo "| \`installer.img\` | Maintenance Linux, which installs and updates macOS on the tablet itself |"
    echo "| \`piano-prebuilt-*.tar.zst\` | what it installs besides Apple's files: the kernel, the kext objects, our userland, and the selector, UEFI recipe and device tree |"
    echo "| \`prebuilt-manifest.json\`, \`PREBUILT-SHA256SUMS\` | what it checks them against |"
  fi
  if [ "${#launchers[@]}" -gt 0 ]; then
    echo "| \`install.sh\`, \`install.cmd\` | host preflight launchers (checks fastboot, SHA-256, piano, unlock, slot A) before \`fastboot boot installer.img\` |"
  fi
  if [ "${#host_bundles[@]}" -gt 0 ]; then
    echo "| \`UniXNU-piano-*-{windows,macos,linux}.zip\` | all-in-one host starter bundles carrying \`installer.img\`, the OS launcher and pre-cached GitHub dependencies |"
  fi
  for f in ${packs[@]+"${packs[@]}"}; do echo "| \`$f\` | standalone userland pack or manifest (docs/directmetal-directinfer.md) |"; done
  echo "| \`SHA256SUMS\` | every asset's SHA-256 |"
  echo
  echo "No Apple software is in these assets: the kernelcache and the Kernel Debug Kit headers the build read were deleted on the runner."
  [ "${#have[@]}" = 0 ] || echo "No firmware of the vendor's is either: the tablet takes it from its own Android."
  echo
  sed 's/^/    /' "$A/BUILD-INFO.txt"
} > "$stage/RELEASE-NOTES.md"
outputs=(BUILD-SHA256SUMS BUILD-INFO.txt RELEASE-NOTES.md "${binaries[@]}" piano-recipes.tar.gz ${have[@]+"${have[@]}"} ${launchers[@]+"${launchers[@]}"} ${host_bundles[@]+"${host_bundles[@]}"})
if [ "${#packs[@]}" -gt 0 ]; then outputs+=("${packs[@]}"); fi
for f in FD-SHA256.txt install-piano-macos-skill.tar.gz; do
  if [ -f "$stage/$f" ]; then outputs+=("$f"); else rm -f -- "$A/$f"; fi
done
mv -- "$stage"/* "$A/"
( cd -- "$A" && shasum -a 256 "${outputs[@]}" ) > "$stage/SHA256SUMS"
mv -- "$stage/SHA256SUMS" "$A/SHA256SUMS"
cat -- "$A/SHA256SUMS"
