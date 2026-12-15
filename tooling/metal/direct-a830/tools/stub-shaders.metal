// SPDX-License-Identifier: MIT
// The position-only vertex and constant-colour fragment stubs the batch
// driver pairs with a target function on the opposite graphics side
// (tools/direct-batch-compile.c). tools/run-direct-batch-compile.sh
// compiles them with the pinned Metal toolchain into out/direct-a830/.
#include <metal_stdlib>
using namespace metal;

vertex float4 stub_vertex()
{
   return float4(0.0, 0.0, 0.0, 1.0);
}

fragment float4 stub_fragment()
{
   return float4(0.0, 0.0, 0.0, 1.0);
}