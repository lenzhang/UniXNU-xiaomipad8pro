#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# pad-rollback.sh PAD KIT OUT: put the pad back on what KIT was installed over, by the kit's own rollback set: the EFI volume and boot_a
# through its chain, then the userland. Exit 0: the pad runs its earlier kernel and userland, with a desktop. Else it needs a look.
set -uo pipefail
PAD=${1:?usage: pad-rollback.sh PAD KIT OUT}; KIT=${2:?}; OUT=${3:?}
mkdir -p "$OUT"
source "$(dirname "$0")/pad.sh"
die() { echo "ROLLBACK RED: $*"; exit 1; }
said() { python3 -I -c 'import functools,json,sys; print(functools.reduce(lambda d, k: d[k], sys.argv[2].split("."), json.load(open(sys.argv[1]))))' "$KIT/manifest.json" "$1"; }
OLD=$(said installed_predecessor.kernel.uuid) && WANT=$(said installed_predecessor.stage_sums_sha256) || die 'the kit does not name what it was installed over'
INST=$(echo "$KIT"/inst-*); CHAIN=${PIPE_CHAIN:-$(echo "$INST"/chain-*-"$PAD".sh)}; SET=$INST/rollback-userland/$PAD

to_fastboot rollback || die 'the bootloader was not reached'
/bin/bash "$CHAIN" rollback > "$OUT/chain.out" 2>&1 || die "the kit's chain: $(tail -2 "$OUT/chain.out" | tr '\n' ' ')"
from_disk "$OLD" || die "written, but the pad does not answer on kernel $OLD"
if [[ $(stage) != "$WANT" ]]; then
    spool=$(U 'umask 077; mktemp -d /private/tmp/piano-ul-s36p92.XXXXXXXX' | word)
    [[ $spool =~ ^/private/tmp/piano-ul-s36p92\.[[:alnum:]]{8}$ ]] || die 'kernel back; no folder for the userland on the pad'
    load=$OUT/userland; mkdir -p "$load/rollback"
    cp -c "$INST/pad-side/revert-userland-kit.sh" "$load/"
    cp -c "$SET"/{apply-update.sh,install-rollback.sh,userland-update.tar} "$load/rollback/"
    (cd "$load" && shasum -a 256 revert-userland-kit.sh rollback/* > SHA256SUMS)
    tar -cf - -C "$load" . | timeout 300 "$PIPE_PSSH" "$PAD" "tar -xpf - -C '$spool' && cd '$spool' && shasum -a 256 -c SHA256SUMS" > "$OUT/spool.txt" 2>&1 || die 'kernel back; the userland did not reach the pad'
    T=1200 R "/bin/sh $spool/revert-userland-kit.sh $spool/rollback" > "$OUT/userland.txt" 2>&1
    for i in $(seq "$(tries 60)"); do [[ $(stage) == "$WANT" ]] && break; nap 5; done
    [[ $(stage) == "$WANT" ]] || die 'kernel back; the userland is not'
    boot=$(session); R '/bin/sync; /sbin/shutdown -r now' >/dev/null 2>&1
    for i in $(seq "$(tries 80)"); do now=$(session); [[ -n $now && $now != "$boot" ]] && break; nap 5; done
fi
login rollback
[[ $(kernel) == "$OLD" && $(stage) == "$WANT" ]] && has_desktop || die "kernel $(kernel), desktop $(desktop)"
echo "ROLLBACK PASS: kernel $OLD, its userland and a desktop"
