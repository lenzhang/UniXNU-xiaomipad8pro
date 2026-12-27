#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d ./tensor.XXXXXXXX)
trap 'rm -rf "$tmp"' EXIT
nice -n 19 clang++ -std=c++20 -fobjc-arc -mmacosx-version-min=27.0 -Wno-protocol -Wno-incomplete-implementation \
    -Wno-objc-protocol-property-synthesis -Wno-objc-protocol-method-implementation -Wno-deprecated-declarations \
    -I.. -I../../c179/direct tensors.mm -framework Foundation -framework Metal -o "$tmp/test"
nice -n 19 "$tmp/test"
