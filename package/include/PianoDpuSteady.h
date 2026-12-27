// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/common/include/Sm8750DpuSteady.h
// The PianoDpu service keeps the panel at its rate for a still picture too while p1 is not 0. For a touch controller that finds the
// pen between the panel's frames. Does not block; the panel may be asleep.
//   service->callPlatformFunction(kPianoDpuSteadyFunction, false, p1, nullptr, nullptr, nullptr)
#pragma once
#define kPianoDpuSteadyFunction "PianoDpuSteady"
