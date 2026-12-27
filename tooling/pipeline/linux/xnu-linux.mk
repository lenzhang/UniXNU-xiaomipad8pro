# SPDX-License-Identifier: GPL-2.0-or-later
# XNU's makefiles read this first when GUNYAH_LINUX=1 (the hook of our baseline patch 0002). Their own answers come from xcrun,
# sysctl and sw_vers; these are the same variables for the container of Dockerfile. `override`: MakeInc.cmd sets some without asking.
CROSS := /opt/cross
APPLE_TOOLS := /opt/apple-toolchain
LLVM := /usr/lib/llvm-21/bin

# The headers' step asks for the macosx SDK, the kernel for iphoneos, as on a Mac. Children take what the first make found.
CROSS_SDK := $(if $(filter macosx,$(SDKROOT)),macosx,iphoneos)
ifneq ($(CROSS_SDK_ASKED),$(CROSS_SDK))
  export CROSS_SDK_ASKED := $(CROSS_SDK)
  export CROSS_SDK_PATH := $(shell $(CROSS)/bin/xcrun -sdk $(CROSS_SDK) -show-sdk-path)
  export CROSS_SDK_VERSION := $(shell $(CROSS)/bin/xcrun -sdk $(CROSS_SDK) -show-sdk-version)
  export CROSS_CPUS := $(shell nproc)
  export CROSS_MEMORY := $(shell awk '/^MemTotal:/ { printf "%.0f", $$2 * 1024 }' /proc/meminfo)
endif

override XCRUN := $(CROSS)/bin/xcrun
override SDKROOT_RESOLVED := $(CROSS_SDK_PATH)
override SDKVERSION := $(CROSS_SDK_VERSION)
override PLATFORM := $(if $(filter macosx,$(CROSS_SDK)),MacOSX,iPhoneOS)
override MEMORY_SIZE := $(CROSS_MEMORY)
override SYSCTL_HW_PHYSICALCPU := $(CROSS_CPUS)
override SYSCTL_HW_LOGICALCPU := $(CROSS_CPUS)

override CC := $(CROSS)/bin/clang
override CXX := $(CROSS)/bin/clang++
override IIG := $(CROSS)/bin/iig
override PLUTIL := $(CROSS)/bin/plutil
override MIG := $(APPLE_TOOLS)/bin/mig
override MIGCOM := $(APPLE_TOOLS)/bin/migcom
override STRIP := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-strip
override LIPO := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-lipo
override LIBTOOL := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-libtool
override OTOOL := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-otool
override NM := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-nm
override NMEDIT := $(APPLE_TOOLS)/bin/aarch64-apple-darwin-nmedit
override DSYMUTIL := $(LLVM)/dsymutil
override OBJDUMP := $(LLVM)/llvm-objdump
override UNIFDEF := /usr/bin/unifdef
override GIT := /usr/bin/git
override PYTHON := /usr/bin/python3
override PAX := /usr/bin/pax
# Apple's closed kext runtime, reduced to the two functions the kernel calls (cc_kext.c)
override LD_KERNEL_LIBS := $(CROSS)/lib/libcc_kext.a

# Programs the build makes for itself and runs: ELF, with cctools' Mach-O headers
override HOST_SDKROOT_RESOLVED := /
override HOST_PLATFORM := Linux
override HOST_OS_VERSION :=
override HOST_CC := $(LLVM)/clang
override HOST_FLEX := /usr/bin/flex
override HOST_BISON := /usr/bin/bison
override HOST_GM4 := /usr/bin/m4
override LINUX_HOST_CFLAGS := -I$(APPLE_TOOLS)/cctools-dev/include \
  -idirafter $(APPLE_TOOLS)/cctools-dev/include/foreign -idirafter $(CROSS)/include -include bsd/stdlib.h -include bsd/unistd.h -D__private_extern__=extern
override LINUX_HOST_LIBS := $(APPLE_TOOLS)/cctools-dev/lib/libmacho.a $(APPLE_TOOLS)/cctools-dev/lib/libstuff.a -lbsd -lmd -luuid

# Not on Linux, and not used by this kernel: static analyser, CTF type data, documentation, host code signing
override DO_CTFMERGE := 0
override SCAN_BUILD :=
override CTFINSERT :=
override CTFCONVERT :=
override CTFMERGE :=
override CTFDUMP :=
override DOCC :=
override HOST_CODESIGN_ALLOCATE :=
