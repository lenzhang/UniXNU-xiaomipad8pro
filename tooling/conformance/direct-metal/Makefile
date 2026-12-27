# SPDX-License-Identifier: BSD-2-Clause-Patent
# int builds the ordinary executable. The default host target never links Metal.
CXXFLAGS := -std=c++20
METALFLAGS := -fobjc-arc -mmacosx-version-min=27.0 -Wno-deprecated-declarations -Wno-four-char-constants
FRAMEWORKS := -framework Foundation -framework Metal -framework IOSurface -framework QuartzCore -framework CoreVideo
SOURCES := main.mm Gpu.mm MetalDevice.mm SharedEventPort.mm $(sort $(wildcard cases/*.mm))
BUILD ?= .build

.PHONY: check syntax shaders index
check: index $(BUILD)/test_expect $(BUILD)/test_runner $(BUILD)/test_registry
	$(BUILD)/test_expect
	$(BUILD)/test_runner
	$(BUILD)/test_registry
	python3 -B -m unittest discover -s host

index:
	python3 -B index.py

$(BUILD):
	mkdir -p "$@"

$(BUILD)/test_expect: host/test_expect.cpp $(wildcard expect/*) | $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o "$@"

$(BUILD)/test_runner: host/test_runner.cpp Runner.cpp Runner.h expect/Color.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $< Runner.cpp -o "$@"

$(BUILD)/test_registry: host/test_registry.cpp Registry.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $< -o "$@"

syntax:
	$(CXX) $(CXXFLAGS) $(METALFLAGS) -fsyntax-only $(SOURCES)

shaders:
	python3 -B host/check_shaders.py clang++

$(BUILD)/piano-metal: $(SOURCES) Runner.cpp $(wildcard *.h expect/*) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(METALFLAGS) -O2 $(SOURCES) Runner.cpp $(FRAMEWORKS) -o "$@"

.PHONY: workflow
workflow:
	python3 -B host/check_workflow.py
