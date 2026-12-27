/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Copyright (c) 2026 yzddmr6 and contributors
 * Origin: yzddmr6/onepluspad-2pro-macos at 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
 *         userland/metal/driver/MetalSPI.h (the descriptor's words) and Pipeline.mm (sampleMask()).
 * Piano changes: states them in the Direct engine's pipeline description.
 */
// What Apple's OpenGL renderer says on a render pipeline descriptor and Metal has no public word for. Every
// descriptor answers them; a pipeline that is not OpenGL's has the defaults: no logic operation, every sample,
// full coverage, a point's coordinates from its upper edge.
@interface MTLRenderPipelineDescriptor (DirectGLState)
@property (nonatomic, readonly, getter=isLogicOperationEnabled) BOOL logicOperationEnabled;
@property (nonatomic, readonly) NSUInteger logicOperation; // MTLLogicOperation: rop::LogicOperation less one
@property (nonatomic, readonly, getter=isPointCoordLowerLeft) BOOL pointCoordLowerLeft;
@property (nonatomic, readonly) NSUInteger sampleMask;
@property (nonatomic, readonly) float sampleCoverage;
@property (nonatomic, readonly) BOOL sampleCoverageInvert;
@end

// GL_SAMPLE_MASK and GL_SAMPLE_COVERAGE. Without the latter the renderer leaves the coverage at 1, whatever the
// inversion says.
static uint16_t directGLSampleMask(NSUInteger mask, float coverage, bool invert, NSUInteger samples)
{
    if (coverage >= 1.0f)
        return uint16_t(mask);
    const uint32_t covered = (1u << std::lround(std::max(coverage, 0.0f) * float(samples))) - 1u;
    return uint16_t(mask & (invert ? ~covered : covered));
}

static piano_render_pipeline_desc directGLState(const piano_render_pipeline_desc& desc, MTLRenderPipelineDescriptor* source)
{
    auto stated = desc;
    stated.sample_mask = directGLSampleMask(source.sampleMask, source.sampleCoverage, source.sampleCoverageInvert,
                                            desc.samples);
    stated.logic_operation = source.logicOperationEnabled ? u8(source.logicOperation + 1) : 0;
    stated.point_coord_lower_left = source.pointCoordLowerLeft;
    return stated;
}
