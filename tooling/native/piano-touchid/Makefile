# SPDX-License-Identifier: GPL-2.0-or-later
CC := clang
CXX := clang++
ARCH := arm64
ROOT := ../../..
QCBOR_DIR := $(ROOT)/third_party/qcbor
GOODIX_DIR := $(ROOT)/third_party/piano-goodix
KEXT_DIR := $(ROOT)/package/PianoFingerprint
COMPAT_DIR := macos_compat
BUILD ?= build
OBJ_DIR := $(BUILD)/obj
BIN_DIR := $(BUILD)/bin
# What is installed (configs/userland.toml, unit piano-touchid) starts on the macOS the other programs are built for.
MIN_OS := -mmacosx-version-min=14.0

CFLAGS := -arch $(ARCH) $(MIN_OS) -O2 -Wall -Wextra -Wno-unused-parameter -DUSE_QCBOR \
          -I$(COMPAT_DIR) -I$(QCBOR_DIR)/inc -I$(GOODIX_DIR) -I$(KEXT_DIR) \
          -include $(COMPAT_DIR)/piano_macos_compat.h
LDFLAGS := -arch $(ARCH) $(MIN_OS) -framework IOKit -framework CoreFoundation -lpthread

QCBOR_SRCS := \
	$(QCBOR_DIR)/src/UsefulBuf.c \
	$(QCBOR_DIR)/src/qcbor_encode.c \
	$(QCBOR_DIR)/src/qcbor_decode.c \
	$(QCBOR_DIR)/src/qcbor_err_to_str.c \
	$(QCBOR_DIR)/src/ieee754.c

PORTABLE_GOODIX_LIB_SRCS := \
	$(GOODIX_DIR)/piano-goodix-storage.c \
	$(GOODIX_DIR)/piano-goodix-events.c \
	$(GOODIX_DIR)/piano-goodix-gatekeeper.c \
	$(GOODIX_DIR)/piano-goodix-operations.c \
	$(GOODIX_DIR)/piano-goodix.c

PORTABLE_GOODIX_SRCS := \
	$(PORTABLE_GOODIX_LIB_SRCS) \
	$(GOODIX_DIR)/piano-goodix-cli.c

MACOS_TRANSPORT_SRCS := \
	piano-goodix-tee-macos.c \
	piano-goodix-rpmb-macos.c \
	piano-goodix-controller-macos.c

CTL_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(notdir $(QCBOR_SRCS) $(PORTABLE_GOODIX_SRCS) $(MACOS_TRANSPORT_SRCS)))
DAEMON_LIB_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(notdir $(QCBOR_SRCS) $(PORTABLE_GOODIX_LIB_SRCS) $(MACOS_TRANSPORT_SRCS)))

.PHONY: all clean daemon

all: $(BIN_DIR)/piano-fingerprint-ctl $(BIN_DIR)/piano-fp-probe $(BIN_DIR)/piano-biometrickitd

daemon: $(BIN_DIR)/piano-biometrickitd

$(OBJ_DIR) $(BIN_DIR):
	@mkdir -p $@

$(OBJ_DIR)/%.o: $(QCBOR_DIR)/src/%.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: $(GOODIX_DIR)/%.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: %.c | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN_DIR)/piano-fingerprint-ctl: $(CTL_OBJS) | $(BIN_DIR)
	$(CC) $(CTL_OBJS) $(LDFLAGS) -o $@
	codesign -s - -f $@

$(BIN_DIR)/piano-fp-probe: $(OBJ_DIR)/piano-fp-probe.o | $(BIN_DIR)
	$(CC) $< $(LDFLAGS) -o $@
	codesign -s - -f $@

$(OBJ_DIR)/piano-biometrickitd.o: piano-biometrickitd.mm $(KEXT_DIR)/PianoFingerprintABI.h $(GOODIX_DIR)/piano-goodix.h | $(OBJ_DIR)
	$(CXX) -arch $(ARCH) $(MIN_OS) -std=c++17 -O2 -fobjc-arc -Wall -Wextra -Wno-unused-parameter \
	  -I$(GOODIX_DIR) -I$(KEXT_DIR) -c $< -o $@

$(BIN_DIR)/piano-biometrickitd: $(OBJ_DIR)/piano-biometrickitd.o $(DAEMON_LIB_OBJS) | $(BIN_DIR)
	$(CXX) -arch $(ARCH) $(MIN_OS) $(OBJ_DIR)/piano-biometrickitd.o $(DAEMON_LIB_OBJS) \
	  -framework Foundation -framework IOKit -framework CoreFoundation -framework SystemConfiguration -lpthread -o $@
	codesign -s - -f $@

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
