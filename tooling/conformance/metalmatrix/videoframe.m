/* SPDX-License-Identifier: MIT */
// A decoded H.264 frame through the 420v / 420f video texture (MTL 500), against the rule Apple's texture unit follows:
// chroma interpolated from where the decoder says it sits, the surface's matrix, a clamp to 0..1, and only then the
// sampler's filter.
//   videoframe make CLIP.mov   writes a 640x360, 12-frame clip of moving coloured shapes (run it on the Mac)
//   videoframe CLIP.mov        decodes it, draws every frame at 1.5 times its size and compares each pixel
// clang -fobjc-arc -O2 videoframe.m -o videoframe -framework Foundation -framework Metal -framework AVFoundation \
//   -framework CoreMedia -framework CoreVideo -framework IOSurface -framework CoreGraphics
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <math.h>
#include <stdio.h>

enum { W = 640, H = 360, FRAMES = 12, OUT_W = W * 3 / 2, OUT_H = H * 3 / 2 };
static const double LIMIT = 0.012; // the limit of the cap.ycbcr.420v and .420f rows

static int fail(const char* what, NSError* error)
{
    printf("VIDEOFRAME FAIL %s: %s\n", what, error.localizedDescription.UTF8String ?: "no reason given");
    return 1;
}

static int make(NSURL* url)
{
    [NSFileManager.defaultManager removeItemAtURL:url error:nil];
    NSError* error = nil;
    AVAssetWriter* writer = [AVAssetWriter assetWriterWithURL:url fileType:AVFileTypeQuickTimeMovie error:&error];
    if (!writer) return fail("writer", error);
    NSDictionary* settings = @{AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @(W), AVVideoHeightKey: @(H),
        AVVideoColorPropertiesKey: @{AVVideoColorPrimariesKey: AVVideoColorPrimaries_ITU_R_709_2,
            AVVideoTransferFunctionKey: AVVideoTransferFunction_ITU_R_709_2, AVVideoYCbCrMatrixKey: AVVideoYCbCrMatrix_ITU_R_709_2}};
    AVAssetWriterInput* input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
    AVAssetWriterInputPixelBufferAdaptor* adaptor = [AVAssetWriterInputPixelBufferAdaptor
        assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
        sourcePixelBufferAttributes:@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
                                      (id)kCVPixelBufferWidthKey: @(W), (id)kCVPixelBufferHeightKey: @(H)}];
    [writer addInput:input];
    if (![writer startWriting]) return fail("start", writer.error);
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (int f = 0; f < FRAMES; ++f) {
        CVPixelBufferRef buffer = NULL;
        CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_32BGRA, NULL, &buffer);
        CVPixelBufferLockBaseAddress(buffer, 0);
        uint8_t* bytes = CVPixelBufferGetBaseAddress(buffer);
        const size_t pitch = CVPixelBufferGetBytesPerRow(buffer);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                const double dx = x - 160 - 24 * f, dy = y - 180;
                const int disc = dx * dx + dy * dy < 90 * 90, bar = ((x + 8 * f) / 40) & 7;
                uint8_t* p = bytes + y * pitch + 4 * x;
                p[0] = disc ? 30 : y < 120 ? (bar & 1 ? 230 : 20) : x * 255 / W;
                p[1] = disc ? 40 : y < 120 ? (bar & 2 ? 230 : 20) : y * 255 / H;
                p[2] = disc ? 235 : y < 120 ? (bar & 4 ? 230 : 20) : 255 - x * 255 / W;
                p[3] = 255;
            }
        CVPixelBufferUnlockBaseAddress(buffer, 0);
        while (!input.readyForMoreMediaData) usleep(1000);
        const BOOL ok = [adaptor appendPixelBuffer:buffer withPresentationTime:CMTimeMake(f, 30)];
        CVPixelBufferRelease(buffer);
        if (!ok) return fail("append", writer.error);
    }
    [input markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    if (writer.status != AVAssetWriterStatusCompleted) return fail("finish", writer.error);
    printf("VIDEOFRAME made %s\n", url.path.UTF8String);
    return 0;
}

