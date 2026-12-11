/* SPDX-License-Identifier: MIT */
#pragma once

#include "DirectRenderEngine.hpp"

#include <mutex>

namespace piano::a830::present {

// The display owner provides a direct compute engine on the render connection
// with a disjoint, upper IOVA partition. The display's scanout is already
// mapped there. Its DPU flip runs through PresentRequest::swap.
class DirectScanoutPresenter {
public:
    DirectScanoutPresenter(Engine& engine, std::span<const std::byte> kernels);
    void execute(const Plan& plan, const Surface& surface,
                 const render::BufferView& source, const Buffer& scanout);

private:
    Engine& engine_;
    std::vector<std::byte> kernels_;
    std::mutex mutex_;
    std::array<Pipeline, 4> pipelines_;
    std::array<Buffer, 2> half_codes_;
};

} // namespace piano::a830::present
