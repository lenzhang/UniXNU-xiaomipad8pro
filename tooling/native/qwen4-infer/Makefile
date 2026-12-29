# SPDX-License-Identifier: GPL-2.0-or-later
OUT := ../../../out/qwen4-infer
CXX := clang++
CXXFLAGS := -std=c++17 -Wall -Wextra -Werror -O2 -g
ifneq ($(SAN),)
OUT := $(OUT)-$(SAN)
CXXFLAGS += -O1 -fsanitize=$(SAN) -fno-sanitize-recover=all -fno-omit-frame-pointer
endif
export TMPDIR := $(abspath $(OUT))
KV := $(OUT)/kv_pager/arena.o $(OUT)/kv_pager/index.o $(OUT)/kv_pager/pager.o
MTP := $(OUT)/shortlist_mtp/head.o $(OUT)/shortlist_mtp/tree.o
.PHONY: all test sanitize clean
all: $(OUT)/libkv_pager.a $(OUT)/libshortlist_mtp.a
$(OUT)/libshortlist_mtp.a: $(MTP)
	$(AR) rcs $@ $^
$(OUT)/libkv_pager.a: $(KV)
	$(AR) rcs $@ $^
$(OUT)/%.o: %.cpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -MMD -MP -c $< -o $@
$(OUT)/arena_test $(OUT)/pager_test: $(OUT)/%_test: $(OUT)/kv_pager/%_test.o $(OUT)/libkv_pager.a
	$(CXX) $(CXXFLAGS) $^ -o $@
$(OUT)/head_test $(OUT)/tree_test: $(OUT)/%_test: $(OUT)/shortlist_mtp/%_test.o $(OUT)/libshortlist_mtp.a $(OUT)/libkv_pager.a
	$(CXX) $(CXXFLAGS) $^ -o $@
test: $(OUT)/arena_test $(OUT)/pager_test $(OUT)/head_test $(OUT)/tree_test
	$(OUT)/arena_test
	$(OUT)/pager_test
	$(OUT)/head_test
	$(OUT)/tree_test
sanitize:
	$(MAKE) SAN=address test
	$(MAKE) SAN=undefined test
clean:
	rm -rf ../../../out/qwen4-infer ../../../out/qwen4-infer-address ../../../out/qwen4-infer-undefined
-include $(wildcard $(OUT)/*/*.d)
