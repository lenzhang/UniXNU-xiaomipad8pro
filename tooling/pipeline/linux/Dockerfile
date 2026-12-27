# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 yzddMr6
# Origin: yzddmr6/onepluspad-2pro-macos tools/build-support/Dockerfile at 8ba1bacd, changed 2026-12-27: only what the kernel, the
# kexts, their host tests and the collection use (no EDK II, GCC cross compiler, Rust, signer or image tools), and our apple-tool.
#
# The build machine of tooling/pipeline/build-linux: Ubuntu 26.04 from a fixed archive snapshot, LLVM 21 and Apple's open-source
# linker and tools (cctools-port ld64-957.1, bootstrap_cmds mig). Nothing in it comes from Xcode, an SDK or a KDK.

FROM ubuntu@sha256:c098726dd9b9733f3e885f8de0ef375206a311b0a317eadc40d347b1115fb944
ARG SNAPSHOT=20261119T000000Z
# The image has no CA certificates yet; apt checks the archive's signatures either way.
RUN sed -i "s#http://archive.ubuntu.com/ubuntu/#https://snapshot.ubuntu.com/ubuntu/${SNAPSHOT}/#; s#http://security.ubuntu.com/ubuntu/#https://snapshot.ubuntu.com/ubuntu/${SNAPSHOT}/#" /etc/apt/sources.list.d/ubuntu.sources \
 && printf 'Package: *\nPin: origin snapshot.ubuntu.com\nPin-Priority: 1001\n' >/etc/apt/preferences.d/snapshot \
 && apt-get -o Acquire::https::Verify-Peer=false update -qq \
 && DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::https::Verify-Peer=false install -y -qq --no-install-recommends ca-certificates >/dev/null \
 && DEBIAN_FRONTEND=noninteractive apt-get dist-upgrade -y -qq --allow-downgrades >/dev/null \
 && rm -f /etc/apt/preferences.d/snapshot \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    autoconf automake bison build-essential ccache clang-21 cmake device-tree-compiler ffmpeg file flex git libbsd-dev \
    libc++-21-dev libc++abi-21-dev libclang-rt-21-dev libssl-dev libtool llvm-21 llvm-21-dev lld-21 m4 mtools ninja-build patch pax perl pkg-config \
    python3 rsync tcsh unifdef uuid-dev xz-utils zlib1g-dev >/dev/null \
 && rm -rf /var/lib/apt/lists/*

# Apple's open-source linker and tools as the sister project built them (its image erhai-macos-build:72bd104aabefd5bd, from the commits in
# its tools/build-support/Dockerfile: cctools-port 7c795a05, apple-libtapi 2a570547, apple-libdispatch 75d416fb, bootstrap_cmds f337e600).
COPY --from=ghcr.io/yzddmr6/erhai-macos-build@sha256:2a4526bd0a841e978948070e511d7506f9031d7107f6970debba4d3dd3dc6c2a /opt/apple-toolchain /opt/apple-toolchain
RUN echo /opt/apple-toolchain/lib >/etc/ld.so.conf.d/apple-toolchain.conf && ldconfig
# /opt/cross/bin comes first in PATH: Apple's tool names, and the names our scripts read Mach-O files with. The C compiler of the
# host tests is the same clang; it stays a plain Linux compiler unless a command names an Apple target.
COPY apple-tool xnu-linux.mk cc_kext.c /opt/cross/src/
COPY include/ /opt/cross/include/
RUN set -eu; mkdir -p /opt/cross/bin /opt/cross/lib /opt/cross/sed; cd /opt/cross; chmod -R a+rX include; \
    install -m755 src/apple-tool bin/apple-tool; install -m644 src/xnu-linux.mk .; \
    for name in clang clang++ xcrun xcodebuild iig plutil ditto; do ln bin/apple-tool bin/$name; done; \
    ln -s clang bin/cc; ln -s clang++ bin/c++; \
    for name in strip lipo otool; do ln -s /opt/apple-toolchain/bin/aarch64-apple-darwin-$name bin/$name; done; \
    ln -s /usr/lib/llvm-21/bin/llvm-nm bin/nm; ln -s /usr/lib/llvm-21/bin/llvm-dwarfdump bin/dwarfdump; \
    for tool in /usr/lib/llvm-21/bin/llvm-*; do ln -s "$tool" bin/; done; \
    ln -s /usr/bin/sed sed/sed; \
    bin/clang -target arm64e-apple-ios26.0 -mkernel -ffreestanding -O2 -Wall -Werror -c src/cc_kext.c -o lib/cc_kext.o; \
    /opt/apple-toolchain/bin/aarch64-apple-darwin-libtool -static -D -o lib/libcc_kext.a lib/cc_kext.o
# On Linux clang's address sanitizer also looks for leaks at exit; on a Mac it does not, and the host tests were written there.
ENV PATH=/opt/cross/bin:/opt/apple-toolchain/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LANG=C.UTF-8 CC=clang CXX=clang++ LLVM_BIN=/opt/cross/bin LLVM_AS=/opt/cross/bin/llvm-as LLVM_NM=/opt/cross/bin/llvm-nm \
    K27_GNU_SED_BIN=/opt/cross/sed DEVELOPER_DIR=/sdk GUNYAH_LINUX=1 GUNYAH_LINUX_MAKEFILE=/opt/cross/xnu-linux.mk ASAN_OPTIONS=detect_leaks=0
