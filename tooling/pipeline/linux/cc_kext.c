// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos tools/build-support/kernel.py (PGO_STUB_SOURCE).
// Stands for Apple's closed kext runtime library (libclang_rt.cc_kext). The kernel takes two functions from it, for reading the
// counters of kexts built with profiling (OSKextGrabPgoDataLocked, libkern/c++/OSKext.cpp). None of ours is: "no data" is true.
#include <stdint.h>

uint64_t __llvm_profile_get_size_for_buffer_internal(
    const char *data_begin, const char *data_end, const char *counters_begin, const char *counters_end,
    const char *bitmap_begin, const char *bitmap_end, const char *names_begin, const char *names_end,
    const char *vtable_begin, const char *vtable_end, const char *vnames_begin, const char *vnames_end) {
  return 0;
}

int __llvm_profile_write_buffer_internal(
    char *buffer, const char *data_begin, const char *data_end, const char *counters_begin, const char *counters_end,
    const char *bitmap_begin, const char *bitmap_end, const char *names_begin, const char *names_end) {
  return -1;
}
