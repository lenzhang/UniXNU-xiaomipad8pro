/* SPDX-License-Identifier: MIT */
#import <Metal/Metal.h>
#import <objc/message.h>
#include <cassert>
#include <string>
#include "tex/VideoFormats.hpp"
#include "tex/FormatCaps.hpp"
#include "rop/DirectClear.hpp"

@interface Answers : NSObject
@end
@implementation Answers
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
#include "answers.inc"
@end

static void require(bool ok, const char* why)
{
    if (!ok) {
        fprintf(stderr, "%s\n", why);
        exit(1);
    }
}
int main()
{
    @autoreleasepool {
        auto device = (id<MTLDevice>)[Answers new];
        #include "check.inc"
        const bool four = [device supportsFamily:MTLGPUFamilyMetal4];
        assert([device supportsFamily:MTLGPUFamilyMetal3] && [device supportsFamily:MTLGPUFamilyApple3]);
        assert(![device supportsFamily:MTLGPUFamilyApple4] && [device supportsFeatureSet:(MTLFeatureSet)9]);
        assert(![device supportsFeatureSet:(MTLFeatureSet)11]);
        assert(answers("supportsMTL4CommandQueue") && !answers("supportsTileShaders") &&
               !answers("supportsMeshShaders") && !answers("supportsSparseTextures") &&
               !answers("supportsAtomicWaitNotify") && !answers("supportsSIMDGroupParallelForwardProgress") &&
               !answers("supportsFP8") && !answers("supportsTextureMultifetch"));

        using namespace piano::a830::tex;
        const auto layout = TextureLayout::create({.format = Format::rgba8_unorm, .mode = LayoutMode::ubwc,
                                                   .width = 256, .height = 128});
        const auto plane = layout.subresource(0, 0);
        assert(!answers("supportsLossyCompression") && plane.flag_bytes && plane.flag_offset + plane.flag_bytes <= plane.offset);
        assert(lossless_2d_format(format_info(Format::rgba8_unorm)));
        assert(!lossless_2d_format(format_info(Format::rgba16_float)));
        assert(copy_format(8, false) == Format::rg32_uint);
        const auto y = video_codec(Format::ycbcr10_420_2p_packed);
        assert(!answers("supportsYCBCRPackedFormats12") && !answers("supportsYCBCRFormats12"));
        assert(y && y->ten_bit && y->elements(0, 7) == 3 && y->elements(1, 7) == 3 && y->rows(1, 5) == 3);
        // P012 is a pair of 16-bit carrier views. Odd widths round only the chroma plane.
        const auto luma = planeProjection('P012', 0, Aspect::all);
        const auto uv = planeProjection('P012', 1, Aspect::all);
        assert(luma && uv && luma->physical == Format::r16_unorm && uv->physical == Format::rg16_unorm);
        const auto chroma = TextureLayout::create({.format = uv->physical, .width = 4, .height = 3,
                                                   .linear_import = LinearImport{256, 512, 'P012', 1}});
        const auto encoding = chroma.encoding();
        assert(encoding.width(7) == 4 && encoding.height(5) == 3 && chroma.logical_end() == 1040);
        assert(encoding.valid_bits == 12 && encoding.lsb == 4);
        uint64_t sum = 0;
        for (unsigned i = 0; i < 4096; ++i) {
            const auto word = piano::a830::rop::pack_unorm(double(i) / 4095, encoding.valid_bits) << encoding.lsb;
            assert(word == i * 16);
            sum += word;
        }
        assert(sum == 134184960);
        printf("P012 sum=%llu ", (unsigned long long)sum);
        printf("families=%ld/6002 Metal4=%d legacy=2 UBWC=%llu packed10=3/3/3\n",
               long(yes), four, (unsigned long long)plane.flag_bytes);
    }
}
