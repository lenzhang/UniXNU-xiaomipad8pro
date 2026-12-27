# SPDX-License-Identifier: GPL-2.0-only
# Copyright (C) 2026 yzddMr6
# Origin: yzddmr6/onepluspad-2pro-macos tools/build-support/Dockerfile at 8ba1bacd, changed 2026-12-27: only what the kernel, the
# kexts, their host tests and the collection use (no EDK II, GCC cross compiler, Rust, signer or image tools), and our apple-tool.
#
# The build machine of tooling/pipeline/build-linux: Ubuntu 26.04 from a fixed archive snapshot, LLVM 21 and Apple's open-source
# linker and tools (cctools-port ld64-957.1, bootstrap_cmds mig). Nothing in it comes from Xcode, an SDK or a KDK.

FROM ubuntu@sha256:c098726dd9b9733f3e885f8de0ef375206a311b0a317eadc40d347b1115fb944 AS base
ARG SNAPSHOT=20261119T000000Z
# The image has no CA certificates yet; apt checks the archive's signatures either way.
RUN sed -i "s#http://archive.ubuntu.com/ubuntu/#https://snapshot.ubuntu.com/ubuntu/${SNAPSHOT}/#; s#http://security.ubuntu.com/ubuntu/#https://snapshot.ubuntu.com/ubuntu/${SNAPSHOT}/#" /etc/apt/sources.list.d/ubuntu.sources \
 && printf 'Package: *\nPin: origin snapshot.ubuntu.com\nPin-Priority: 1001\n' >/etc/apt/preferences.d/snapshot \
 && apt-get -o Acquire::https::Verify-Peer=false update -qq \
 && DEBIAN_FRONTEND=noninteractive apt-get -o Acquire::https::Verify-Peer=false install -y -qq --no-install-recommends ca-certificates >/dev/null \
 && DEBIAN_FRONTEND=noninteractive apt-get dist-upgrade -y -qq --allow-downgrades >/dev/null \
 && rm -f /etc/apt/preferences.d/snapshot \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    autoconf automake bison build-essential ccache clang-21 cmake device-tree-compiler file flex git libbsd-dev \
    libc++-21-dev libc++abi-21-dev libclang-rt-21-dev libssl-dev libtool llvm-21 llvm-21-dev lld-21 m4 ninja-build patch pax perl pkg-config \
    python3 rsync tcsh unifdef uuid-dev xz-utils zlib1g-dev >/dev/null \
 && rm -rf /var/lib/apt/lists/*

FROM base AS apple-toolchain
ARG JOBS=8
ARG LIBTAPI_COMMIT=2a5705470a92691520fa2ff589482ea6c4039740
ARG LIBDISPATCH_COMMIT=75d416fbffb9ef05e94559d193917ffb007c6f0d
ARG CCTOOLS_COMMIT=7c795a0577400813459beed403ac1399197cd9a5
ARG BOOTSTRAP_CMDS_COMMIT=f337e600741638896fb6056ce87c6479f74b89a3
RUN set -eu; \
    mkdir -p /tmp/src /opt/apple-toolchain/bin /opt/apple-toolchain/cctools-dev/lib; \
    fetch() { git init -q "$1" && git -C "$1" remote add origin "$2" && git -C "$1" fetch -q --depth 1 origin "$3" && git -C "$1" checkout -q FETCH_HEAD; }; \
    fetch /tmp/src/apple-libtapi https://github.com/tpoechtrager/apple-libtapi.git "${LIBTAPI_COMMIT}"; \
    cmake -G Ninja -S /tmp/src/apple-libtapi/src/llvm -B /tmp/build-tapi \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=/usr/lib/llvm-21/bin/clang \
      -DCMAKE_CXX_COMPILER=/usr/lib/llvm-21/bin/clang++ \
      -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF \
      -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_ENABLE_PROJECTS="tapi;clang" \
      -DCMAKE_INSTALL_PREFIX=/opt/apple-toolchain \
      -DTAPI_REPOSITORY_STRING=1600.0.11.8 -DTAPI_FULL_VERSION=1600.0.11.8; \
    ninja -C /tmp/build-tapi -j"${JOBS}" clangBasic vt_gen; \
    ninja -C /tmp/build-tapi -j"${JOBS}" libtapi; \
    ninja -C /tmp/build-tapi -j"${JOBS}" install-libtapi install-tapi-headers; \
    install -Dm644 /tmp/src/apple-libtapi/src/llvm/LICENSE.TXT /opt/apple-toolchain/share/doc/apple-libtapi/LICENSE.TXT; \
    rm -rf /tmp/src/apple-libtapi /tmp/build-tapi
RUN set -eu; \
    fetch() { git init -q "$1" && git -C "$1" remote add origin "$2" && git -C "$1" fetch -q --depth 1 origin "$3" && git -C "$1" checkout -q FETCH_HEAD; }; \
    fetch /tmp/src/apple-libdispatch https://github.com/tpoechtrager/apple-libdispatch.git "${LIBDISPATCH_COMMIT}"; \
    cmake -G Ninja -S /tmp/src/apple-libdispatch -B /tmp/build-dispatch \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=/usr/lib/llvm-21/bin/clang \
      -DCMAKE_CXX_COMPILER=/usr/lib/llvm-21/bin/clang++ \
      -DCMAKE_INSTALL_PREFIX=/opt/apple-toolchain -DENABLE_TESTING=OFF; \
    ninja -C /tmp/build-dispatch -j"${JOBS}" install; \
    install -Dm644 /tmp/src/apple-libdispatch/LICENSE /opt/apple-toolchain/share/doc/apple-libdispatch/LICENSE; \
    fetch /tmp/src/cctools-port https://github.com/tpoechtrager/cctools-port.git "${CCTOOLS_COMMIT}"; \
    mkdir -p /tmp/build-cctools && cd /tmp/build-cctools; \
    /tmp/src/cctools-port/cctools/configure \
      --prefix=/opt/apple-toolchain --target=aarch64-apple-darwin \
      --with-libtapi=/opt/apple-toolchain --with-libdispatch=/opt/apple-toolchain \
      --with-libblocksruntime=/opt/apple-toolchain \
      --with-llvm-config=/usr/lib/llvm-21/bin/llvm-config \
      CC=/usr/lib/llvm-21/bin/clang CXX=/usr/lib/llvm-21/bin/clang++; \
    make -j"${JOBS}" && make install; \
    cp -a /tmp/src/cctools-port/cctools/include /opt/apple-toolchain/cctools-dev/include; \
    cp -a /tmp/build-cctools/libmacho/.libs/libmacho.a /opt/apple-toolchain/cctools-dev/lib/; \
    cp -a /tmp/build-cctools/libstuff/.libs/libstuff.a /opt/apple-toolchain/cctools-dev/lib/; \
    install -Dm644 /tmp/src/cctools-port/cctools/APPLE_LICENSE /opt/apple-toolchain/share/doc/cctools-port/APPLE_LICENSE; \
    fetch /tmp/src/bootstrap_cmds https://github.com/markmentovai/bootstrap_cmds.git "${BOOTSTRAP_CMDS_COMMIT}"; \
    cd /tmp/src/bootstrap_cmds && autoreconf --install && ./configure --prefix=/opt/apple-toolchain; \
    make -j"${JOBS}" && make install; \
    install -Dm644 /tmp/src/bootstrap_cmds/APPLE_LICENSE /opt/apple-toolchain/share/doc/bootstrap_cmds/APPLE_LICENSE; \
    rm -rf /tmp/src /tmp/build-dispatch /tmp/build-cctools

FROM base
COPY --from=apple-toolchain /opt/apple-toolchain /opt/apple-toolchain
RUN echo /opt/apple-toolchain/lib >/etc/ld.so.conf.d/apple-toolchain.conf && ldconfig
# /opt/cross/bin comes first in PATH: Apple's tool names, and the names our scripts read Mach-O files with. The C compiler of the
# host tests is the same clang; it stays a plain Linux compiler unless a command names an Apple target.
COPY apple-tool xnu-linux.mk cc_kext.c include/ /opt/cross/src/
RUN set -eu; mkdir -p /opt/cross/bin /opt/cross/lib /opt/cross/include /opt/cross/sed; cd /opt/cross; \
    install -m755 src/apple-tool bin/apple-tool; install -m644 src/copyfile.h include/; install -m644 src/xnu-linux.mk .; \
    for name in clang clang++ xcrun xcodebuild iig plutil ditto; do ln -s apple-tool bin/$name; done; \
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
