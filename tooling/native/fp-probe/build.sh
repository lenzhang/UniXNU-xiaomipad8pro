#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
# Build fp-probe, fp-gfpia and their two modules for the installer environment into out/fp-probe (ignored by git), after the host tests.
# All are Linux/arm64: they are built where BUILD_SHELL runs a command, an Ubuntu 24.04 arm64 system like the image's own (gcc 13.3,
# glibc 2.39), for example a throwaway Lima instance:
#   limactl start --name=w448 --mount-none --containerd=none template:ubuntu-24.04
#   limactl shell w448 sudo apt-get install -y gcc make flex bison bc libssl-dev libelf-dev dwarves kmod
#   BUILD_SHELL="limactl shell --workdir / w448" KERNEL_TREE=k KERNEL_IMAGE=.../Image tooling/native/fp-probe/build.sh
# KERNEL_TREE: there, relative to its home directory, the Linux port's kernel source with the image's own .config and
#   `make LOCALVERSION= olddefconfig modules_prepare` done. The kernel has no MODVERSIONS, so check-abi.sh compares the structures
#   the modules use with the type data inside KERNEL_IMAGE (the installer image's Image), and refuses a difference.
# PIANO_LINUX_PORT: the xiaomipad-8pro-mainline checkout (default beside this repository), whose device/keyboard/auth has the
#   headers and static libraries piano-keyboard-auth is built with. Nothing of it is copied into this repository.
# PIANO_FPAPP, PIANO_GFPIA, PIANO_GF_HAL: joined images and libgf_hal.so for the tests that run the stock command handlers (optional;
#   they stay outside the repository).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd); REPO=$(cd "$HERE/../../.." && pwd); OUT=$REPO/out/fp-probe
: "${BUILD_SHELL:?}" "${KERNEL_TREE:?}" "${KERNEL_IMAGE:?}"
PORT=${PIANO_LINUX_PORT:-$REPO/../xiaomipad-8pro-mainline}; AUTH=$PORT/device/keyboard/auth
[ -f "$AUTH/lib/libminkadaptor.a" ] || { echo "Error: no $AUTH/lib; set PIANO_LINUX_PORT" >&2; exit 1; }
"$HERE/tests/run.sh"
mkdir -p "$OUT"
W=fp-probe-build
there() { $BUILD_SHELL sh -c "$1"; }
COPYFILE_DISABLE=1 tar --no-xattrs -C "$HERE" -cf - fp-probe.c fp-gfpia.c fp_message.h gf_message.h board.h listeners.h l9 mem check-abi.sh tests/{fake_board.h,flow.c,flow_gfpia.c} | there "rm -rf ~/$W && mkdir ~/$W && tar -xf - -C ~/$W"
COPYFILE_DISABLE=1 tar --no-xattrs -C "$AUTH" -cf - generated include lib minkipc/libminkadaptor/include minkipc/listeners | there "mkdir ~/$W/auth && tar -xf - -C ~/$W/auth"
there "cat >~/$W/Image" <"$KERNEL_IMAGE"
there "set -e; cd ~/$W
flags='-std=gnu11 -Wall -Wextra -Wno-unused-parameter -Werror -Iauth/generated -Iauth/include -Iauth/minkipc/libminkadaptor/include'
listeners='-Iauth/minkipc/listeners/listenercbo/include -Iauth/minkipc/listeners/librpmbservice'
sanitized='-O1 -g -fsanitize=address,undefined'
export ASAN_OPTIONS=detect_leaks=0
(gcc \$flags \$sanitized -o flow tests/flow.c && timeout 60 ./flow) >flow.log 2>&1 & probe=\$!
ram=\$(mktemp -d /dev/shm/fp.XXXXXX)
(gcc \$flags \$listeners \$sanitized -o flow_gfpia tests/flow_gfpia.c && timeout 100 ./flow_gfpia \$ram) >flow_gfpia.log 2>&1 & gfpia=\$!
make -s -C ~/$KERNEL_TREE M=\$PWD/l9 ARCH=arm64 LOCALVERSION= KBUILD_MODPOST_WARN=1 modules >l9.log 2>&1 & l9=\$!
make -s -C ~/$KERNEL_TREE M=\$PWD/mem ARCH=arm64 LOCALVERSION= KBUILD_MODPOST_WARN=1 modules >mem.log 2>&1 & mem=\$!
bad=0
wait \$probe || bad=1; cat flow.log
wait \$gfpia || bad=1; cat flow_gfpia.log; rm -rf \$ram
wait \$l9 || { bad=1; cat l9.log; }
wait \$mem || { bad=1; cat mem.log; }
[ \$bad = 0 ]
link='-Lauth/lib -lminkadaptor -lqcomtee -lqcbor'
gcc \$flags -O2 -pthread -ffile-prefix-map=\$PWD=. -o fp-probe fp-probe.c \$link
# The port's listener object and its RPMB code, which refuses write frames by itself. They are Qualcomm's, with warnings of their own.
port='auth/minkipc/listeners/listenercbo/src/CListenerCBO.c'
for f in rpmb rpmb_ufs rpmb_emmc rpmb_logging; do port=\"\$port auth/minkipc/listeners/librpmbservice/\$f.c\"; done
grep -q 'RPMB mutation blocked' auth/minkipc/listeners/librpmbservice/rpmb_ufs.c
for f in \$port; do gcc -std=gnu11 -O2 -w -D_GNU_SOURCE -Iauth/generated -Iauth/include -Iauth/minkipc/libminkadaptor/include \$listeners -Iauth/minkipc/listeners/listenercbo/src -ffile-prefix-map=\$PWD=. -c -o port-\$(basename \$f .c).o \$f; done
gcc \$flags \$listeners -O2 -pthread -ffile-prefix-map=\$PWD=. -o fp-gfpia fp-gfpia.c port-*.o \$link
strip fp-probe fp-gfpia
sh check-abi.sh Image l9/piano_fp_l9.ko module platform_device device device_node tcs_cmd
sh check-abi.sh Image mem/piano_fp_mem.ko module platform_device device tee_context tee_device tee_shm tee_shm_pool tee_shm_pool_ops tee_ioctl_version_data
strip --strip-debug l9/piano_fp_l9.ko mem/piano_fp_mem.ko
modinfo -F vermagic mem/piano_fp_mem.ko | cut -d' ' -f1 >kernel-release"
for f in fp-probe fp-gfpia l9/piano_fp_l9.ko mem/piano_fp_mem.ko kernel-release; do there "cat ~/$W/$f" >"$OUT/$(basename $f)"; done
cp "$HERE"/{fp_message.h,gf_message.h,on_tablet.py,gfpia_on_tablet.py} "$OUT/"
chmod +x "$OUT/fp-probe" "$OUT/fp-gfpia"
(cd "$OUT" && shasum -a 256 fp-probe fp-gfpia piano_fp_l9.ko piano_fp_mem.ko && cat kernel-release)
