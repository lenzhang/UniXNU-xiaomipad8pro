// Planted good header for check-kext-header-linkage.py --self-test: nothing here may be refused.
#pragma once
#include <stdint.h>
// inline uint32_t inComment = 0;
const char* quoted = "inline uint32_t inString = 0;";
namespace planted {
using Hook = bool (*)(uint64_t);
inline constexpr uint32_t kLimit = 4;            // constants are fine: identical in every TU
inline const uint32_t kOther = 5;
inline const char* const kName = "x";
inline constexpr const char *kNames[2] = {"a", "b"};   // constexpr makes the pointer itself const
inline constexpr int kTable[2] = {1, 2};
inline bool enabled(uint64_t pa) { return pa != 0; }   // an inline function
template <class Callback, class Data = int>
inline void apply(Callback cb, Data data = {}) { cb(data); }
template <class T = int> inline T load();
inline Hook current();
inline int (*pick(int))(int);                    // a function returning a function pointer
struct S { static inline int member = 0; int plain = 1; inline int get() const { return plain; } };   // class scope: not this lint
inline namespace v2 { inline constexpr int kV = 2; }
#ifdef KERNEL
extern Hook hook;                                // the kext: one definition in its .cpp
extern uint32_t knob;
#else
inline Hook hook = nullptr;                      // the host models bind their own
inline uint32_t knob = 0;
#endif
#ifdef PLANTED_HOST_TEST
inline uint32_t hostOnly = 0;
#endif
#if !defined(KERNEL)
inline uint32_t hostToo = 0;
#endif
#define PLANTED_MACRO \
  inline int fromMacro = 0;
}
extern "C" {
extern int cApi;
}
