# SPDX-License-Identifier: GPL-2.0-or-later
# piano-anonhog: built on the Mac and copied to the pad next to swap-pressure-run.sh (out/ is not tracked).
# The linker signs the binary ad hoc; the tablet runs it as it runs the other host-built probes.
SDK ?= macosx
OUT ?= ../../../out/native-tools/piano-anonhog
CFLAGS ?= -O2 -Wall -Wextra -Werror

.PHONY: all smoke
all: $(OUT)/piano-anonhog

$(OUT)/piano-anonhog: piano-anonhog.c Makefile
	mkdir -p "$(OUT)"
	xcrun --sdk $(SDK) clang -arch arm64 -mmacosx-version-min=14.0 -std=c11 -D_DARWIN_C_SOURCE $(CFLAGS) $< -o $@

# The host proof, before a tablet session: a 512 MiB run of the session script (verdict VOID-no-swap on a Mac that is not
# under pressure). Needs no privileges; the run writes its record under $(SMOKE_OUT).
SMOKE_OUT ?= ../../../out/swap-pressure-smoke
smoke: all
	bash ../swap-pressure-run.sh --anonhog "$(OUT)/piano-anonhog" --cap-mib 512 --step-mib 128 --hold-seconds 3 \
	    --grace-seconds 5 --out "$(SMOKE_OUT)"; rc=$$?; \
	  test $$rc -eq 2 && grep -q '^SWAPRUN VERDICT VOID-no-swap' "$(SMOKE_OUT)/report.txt" && echo "smoke: VOID-no-swap as expected"
