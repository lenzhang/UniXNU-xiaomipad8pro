/* SPDX-License-Identifier: MIT */
/* The standalone graphics host library has no render runtime capture. These are
 * the same no-ops the runtime methods take when no capture is active. */
#include "../render/DirectRuntimeTrace.hpp"

namespace piano::a830::render {

void RuntimeTrace::pipeline_created(std::shared_ptr<const PipelineTrace>)
{
}

void RuntimeTrace::pipeline_prepared(std::shared_ptr<const PipelineTrace>, gfx::Program,
                                     std::span<const gfx::GpuRange>)
{
}

} // namespace piano::a830::render
