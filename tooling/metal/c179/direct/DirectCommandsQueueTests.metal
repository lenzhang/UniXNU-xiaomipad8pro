// SPDX-License-Identifier: MIT
#include <metal_stdlib>
kernel void run(device uint* words [[buffer(0)]], uint at [[thread_position_in_grid]]) { words[at] = at; }
