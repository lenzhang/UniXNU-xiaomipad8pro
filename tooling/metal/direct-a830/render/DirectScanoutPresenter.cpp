/* SPDX-License-Identifier: MIT */
#include "DirectScanoutPresenter.hpp"
#include "DirectRenderTransport.hpp"

#include <cstring>
#include <stdexcept>

namespace piano::a830::present {

DirectScanoutPresenter::DirectScanoutPresenter(Engine& engine, std::span<const std::byte> kernels)
    : engine_(engine), kernels_(kernels.begin(), kernels.end())
{
}

void DirectScanoutPresenter::execute(const Plan& plan, const Surface& surface,
                                     const render::BufferView& source, const Buffer& scanout)
{
    if (plan.action == Action::kDirectDpuFlip)
        return;
    if (plan.action == Action::kRefused || !scanout)
        throw std::invalid_argument("missing direct compute scanout destination");
    const auto& dispatch = plan.dispatch;
    const auto& params = dispatch.params;
    const bool half = plan.action == Action::kDirectGpuConvertRgba16f;
    const auto extent = render::detail::range(source);
    if (surface.alloc_size > extent.bytes ||
        !rows_fit(surface.alloc_size, surface.offset, params.src_stride_bytes,
                  uint64_t(params.width) * (half ? 8 : 4), params.height) ||
        !rows_fit(scanout.size(), 0, params.dst_stride_bytes, uint64_t(params.width) * 4, params.height))
        throw std::invalid_argument("direct scanout rows exceed a resident range");
    const uint64_t start = extent.iova + surface.offset;
    const uint64_t bytes = surface.alloc_size - surface.offset;
    if (start < scanout.gpu_address() + scanout.size() &&
        scanout.gpu_address() < start + bytes)
        throw std::invalid_argument("direct scanout aliases the rendered surface");

    std::lock_guard lock(mutex_);
    const auto slot = unsigned(half) * 2 + unsigned(dispatch.threads == kWave64Tile);
    auto& pipeline = pipelines_[slot];
    if (!pipeline) {
        pipeline = engine_.compile_air(kernels_,
            half ? "direct_scanout_rgba16f_to_bgrx8" : "direct_scanout_opaque_bgra8", dispatch.threads);
    }
    auto source_owner = std::make_shared<render::RenderBuffer>(source.buffer);
    auto gpu_source = engine_.borrow_buffer(start, size_t(bytes), std::move(source_owner), true);
    auto uniform = engine_.allocate(sizeof(params));
    std::memcpy(uniform.contents().data(), &params, sizeof(params));
    std::vector<Binding> bindings{{0, gpu_source, 0, gpu_source.size()},
                                  {1, scanout, 0, scanout.size()},
                                  {3, uniform, 0, uniform.size()}};
    if (half) {
        auto& table = half_codes_[plan.half_encoded];
        if (!table) {
            std::vector<uint32_t> codes(65536);
            build_half_codes(plan.half_encoded, std::span<uint32_t, 65536>(codes.data(), codes.size()));
            table = engine_.allocate(codes.size() * sizeof(uint32_t));
            std::memcpy(table.contents().data(), codes.data(), table.size());
        }
        bindings.push_back({2, table, 0, table.size()});
    }
    const auto completion = engine_.dispatch(pipeline, bindings, dispatch.groups);
    if (!engine_.wait(completion))
        throw std::runtime_error("direct scanout conversion did not retire");
}

} // namespace piano::a830::present
