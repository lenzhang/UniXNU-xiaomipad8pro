# SPDX-License-Identifier: BSD-2-Clause-Patent
OUT ?= ../../out/switch-apple-ui/bootmenu
CLANG ?= clang
LLVM_OBJDUMP ?= $(shell command -v llvm-objdump 2>/dev/null || xcrun --find llvm-objdump 2>/dev/null || printf '%s\n' llvm-objdump)
WARN = -Wall -Wextra -Werror
FREESTANDING = -std=c11 $(WARN) -pedantic -ffreestanding -fno-builtin
SANITIZE = -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
AARCH64 = --target=aarch64-unknown-windows-msvc -mgeneral-regs-only -mno-implicit-float
MOCK = -Itest/uefi -DPIANO_GH_WDT_HOST
MOCK_HEADERS = $(wildcard test/uefi/*.h test/uefi/*/*.h)
GH_HEADERS = piano_gh_wdt.h
GLUE_HEADERS = uefi_picker_glue.h apple_picker.h guard/PianoTick.h $(GH_HEADERS) $(MOCK_HEADERS)
DISK_HEADERS = uefi_picker_disk_detect.h $(MOCK_HEADERS)
POGO_HEADERS = pogo_uefi_kb.h apple_picker.h test/uefi/Uefi.h
SM8750_HEADERS = pogo_sm8750_backend.h $(POGO_HEADERS)
PLATFORM_HEADERS = pogo_uefi_platform.h touch/controller.h $(SM8750_HEADERS) $(MOCK_HEADERS)
TOOLS_HEADERS = piano_tools_logic.h ../selector/bootflag.h ../selector/bootguard_sdam.h
RECORD_HEADERS = uefi_picker_record.h apple_picker.h
UEFI_SOURCES = apple_picker.c uefi_picker_disk_detect.c uefi_picker_glue.c pogo_uefi_kb.c pogo_sm8750_backend.c pogo_uefi_platform.c piano_tools_logic.c uefi_picker_record.c
AARCH64_OBJECTS = $(UEFI_SOURCES:%.c=$(OUT)/%-aarch64.o)
OBJECTS = $(UEFI_SOURCES:%.c=$(OUT)/%.o) $(AARCH64_OBJECTS)
SRC = apple_picker.c host_preview.c
BAKER = ../../tooling/bootmenu/bake-assets.py
SPRITE_FLAGS ?=
SPRITE_STAMP = $(OUT)/.sprite-mode
HEADERS = apple_picker.h picker_font.h picker_sprites.h $(SPRITE_STAMP)

# A caller can supply an already baked directory. Otherwise use the
# bundled header unless the caller requested a local override.
ifneq ($(filter --bundled-sprites --allow-neutral-sprites,$(SPRITE_FLAGS)),)
override PRIVATE_SPRITE_DIR :=
endif
ifneq ($(MAKECMDGOALS),clean)
ifeq ($(origin PRIVATE_SPRITE_DIR),undefined)
SPRITES := $(shell python3 $(BAKER) --discover $(SPRITE_FLAGS))
ifeq ($(SPRITES),private-v4)
PRIVATE_SPRITE_DIR := $(OUT)/private-assets
AUTO_HEADER := $(PRIVATE_SPRITE_DIR)/picker_private_sprites.h
else ifneq ($(SPRITES),bundled-v4)
$(error Cannot select picker sprites)
endif
endif

ifneq ($(PRIVATE_SPRITE_DIR),)
override CPPFLAGS += -DPICKER_PRIVATE_SPRITES -I"$(PRIVATE_SPRITE_DIR)"
HEADERS += $(PRIVATE_SPRITE_DIR)/picker_private_sprites.h
else
ifneq ($(filter --require-private-sprites,$(SPRITE_FLAGS)),)
$(error --require-private-sprites needs private artwork)
endif
PREVIEW_CHECK = --bundled-exact
endif
endif

.DEFAULT_GOAL := test
.PHONY: all clean test previews check-aarch64 check-no-timer-ping FORCE
ifdef AUTO_HEADER
$(AUTO_HEADER): FORCE | $(OUT)
	python3 $(BAKER) $(SPRITE_FLAGS) --require-private-sprites --output-dir "$(PRIVATE_SPRITE_DIR)"
endif

# Switching flags alone does not invalidate objects, even when the other
# header is older. Bind all renderer consumers to the selected header.
$(SPRITE_STAMP): FORCE $(if $(PRIVATE_SPRITE_DIR),$(PRIVATE_SPRITE_DIR)/picker_private_sprites.h,picker_sprites.h) | $(OUT)
	@shasum -a 256 "$(filter-out FORCE,$^)" > "$@.tmp" && \
	  { if cmp -s "$@.tmp" "$@"; then rm -f "$@.tmp"; else mv "$@.tmp" "$@"; fi; }

all: $(OBJECTS) $(OUT)/host-preview $(OUT)/uefi-picker-test $(OUT)/pogo-uefi-kb-test $(OUT)/pogo-sm8750-test $(OUT)/pogo-uefi-platform-test $(OUT)/piano-tools-test $(OUT)/piano-gh-wdt-test

