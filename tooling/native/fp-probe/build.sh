#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Build fp-probe and its supply module for the installer environment into out/fp-probe (ignored by git), after the host tests.
# Both are Linux/arm64: they are built where BUILD_SHELL runs a command, an Ubuntu 24.04 arm64 system like the image's own (gcc 13.3,
# glibc 2.39), for example a throwaway Lima instance:
#   limactl start --name=w448 --mount-none --containerd=none template:ubuntu-24.04
#   limactl shell w448 sudo apt-get install -y gcc make flex bison bc libssl-dev libelf-dev dwarves kmod
#   BUILD_SHELL="limactl shell --workdir / w448" KERNEL_TREE=k KERNEL_IMAGE=.../Image tooling/native/fp-probe/build.sh
# KERNEL_TREE: there, relative to its home directory, the Linux port's kernel source with the image's own .config and
#   `make LOCALVERSION= olddefconfig modules_prepare` done. The kernel has no MODVERSIONS, so check-abi.sh compares the structures
#   the module uses with the type data inside KERNEL_IMAGE (the installer image's Image), and refuses a difference.
# PIANO_LINUX_PORT: the xiaomipad-8pro-mainline checkout (default beside this repository), whose device/keyboard/auth has the
#   headers and static libraries piano-keyboard-auth is built with. Nothing of it is copied into this repository.
# PIANO_FPAPP: a joined fpapp image for the test that runs its command handler (optional; it stays outside the repository).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd); OUT=$REPO/out/fp-probe
: "${BUILD_SHELL:?}" "${KERNEL_TREE:?}" "${KERNEL_IMAGE:?}"
PORT=${PIANO_LINUX_PORT:-$REPO/../xiaomipad-8pro-mainline}; AUTH=$PORT/device/keyboard/auth
[ -f "$AUTH/lib/libminkadaptor.a" ] || { echo "Error: no $AUTH/lib; set PIANO_LINUX_PORT" >&2; exit 1; }
"$HERE/tests/run.sh"
mkdir -p "$OUT"
W=fp-probe-build
there() { $BUILD_SHELL sh -c "$1"; }
COPYFILE_DISABLE=1 tar --no-xattrs -C "$HERE" -cf - fp-probe.c fp_message.h board.h l9 check-abi.sh tests/{fake_board.h,flow.c} | there "rm -rf ~/$W && mkdir ~/$W && tar -xf - -C ~/$W"
COPYFILE_DISABLE=1 tar --no-xattrs -C "$AUTH" -cf - generated include lib minkipc/libminkadaptor/include | there "mkdir ~/$W/auth && tar -xf - -C ~/$W/auth"
there "cat >~/$W/Image" <"$KERNEL_IMAGE"
there "set -e; cd ~/$W
flags='-std=gnu11 -Wall -Wextra -Wno-unused-parameter -Werror -Iauth/generated -Iauth/include -Iauth/minkipc/libminkadaptor/include'
gcc \$flags -O1 -g -fsanitize=address,undefined -o flow tests/flow.c
ASAN_OPTIONS=detect_leaks=0 timeout 60 ./flow
gcc \$flags -O2 -pthread -ffile-prefix-map=\$PWD=. -o fp-probe fp-probe.c -Lauth/lib -lminkadaptor -lqcomtee -lqcbor
strip fp-probe
make -s -C ~/$KERNEL_TREE M=\$PWD/l9 ARCH=arm64 LOCALVERSION= KBUILD_MODPOST_WARN=1 modules 2>modpost.log || { cat modpost.log; exit 1; }
sh check-abi.sh Image l9/piano_fp_l9.ko
strip --strip-debug l9/piano_fp_l9.ko
modinfo -F vermagic l9/piano_fp_l9.ko | cut -d' ' -f1 >kernel-release"
for f in fp-probe l9/piano_fp_l9.ko kernel-release; do there "cat ~/$W/$f" >"$OUT/$(basename $f)"; done
cp "$HERE/fp_message.h" "$HERE/on_tablet.py" "$OUT/"
chmod +x "$OUT/fp-probe"
(cd "$OUT" && shasum -a 256 fp-probe piano_fp_l9.ko && cat kernel-release)
