# SPDX-License-Identifier: MIT
# Local executables only. OUT is outside the repository. Nothing is signed, installed or sent anywhere.
ifndef OUT
$(error set OUT to a folder outside the repository)
endif
CXXFLAGS = -std=c++20 -fobjc-arc -O2 -Wall -Wextra -Wno-c23-extensions

all: $(OUT)/perf $(OUT)/kernels.metallib

$(OUT)/perf: perf.mm Answers.h kernels.metal
	@mkdir -p $(OUT)
	xcrun clang++ $(CXXFLAGS) --embed-dir=. perf.mm -framework Foundation -framework Metal -o $@

$(OUT)/kernels.air: kernels.metal
	@mkdir -p $(OUT)
	xcrun metal -c $< -o $@

$(OUT)/kernels.metallib: $(OUT)/kernels.air
	xcrun metallib $< -o $@

.PHONY: all
