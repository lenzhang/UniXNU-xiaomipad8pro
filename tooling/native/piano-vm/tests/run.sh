#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU-piano contributors. All rights reserved.
# piano-vm's host tests: run.sh OUT. The devices against a hostile guest, and the guest's device tree through dtc.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?output directory}
mkdir -p "$out"
flags=(-std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I "$here/..")
"${CC:-cc}" "${flags[@]}" "$here/virtio_host.c" -o "$out/virtio_host"
"${CC:-cc}" "${flags[@]}" "$here/devices_host.c" -o "$out/devices_host"
"$out/virtio_host" "$out/guest.dtb"
"$out/devices_host"
if [ -n "$(type -P dtc)" ]; then
  dtc -q -I dtb -O dts -o "$out/guest.dts" "$out/guest.dtb"
  grep -q 'gunyah-vm-config' "$out/guest.dts"
else
  echo 'piano-vm: no dtc: the guest device tree is not checked' >&2
fi
echo 'piano-vm host tests: passed'
