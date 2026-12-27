# SPDX-License-Identifier: GPL-2.0-or-later
# piano-abi-probe: built on the Mac and copied to the pad for a kernel qualification (out/ is not tracked).
# The linker signs the binary ad hoc; the tablet runs it as it runs the other host-built probes.
SDK ?= macosx
OUT ?= ../../../out/native-tools/piano-abi-probe
CFLAGS ?= -O2 -Wall -Wextra -Werror

.PHONY: all
all: $(OUT)/piano-abi-probe

$(OUT)/piano-abi-probe: piano-abi-probe.c Makefile
	mkdir -p "$(OUT)"
	xcrun --sdk $(SDK) clang -arch arm64e -mmacosx-version-min=14.0 -std=c11 -D_DARWIN_C_SOURCE $(CFLAGS) $< -o $@
