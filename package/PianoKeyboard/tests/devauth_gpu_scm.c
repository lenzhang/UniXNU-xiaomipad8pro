/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoA830's own copy of the secure-call layer, for devauth_service_host.cpp: in the kernel every kext compiles Sm8750Scm.c into itself,
 * and only PianoA830's copy serves the wait-queue interrupt. */
#define Sm8750ScmFormatEvent gpu_Sm8750ScmFormatEvent
#define Sm8750ScmInit gpu_Sm8750ScmInit
#define Sm8750ScmSetLimit gpu_Sm8750ScmSetLimit
#define Sm8750ScmSetIrqAttached gpu_Sm8750ScmSetIrqAttached
#define Sm8750ScmCall gpu_Sm8750ScmCall
#define Sm8750ScmCallIndirect gpu_Sm8750ScmCallIndirect
#define Sm8750ScmFastCall gpu_Sm8750ScmFastCall
#define Sm8750ScmIsAvailable gpu_Sm8750ScmIsAvailable
#define Sm8750ScmProbeGpu gpu_Sm8750ScmProbeGpu
#define Sm8750ScmWaitqInfo gpu_Sm8750ScmWaitqInfo
#define Sm8750ScmGpuInitRegs gpu_Sm8750ScmGpuInitRegs
#define Sm8750ScmSetGpuSmmuAperture gpu_Sm8750ScmSetGpuSmmuAperture
#define Sm8750ScmPasIsSupported gpu_Sm8750ScmPasIsSupported
#define Sm8750ScmPasInitImage gpu_Sm8750ScmPasInitImage
#define Sm8750ScmPasMemSetup gpu_Sm8750ScmPasMemSetup
#define Sm8750ScmPasAuthAndReset gpu_Sm8750ScmPasAuthAndReset
#define Sm8750ScmPasSetRemoteState gpu_Sm8750ScmPasSetRemoteState
#define Sm8750ScmWaitqIrq gpu_Sm8750ScmWaitqIrq
#define Sm8750ScmSmcInstruction gpu_Sm8750ScmSmcInstruction
#include "Sm8750Scm.c"
