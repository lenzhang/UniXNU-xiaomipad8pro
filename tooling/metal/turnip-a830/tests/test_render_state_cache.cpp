// SPDX-License-Identifier: MIT
// Host test for RenderStateCache, built with ASan and UBSan by test-metal-host.py.
#include "RenderStateCache.h"

#include <cassert>
#include <cstdint>
#include <limits>

int main()
{
   RenderStateCache cache;
   const int first = 1;
   const int second = 2;
   const double viewport[6] = {1.0, 2.0, 640.0, 480.0, 0.0, 1.0};
   const uint64_t scissor[4] = {0, 0, 640, 480};
   const float blend[4] = {0.25f, 0.5f, 0.75f, 1.0f};

   assert(cache.cullMode == 0);
   assert(cache.frontFacingWinding == 0);
   assert(cache.triangleFillMode == 0);

   assert(cache.updatePipeline(&first));
   assert(!cache.updatePipeline(&first));
   assert(cache.updatePipeline(&second));
   assert(cache.updatePipeline(nullptr));
   assert(!cache.updatePipeline(nullptr));

   assert(cache.updateDepthStencil(&first));
   assert(!cache.updateDepthStencil(&first));
   assert(cache.updateDepthStencil(nullptr));
   assert(!cache.updateDepthStencil(nullptr));

   assert(cache.updateViewport(viewport));
   assert(!cache.updateViewport(viewport));
   double changed_viewport[6] = {1.0, 2.0, 640.0, 480.0, -0.0, 1.0};
   assert(cache.updateViewport(changed_viewport));
   assert(!cache.updateViewport(changed_viewport));
   cache.invalidateViewport();
   assert(cache.updateViewport(changed_viewport));

   assert(cache.updateScissor(scissor));
   assert(!cache.updateScissor(scissor));
   uint64_t changed_scissor[4] = {0, 0, 639, 480};
   assert(cache.updateScissor(changed_scissor));
   assert(!cache.updateScissor(changed_scissor));
   cache.invalidateScissor();
   assert(cache.updateScissor(changed_scissor));

   assert(!cache.updateCullMode(0));
   assert(cache.updateCullMode(2));
   assert(!cache.updateCullMode(2));
   assert(cache.updateCullMode(3));
   assert(cache.cullMode == 2);
   assert(!cache.updateWinding(0));
   assert(cache.updateWinding(1));
   assert(!cache.updateWinding(1));
   assert(cache.updateWinding(2));
   assert(cache.frontFacingWinding == 1);
   assert(!cache.updateFillMode(0));
   assert(cache.updateFillMode(1));
   assert(!cache.updateFillMode(1));
   assert(cache.updateFillMode(2));
   assert(cache.triangleFillMode == 1);

   assert(cache.updateStencilReference(3, 7));
   assert(!cache.updateStencilReference(3, 7));
   assert(cache.updateStencilReference(7, 3));

   assert(cache.updateBlendColor(blend));
   assert(!cache.updateBlendColor(blend));
   float changed_blend[4] = {0.25f, 0.5f, 0.75f, -0.0f};
   assert(cache.updateBlendColor(changed_blend));
   assert(!cache.updateBlendColor(changed_blend));

   assert(cache.updateDepthBias(1.0f, 2.0f, 3.0f));
   assert(!cache.updateDepthBias(1.0f, 2.0f, 3.0f));
   assert(cache.updateDepthBias(1.0f, 2.0f, std::numeric_limits<float>::quiet_NaN()));
   assert(cache.updateDepthBias(1.0f, 2.0f, -0.0f));
}