static NSString* const source = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 position [[position]]; float2 uv; };\n"
    "vertex V vs(uint i [[vertex_id]]) { float2 p(i == 1 ? 3 : -1, i == 2 ? 3 : -1); return {float4(p, 0, 1), float2(p.x + 1, 1 - p.y) / 2}; }\n"
    "fragment float4 fs(V v [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
    "  constexpr sampler s(filter::linear, address::clamp_to_edge); return t.sample(s, v.uv); }\n";

// The RGB of every texel, from the decoded bytes.
static void texels(CVPixelBufferRef frame, NSUInteger matrix, NSString* place, float* rgb)
{
    const double sx = [place hasSuffix:@"Left"] ? 0 : 0.5, sy = [place hasPrefix:@"Top"] ? 0 : [place hasPrefix:@"Bottom"] ? 1 : 0.5;
    const int full = !(matrix & 1); // 5/6 BT.601, 7/8 BT.709, 9/10 BT.2020, video range then full range
    const double kr = matrix < 7 ? 0.299 : matrix < 9 ? 0.2126 : 0.2627, kb = matrix < 7 ? 0.114 : matrix < 9 ? 0.0722 : 0.0593;
    const uint8_t* luma = CVPixelBufferGetBaseAddressOfPlane(frame, 0);
    const uint8_t* chroma = CVPixelBufferGetBaseAddressOfPlane(frame, 1);
    const size_t lp = CVPixelBufferGetBytesPerRowOfPlane(frame, 0), cp = CVPixelBufferGetBytesPerRowOfPlane(frame, 1);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const double u = (x - sx) / 2, w = (y - sy) / 2, fx = u - floor(u), fy = w - floor(w);
            const int xa = MAX((int)floor(u), 0), xb = MIN((int)floor(u) + 1, W / 2 - 1);
            const int ya = MAX((int)floor(w), 0), yb = MIN((int)floor(w) + 1, H / 2 - 1);
            double c[2];
            for (int i = 0; i < 2; ++i)
                c[i] = (1 - fy) * ((1 - fx) * chroma[ya * cp + xa * 2 + i] + fx * chroma[ya * cp + xb * 2 + i]) +
                       fy * ((1 - fx) * chroma[yb * cp + xa * 2 + i] + fx * chroma[yb * cp + xb * 2 + i]);
            const double l = full ? luma[y * lp + x] / 255.0 : (luma[y * lp + x] - 16) / 219.0;
            const double cb = (c[0] - 128) / (full ? 255.0 : 224.0), cr = (c[1] - 128) / (full ? 255.0 : 224.0);
            const double r = l + 2 * (1 - kr) * cr, b = l + 2 * (1 - kb) * cb, g = (l - kr * r - kb * b) / (1 - kr - kb);
            const double v[3] = {r, g, b};
            for (int i = 0; i < 3; ++i) rgb[3 * (y * W + x) + i] = (float)MIN(MAX(v[i], 0), 1);
        }
}

