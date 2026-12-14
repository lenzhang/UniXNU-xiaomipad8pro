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

   // Encoder-begin reset: clearing via default construction restores Metal defaults
   // and ensures state never deduplicates across encoders.
   cache = RenderStateCache{};
   assert(cache.cullMode == 0 && cache.frontFacingWinding == 0 && cache.triangleFillMode == 0);
   assert(!cache.hasPipeline && !cache.hasDepthStencil && !cache.hasViewport && !cache.hasScissor &&
          !cache.hasStencilRef && !cache.hasBlendColor && !cache.hasDepthBias);
   assert(cache.updatePipeline(nullptr));
   assert(cache.updateDepthStencil(nullptr));
   assert(cache.updateViewport(changed_viewport));
   assert(cache.updateScissor(changed_scissor));
   assert(!cache.updateCullMode(0));
   assert(cache.updateCullMode(2));
   assert(!cache.updateWinding(0));
   assert(cache.updateWinding(1));
   assert(!cache.updateFillMode(0));
   assert(cache.updateFillMode(1));
   assert(cache.updateStencilReference(7, 3));
   assert(cache.updateBlendColor(changed_blend));
   assert(cache.updateDepthBias(1.0f, 2.0f, -0.0f));

   // Fresh encoder zero-valued non-raster state always forwards once, then deduplicates.
   RenderStateCache fresh;
   const double zero_viewport[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
   const uint64_t zero_scissor[4] = {0, 0, 0, 0};
   const float zero_blend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
   assert(fresh.updateViewport(zero_viewport));
   assert(!fresh.updateViewport(zero_viewport));
   assert(fresh.updateScissor(zero_scissor));
   assert(!fresh.updateScissor(zero_scissor));
   assert(fresh.updateStencilReference(0, 0));
   assert(!fresh.updateStencilReference(0, 0));
   assert(fresh.updateBlendColor(zero_blend));
   assert(!fresh.updateBlendColor(zero_blend));
   assert(fresh.updateDepthBias(0.0f, 0.0f, 0.0f));
   assert(!fresh.updateDepthBias(0.0f, 0.0f, 0.0f));

   // Out-of-range raster values forward without altering the cached valid state,
   // and independent encoder caches never suppress each other.
   RenderStateCache encA, encB;
   assert(encA.updatePipeline(&first));
   assert(encB.updatePipeline(&first));
   assert(encA.updateCullMode(2));
   assert(encA.updateCullMode(99));
   assert(encA.cullMode == 2);
   assert(!encA.updateCullMode(2));
   assert(encA.updateCullMode(0));
   assert(!encA.updateCullMode(0));
   assert(encA.updateWinding(1));
   assert(encA.updateWinding(99));
   assert(!encA.updateWinding(1));
   assert(encA.updateWinding(0));
   assert(encA.updateFillMode(1));
   assert(encA.updateFillMode(99));
   assert(!encA.updateFillMode(1));
   assert(encA.updateFillMode(0));
   assert(encA.updateStencilReference(5, 5));
   assert(!encA.updateStencilReference(5, 5));
   assert(encA.updateStencilReference(5, 9));
   assert(encA.updateStencilReference(5, 5));
}