POINTER_OBJS = $(addprefix $(OUT)/pointer-,apple_picker.o uefi_picker_glue.o pogo_uefi_kb.o pogo_sm8750_backend.o)
TOUCH_HEADERS = $(addprefix ../../package/PianoTouch/,TouchTrack.h TouchMatrix.h Nt36532.h)

# The legacy EFI fixtures have no panel. The controller replay supplies
# the chip-select bus and both synthetic images behind the real driver.
PANEL_C = touch/pointer.c test/picker_no_panel.c
PANEL_H = touch/pointer.h touch/controller.h touch/confirm.h
GLUE_HEADERS += $(PANEL_H)

$(OUT)/pointer-panel.o: touch/pointer.c $(PANEL_H) $(MOCK_HEADERS) | $(OUT)
	$(CC) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) -c $< -o $@

$(OUT)/pointer-none.o: test/picker_no_panel.c touch/controller.h | $(OUT)
	$(CC) -I. -std=c11 $(WARN) $(SANITIZE) -c $< -o $@

$(OUT)/panel-replay: test/picker_touch.cpp test/picker_controller.h touch/controller.cpp touch/panel.h $(PANEL_H) $(TOUCH_HEADERS) ../../package/PianoTouch/TouchPace.h ../../package/PianoTouch/Se2Bus.h $(POINTER_OBJS) $(OUT)/pointer-panel.o
	$(CXX) $(MOCK) -I. -I../../package/PianoTouch -std=c++17 $(WARN) $(SANITIZE) $(filter %.cpp %.o,$^) -o $@

$(OUT)/panel-spi: test/picker_spi_timing.cpp touch/TouchSpiTiming.h | $(OUT)
	$(CXX) -Itouch -std=c++17 $(WARN) $(SANITIZE) $< -o $@

# The serial engine against a model of its registers, the SMMU and the clocks.
$(OUT)/panel-geni.o: ../../package/PianoTouch/GeniSpi.c ../../package/PianoTouch/GeniSpi.h | $(OUT)
	$(CC) -std=c11 $(WARN) $(SANITIZE) -c $< -o $@

$(OUT)/panel-engine: test/picker_engine.cpp touch/engine.cpp touch/engine.h touch/SmmuBypass.h $(TOUCH_HEADERS) ../../package/PianoTouch/Se2Bus.h $(OUT)/panel-geni.o
	$(CXX) -I. -I../../package/PianoTouch -std=c++17 $(WARN) $(SANITIZE) $(filter %.cpp %.o,$^) -o $@

$(OUT)/pointer-%.o: %.c $(HEADERS) $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) -c $< -o $@

$(OUT)/piano-pointer-test: test/piano_pointer_test.cpp $(OUT)/pointer-panel.o $(OUT)/pointer-none.o $(TOUCH_HEADERS) $(POINTER_OBJS)
	$(CXX) $(CPPFLAGS) $(MOCK) -I. -std=c++17 $(WARN) $(SANITIZE) $< $(filter %.o,$^) -o $@

clean:
	rm -f $(OUT)/pointer-panel.o $(OUT)/pointer-none.o $(OUT)/panel-replay $(OUT)/panel-spi $(OUT)/panel-engine $(OUT)/panel-geni.o
	rm -f $(POINTER_OBJS) "$(OUT)/piano-pointer-test"
	rm -f "$(SPRITE_STAMP)" $(OBJECTS) "$(OUT)/host-preview" "$(OUT)/host-preview-sanitized" \
	  "$(OUT)/uefi-picker-test" "$(OUT)/pogo-uefi-kb-test" "$(OUT)/pogo-sm8750-test" \
	  "$(OUT)/pogo-uefi-platform-test" "$(OUT)/piano-tools-test" "$(OUT)/piano-gh-wdt-test"

test: all $(OUT)/panel-replay $(OUT)/panel-spi $(OUT)/panel-engine $(OUT)/piano-pointer-test $(OUT)/host-preview-sanitized check-aarch64 check-no-timer-ping
	$(OUT)/host-preview
	$(OUT)/host-preview-sanitized
	$(OUT)/uefi-picker-test
	$(OUT)/piano-pointer-test
	$(OUT)/panel-replay
	$(OUT)/panel-spi
	$(OUT)/panel-engine
	python3 -B test/picker_stage.py
	$(OUT)/pogo-uefi-kb-test
	$(OUT)/pogo-sm8750-test
	$(OUT)/pogo-uefi-platform-test
	$(OUT)/piano-tools-test
	$(OUT)/piano-gh-wdt-test

