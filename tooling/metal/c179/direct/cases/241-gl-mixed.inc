/* SPDX-License-Identifier: MIT */
// dm-241: OpenGL and Metal draw one IOSurface, OpenGL clears depth and stencil in the middle of its drawing, and the
// recorded stream has to give the pixels a Mac's GPU gives; the Metal 4 calls of a Vulkan driver,
// shadow lookups outside a draw's slots, parallel render encoders and viewport arrays (tooling/metal/direct-a830/tests/slim-core).
#define GL_SILENCE_DEPRECATION 1
#include "tests/slim-core/gl_mixed.inc"
#include "tests/slim-core/gl_mixed_oracle.inc"
#include "tests/slim-core/metal4_client.inc"
#include "tests/slim-core/compared_samplers.inc"
#include "tests/slim-core/parallel_encoders.inc"
#include "tests/slim-core/viewport_arrays.inc"
#include "tests/slim-core/local_imports.inc"

static void dm241(id<MTLDevice> device, char** argv)
{
    (void)argv;
    unsigned failures = glMixed::replay(device);
    if (@available(macOS 26.0, *))
        failures += metal4Client::run(device);
    failures += comparedSamplers::run(device);
    failures += parallelEncoders::run(device);
    failures += viewportArrays::run(device);
    failures += localImports::run(device, getenv("PIANO_MIPMAP_METALLIB"));
    require(!failures, "dm241: an ordinary operation of Metal");
}