static double compare(const float* got, const float* rgb, NSUInteger* outside)
{
    double worst = 0;
    for (int y = 0; y < OUT_H; ++y)
        for (int x = 0; x < OUT_W; ++x) {
            const double u = (x + 0.5) / 1.5 - 0.5, v = (y + 0.5) / 1.5 - 0.5;
            const int x0 = (int)floor(u), y0 = (int)floor(v);
            const double fx = u - x0, fy = v - y0;
            const int xa = MIN(MAX(x0, 0), W - 1), xb = MIN(x0 + 1, W - 1), ya = MIN(MAX(y0, 0), H - 1), yb = MIN(y0 + 1, H - 1);
            double error = 0;
            for (int i = 0; i < 3; ++i) {
                const double want = (1 - fy) * ((1 - fx) * rgb[3 * (ya * W + xa) + i] + fx * rgb[3 * (ya * W + xb) + i]) +
                                    fy * ((1 - fx) * rgb[3 * (yb * W + xa) + i] + fx * rgb[3 * (yb * W + xb) + i]);
                error = MAX(error, fabs(want - got[4 * (y * OUT_W + x) + i]));
            }
            worst = MAX(worst, error);
            *outside += !(error <= LIMIT);
        }
    return worst;
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "make")) return make([NSURL fileURLWithPath:@(argv[2])]);
        if (argc != 2) return fail("usage: videoframe [make] CLIP.mov", nil);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError* error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) return fail("library", error);
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [library newFunctionWithName:@"vs"];
        pd.fragmentFunction = [library newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!pipeline) return fail("pipeline", error);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor* td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                                                      width:OUT_W height:OUT_H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        id<MTLBuffer> output = [device newBufferWithLength:OUT_W * OUT_H * 16 options:MTLResourceStorageModeShared];
        float* rgb = malloc(W * H * 3 * sizeof(float));
        printf("VIDEOFRAME device %s\n", device.name.UTF8String);

        int bad = 0;
        const OSType codes[2] = {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange};
        for (int k = 0; k < 2; ++k) {
            AVURLAsset* asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(argv[1])] options:nil];
            dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
            __block AVAssetTrack* track = nil;
            [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack*>* tracks, NSError* problem) {
                (void)problem;
                track = tracks.firstObject;
                dispatch_semaphore_signal(loaded);
            }];
            dispatch_semaphore_wait(loaded, DISPATCH_TIME_FOREVER);
            AVAssetReader* reader = track ? [AVAssetReader assetReaderWithAsset:asset error:&error] : nil;
            if (!reader) return fail("reader", error);
            AVAssetReaderTrackOutput* frames = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                outputSettings:@{(id)kCVPixelBufferPixelFormatTypeKey: @(codes[k]), (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                                 (id)kCVPixelBufferMetalCompatibilityKey: @YES}];
            [reader addOutput:frames];
            if (![reader startReading]) return fail("decode", reader.error);
            NSUInteger count = 0, outside = 0, matrix = 0;
            NSString* place = nil;
            double worst = 0, gpu = 0;
            CMSampleBufferRef sample;
            while ((sample = [frames copyNextSampleBuffer])) @autoreleasepool {
                CVPixelBufferRef frame = CMSampleBufferGetImageBuffer(sample);
                if (!frame) { CFRelease(sample); continue; }
                MTLTextureDescriptor* video = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500
                                                                                                 width:W height:H mipmapped:NO];
                video.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> texture = [device newTextureWithDescriptor:video iosurface:CVPixelBufferGetIOSurface(frame) plane:0];
                if (!texture) return fail("MTL 500 texture over the decoded frame", nil);
                matrix = ((NSUInteger (*)(id, SEL))objc_msgSend)(texture, sel_registerName("colorSpaceConversionMatrix"));
                if (matrix < 5 || matrix > 10 || (matrix & 1) != (k == 0)) {
                    printf("matrix %lu for frame format %d\n", (unsigned long)matrix, k);
                    return fail("matrix", nil);
                }
                place = CFBridgingRelease(IOSurfaceCopyValue(CVPixelBufferGetIOSurface(frame), CFSTR("IOSurfaceChromaLocationTopField")));
                id<MTLCommandBuffer> commands = [queue commandBuffer];
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
                [encoder setRenderPipelineState:pipeline];
                [encoder setFragmentTexture:texture atIndex:0];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [encoder endEncoding];
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(OUT_W, OUT_H, 1) toBuffer:output destinationOffset:0
                     destinationBytesPerRow:OUT_W * 16 destinationBytesPerImage:OUT_W * OUT_H * 16];
                [blit endEncoding];
                [commands commit];
                [commands waitUntilCompleted];
                if (commands.status != MTLCommandBufferStatusCompleted) return fail("command buffer", commands.error);
                gpu += commands.GPUEndTime - commands.GPUStartTime;
                CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
                texels(frame, matrix, place, rgb);
                CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
                worst = MAX(worst, compare(output.contents, rgb, &outside));
                ++count;
                CFRelease(sample);
            }
            if (reader.status != AVAssetReaderStatusCompleted) return fail("decode", reader.error);
            const int ok = count == FRAMES && !outside;
            bad += !ok;
            printf("VIDEOFRAME %s %s matrix=%lu chroma=%s frames=%lu worst=%.5f limit=%.3f outside=%lu/%lu gpu_ms_per_frame=%.2f\n", ok ? "OK" : "WRONG",
                   k ? "420f" : "420v", (unsigned long)matrix, place.UTF8String ?: "none", (unsigned long)count, worst, LIMIT, (unsigned long)outside,
                   (unsigned long)(count * OUT_W * OUT_H), count ? gpu * 1000 / count : 0);
        }
        return bad ? 1 : 0;
    }
}