# The guard must ping at progress points only: a periodic timer-event ping
# would keep a spinning DXE alive forever (docs/boot-guard.md 2026-12-08 lead
# review). The picker tick loop pings; nothing in the guard creates a timer.
check-no-timer-ping:
	@grep -q 'PianoMenuWait' uefi_picker_glue.c && grep -q 'PianoGhWdtPing' guard/PianoTick.h || { echo 'FAIL: the picker tick loop does not ping the guard'; exit 1; }
	@if grep -nE 'EVT_TIMER|SetTimer|CreateEvent' piano_gh_wdt.h guard/PianoTick.h uefi_picker_glue.c; then \
	  echo 'FAIL: the guard pings from a periodic timer event'; exit 1; fi
	@echo 'PASS: the picker tick loop pings; the guard adds no periodic timer event'

# With these features disabled, LLVM prints FP/SIMD instructions as <unknown>.
check-aarch64: $(AARCH64_OBJECTS)
	@for object in $(AARCH64_OBJECTS); do \
	  disassembly=$$("$(LLVM_OBJDUMP)" -d --no-show-raw-insn --mattr=-fp-armv8,-neon,-sve,-sme "$$object") || exit 1; \
	  if ! printf '%s\n' "$$disassembly" | awk ' \
	    /^[[:space:]]*[[:xdigit:]]+:/ { \
	      count++; \
	      if (/<unknown>|[[:space:],{]([bhsdqvzp][0-9]+|fpcr|fpsr|s3_3_c4_c4_[01])([[:space:],.}\[]|$$)/) \
	        { bad = 1; print } \
	    } \
	    END { exit (!count || bad) }'; then \
	    echo "FAIL: $$object contains FP/SIMD or undecoded instructions, or has no code"; exit 1; \
	  fi; \
	done
	@echo "PASS: AArch64 picker and keyboard disassembly uses general registers only"

previews: $(OUT)/host-preview-sanitized
	test -n "$(DEST)"
	mkdir -p "$(DEST)"
	$(OUT)/host-preview-sanitized "$(DEST)"
	python3 verify_previews.py "$(DEST)" $(PREVIEW_CHECK)

$(OUT):
	mkdir -p "$@"

$(OUT)/apple_picker.o: apple_picker.c $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/host-preview: $(SRC) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -std=c11 $(WARN) -O2 $(SRC) -lz -o $@

$(OUT)/host-preview-sanitized: $(SRC) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -std=c11 $(WARN) $(SANITIZE) $(SRC) -lz -o $@

$(OUT)/uefi_picker_glue.o: uefi_picker_glue.c $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_disk_detect.o: uefi_picker_disk_detect.c $(DISK_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_kb.o: pogo_uefi_kb.c $(POGO_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_sm8750_backend.o: pogo_sm8750_backend.c $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_platform.o: pogo_uefi_platform.c $(PLATFORM_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/piano_tools_logic.o: piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_record.o: uefi_picker_record.c $(RECORD_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/apple_picker-aarch64.o: apple_picker.c $(HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_glue-aarch64.o: uefi_picker_glue.c $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_disk_detect-aarch64.o: uefi_picker_disk_detect.c $(DISK_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_kb-aarch64.o: pogo_uefi_kb.c $(POGO_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_sm8750_backend-aarch64.o: pogo_sm8750_backend.c $(SM8750_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/pogo_uefi_platform-aarch64.o: pogo_uefi_platform.c $(PLATFORM_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(MOCK) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/piano_tools_logic-aarch64.o: piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi_picker_record-aarch64.o: uefi_picker_record.c $(RECORD_HEADERS) | $(OUT)
	$(CLANG) $(AARCH64) $(CPPFLAGS) $(FREESTANDING) -O2 -c $< -o $@

$(OUT)/uefi-picker-test: $(PANEL_C) $(PANEL_H) test/uefi_picker_test.c apple_picker.c uefi_picker_disk_detect.c uefi_picker_glue.c pogo_uefi_kb.c pogo_sm8750_backend.c uefi_picker_record.c $(HEADERS) $(GLUE_HEADERS) $(DISK_HEADERS) $(SM8750_HEADERS) $(RECORD_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-uefi-kb-test: test/pogo_uefi_kb_test.c pogo_uefi_kb.c apple_picker.c $(POGO_HEADERS) $(HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-sm8750-test: $(PANEL_C) $(PANEL_H) test/pogo_sm8750_test.c pogo_sm8750_backend.c pogo_uefi_kb.c uefi_picker_glue.c apple_picker.c $(HEADERS) $(GLUE_HEADERS) $(SM8750_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/pogo-uefi-platform-test: $(PANEL_C) $(PANEL_H) test/pogo_uefi_platform_test.c pogo_uefi_platform.c pogo_sm8750_backend.c pogo_uefi_kb.c uefi_picker_glue.c apple_picker.c $(HEADERS) $(PLATFORM_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) $(MOCK) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/piano-tools-test: test/piano_tools_test.c piano_tools_logic.c $(TOOLS_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -I. -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@

$(OUT)/piano-gh-wdt-test: test/piano_gh_wdt_test.c $(GH_HEADERS) | $(OUT)
	$(CC) $(CPPFLAGS) -DPIANO_GH_WDT_HOST -std=c11 $(WARN) $(SANITIZE) $(filter %.c,$^) -o $@
