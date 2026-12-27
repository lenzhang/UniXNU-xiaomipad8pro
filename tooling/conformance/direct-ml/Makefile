# SPDX-License-Identifier: MIT
# Local conformance executables only. No signing, installation, remote access or model acquisition.
FRAMEWORKS = Foundation Metal MetalPerformanceShaders MetalPerformanceShadersGraph IOSurface Vision CoreML CoreImage CoreVideo
CXXFLAGS = -std=c++17 -fobjc-arc -Wall -Wextra
all: native surface.metallib

native: native.mm metal.inc
	clang++ $(CXXFLAGS) -O2 native.mm $(addprefix -framework ,$(FRAMEWORKS)) -o $@

surface.air: kernels.metal
	xcrun metal -DTEST_surface_url -c $< -o $@

surface.metallib: surface.air
	xcrun metallib $< -o $@

.PHONY: all check
check:
	@set -e; for f in test-*.py; do python3 -B "$$f"; done
