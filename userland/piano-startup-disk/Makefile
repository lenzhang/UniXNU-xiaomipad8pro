# SPDX-License-Identifier: BSD-2-Clause-Patent
OUT ?= ../../out/switch-apple-ui/startup-disk
SCRATCH = $(abspath $(OUT))/swift
APP = $(OUT)/Piano Startup Disk.app
BOOTFLAG = ../../tooling/switch/bootflag.sh
ICONS = PianoStartupDisk_PianoStartupDisk.bundle

.PHONY: app release-app test preview
# The OS icons the app shows: the private v4 masters when bake-assets.py finds them, else the neutral public set. The
# selected mode is printed and kept beside the app (sprite-mode); release-app refuses to fall back to neutral icons.
app:
	swift build --scratch-path "$(SCRATCH)" -c release
	mkdir -p "$(APP)/Contents/MacOS" "$(APP)/Contents/Resources"
	install -m 755 "$(SCRATCH)/release/PianoStartupDisk" "$(APP)/Contents/MacOS/PianoStartupDisk"
	install -m 644 "$(BOOTFLAG)" "$(APP)/Contents/Resources/bootflag.sh"
	rm -rf "$(APP)/Contents/Resources/$(ICONS)"
	ditto "$(SCRATCH)/release/$(ICONS)" "$(APP)/Contents/Resources/$(ICONS)"
	python3 ../../tooling/bootmenu/bake-assets.py --app-resources "$(APP)/Contents/Resources/$(ICONS)/Contents/Resources" $(SPRITE_FLAGS) > "$(OUT)/sprite-mode"
	@echo "PianoStartupDisk icons: $$(cat "$(OUT)/sprite-mode")"
	install -m 644 Info.plist "$(APP)/Contents/Info.plist"
	codesign --force --sign - "$(APP)"

release-app:
	$(MAKE) app SPRITE_FLAGS=--require-private-sprites
	test "$$(cat "$(OUT)/sprite-mode")" = private-v4

test:
	swift test --scratch-path "$(SCRATCH)"

preview: app
	test -n "$(DEST)"
	mkdir -p "$(DEST)"
	"$(APP)/Contents/MacOS/PianoStartupDisk" --preview "$(DEST)/macos-startup-disk.png"
	swift verify-preview.swift "$(DEST)/macos-startup-disk.png"
