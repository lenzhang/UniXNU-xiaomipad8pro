/* SPDX-License-Identifier: MIT */
/* Point Mesa's -Dtu-darwin-abi-dir at this directory to build Turnip against
 * PianoA830's canonical ABI v5: out-of-line submit pins, imports that name their IOSurface. Query
 * rejects earlier versions. Keep the VM-era OwnedCoherent spelling for KMD
 * source compatibility. The native cache policy comes from DeviceInfo. */
#ifndef PIANO_A830_NATIVE_ADRENO_ABI_H
#define PIANO_A830_NATIVE_ADRENO_ABI_H
#include "../adreno830/NativeAdrenoABI.h"
enum {NativeAdrenoParamsOwnedCoherent = 2};   /* v1 compatibility: never reported by PianoA830 */
#ifdef __cplusplus
static_assert(NativeAdrenoAbiVersion == 5 && NativeAdrenoAbiMaxBuffers == 128, "PianoA830 speaks NativeAdreno ABI v5");
#else
_Static_assert(NativeAdrenoAbiVersion == 5 && NativeAdrenoAbiMaxBuffers == 128, "PianoA830 speaks NativeAdreno ABI v5");
#endif
#endif
