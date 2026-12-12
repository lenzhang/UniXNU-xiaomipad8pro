// Planted bad header for check-kext-header-linkage.py --self-test: every line carrying the EXPECT marker below must be refused, no other.
#pragma once
#include <stdint.h>
namespace planted {
using Hook = bool (*)(uint64_t);
inline Hook hook = nullptr;                      // EXPECT-FAIL a function pointer hook (the DpuHw.h shape)
inline uint32_t knob = 0;                        // EXPECT-FAIL a plain knob
inline uint32_t braced{7};                       // EXPECT-FAIL brace-initialised
inline const char* name = "x";                   // EXPECT-FAIL a mutable pointer to const
inline Hook table[2] = {nullptr, nullptr};       // EXPECT-FAIL an array
static inline int counter = 0;                   // EXPECT-FAIL storage class does not help
inline int (*fnptr)(int) = nullptr;              // EXPECT-FAIL function pointer declarator
template <class T = int> inline T cache = {};   // EXPECT-FAIL mutable variable template
namespace deeper {
inline struct State { int a; } state;            // EXPECT-FAIL
}
#ifdef KERNEL
inline uint32_t kernelOnly = 0;                  // EXPECT-FAIL the kernel branch is the one that must not have it
#endif
#ifndef HOST_TEST_ONLY
inline uint32_t notHost = 0;                     // EXPECT-FAIL
#endif
}
