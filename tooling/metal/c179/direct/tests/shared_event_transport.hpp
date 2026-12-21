/* SPDX-License-Identifier: MIT */
#pragma once

#include "render/DirectRenderMock.hpp"

namespace piano::a830::render::test {

// These fixtures have no GPU advancing the ring. Complete accepted render
// jobs so a client that only registers a handler can observe the fence by poll.
inline IOReturn callWithRenderProgress(GraphicsMock& io, uint32_t method, const void* in,
                                       size_t inBytes, void* out, size_t* outBytes)
{
    const auto status = io.call(method, in, inBytes, out, outBytes);
    if (method == NativeAdrenoMethodSubmitManifest && status == kIOReturnSuccess)
        io.retire_all();
    return status;
}

} // namespace piano::a830::render::test
