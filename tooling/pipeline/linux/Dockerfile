# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 yzddMr6
# Origin: yzddmr6/onepluspad-2pro-macos tools/build-support/Dockerfile at 8ba1bacd, changed 2026-12-27: only what the kernel, the
# kexts, their host tests and the collection use (no EDK II, GCC cross compiler, Rust, signer or image tools), and our apple-tool.
#
# The build machine of tooling/pipeline/build-linux, for x86_64 and arm64 alike: Ubuntu 26.04 from a fixed archive snapshot, LLVM 21, and
# Apple's open-source linker and tools built here from source. Nothing in it comes from Xcode, an SDK or a KDK, and no step fetches a
# program for one processor.

# The digest is the list of all architectures, not one image.
FROM ubuntu@sha256:a8417def3fc37c2d8cf513fe69ef871d415a45a27847779fae461c5047710edd AS base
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

# Apple's open-source linker and tools, from the sister project's commits: libtapi, libdispatch, cctools-port (ld64-957.1) and mig.
# cctools-dev has the headers and libraries that XNU's own build tools use (xnu-linux.mk).
FROM base AS toolchain
ARG LIBTAPI=2a5705470a92691520fa2ff589482ea6c4039740
ARG LIBDISPATCH=75d416fbffb9ef05e94559d193917ffb007c6f0d
ARG CCTOOLS=7c795a0577400813459beed403ac1399197cd9a5
ARG BOOTSTRAP_CMDS=f337e600741638896fb6056ce87c6479f74b89a3
ENV PREFIX=/opt/apple-toolchain CC=/usr/lib/llvm-21/bin/clang CXX=/usr/lib/llvm-21/bin/clang++
RUN printf '%s\n' '#!/bin/sh' 'set -e; git init -q "$1"; git -C "$1" fetch -q --depth 1 "https://github.com/$2.git" "$3"; git -C "$1" checkout -q FETCH_HEAD' \
      >/usr/local/bin/fetch && chmod 755 /usr/local/bin/fetch
RUN set -eu; fetch /src tpoechtrager/apple-libtapi "$LIBTAPI"; \
    cmake -G Ninja -S /src/src/llvm -B /build -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
      -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_TARGETS_TO_BUILD=AArch64 \
      -DLLVM_ENABLE_PROJECTS="tapi;clang" -DCMAKE_INSTALL_PREFIX="$PREFIX" \
      -DTAPI_REPOSITORY_STRING=1600.0.11.8 -DTAPI_FULL_VERSION=1600.0.11.8 >/dev/null; \
    ninja -C /build clangBasic vt_gen; ninja -C /build libtapi; ninja -C /build install-libtapi install-tapi-headers; \
    install -Dm644 /src/src/llvm/LICENSE.TXT "$PREFIX/share/doc/apple-libtapi/LICENSE.TXT"; rm -rf /src /build
RUN set -eu; fetch /src tpoechtrager/apple-libdispatch "$LIBDISPATCH"; \
    cmake -G Ninja -S /src -B /build -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" -DENABLE_TESTING=OFF >/dev/null; \
    ninja -C /build install; install -Dm644 /src/LICENSE "$PREFIX/share/doc/apple-libdispatch/LICENSE"; rm -rf /src /build
RUN set -eu; fetch /src tpoechtrager/cctools-port "$CCTOOLS"; mkdir /build; cd /build; \
    /src/cctools/configure --prefix="$PREFIX" --target=aarch64-apple-darwin --with-libtapi="$PREFIX" --with-libdispatch="$PREFIX" \
      --with-libblocksruntime="$PREFIX" --with-llvm-config=/usr/lib/llvm-21/bin/llvm-config >/dev/null; \
    make -s -j"$(nproc)"; make -s install; \
    mkdir -p "$PREFIX/cctools-dev/lib"; cp -a /src/cctools/include "$PREFIX/cctools-dev/"; \
    cp -a libmacho/.libs/libmacho.a libstuff/.libs/libstuff.a "$PREFIX/cctools-dev/lib/"; \
    install -Dm644 /src/cctools/APPLE_LICENSE "$PREFIX/share/doc/cctools-port/APPLE_LICENSE"; cd /; rm -rf /src /build
RUN set -eu; fetch /src markmentovai/bootstrap_cmds "$BOOTSTRAP_CMDS"; cd /src; autoreconf --install; ./configure --prefix="$PREFIX"; \
    make -j"$(nproc)"; make install; install -Dm644 APPLE_LICENSE "$PREFIX/share/doc/bootstrap_cmds/APPLE_LICENSE"; cd /; rm -rf /src

FROM base
COPY --from=toolchain /opt/apple-toolchain /opt/apple-toolchain
RUN echo /opt/apple-toolchain/lib >/etc/ld.so.conf.d/apple-toolchain.conf && ldconfig
# /opt/cross/bin comes first in PATH: Apple's tool names, and the names our scripts read Mach-O files with. The C compiler of the
# host tests is the same clang; it stays a plain Linux compiler unless a command names an Apple target.
# apple-tool names its interpreter: `env` would be one more program for each compiler call, and Ubuntu's refuses under an arm64 emulator.
COPY apple-tool xnu-linux.mk cc_kext.c /opt/cross/src/
COPY include/ /opt/cross/include/
RUN set -eu; mkdir -p /opt/cross/bin /opt/cross/lib /opt/cross/sed; cd /opt/cross; chmod -R a+rX include; \
    { echo '#!/usr/bin/python3'; tail -n +2 src/apple-tool; } >bin/apple-tool; chmod 755 bin/apple-tool; install -m644 src/xnu-linux.mk .; \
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
