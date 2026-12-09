// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>

typedef struct NmbEncoder NmbEncoder;
// @PRODUCTION_IMAGEBLOCK_EXPORT@
extern "C" NmbEncoder *host_compute_new();
extern "C" void host_compute_free(NmbEncoder *);
extern "C" bool host_last_call(NmbEncoder *, uint64_t *, uint64_t *);
extern "C" void host_extent(NmbEncoder *, uint32_t *, uint32_t *);
extern "C" const char *host_last_error();

static int logs;
#define ENCODE(...) do { __VA_ARGS__; } while (0)

@interface NBComputeEncoder : NSObject {
@public
    NmbEncoder *_handle;
}
- (NmbEncoder *)handle;
- (bool)check:(bool)ok what:(const char *)what;
// A declaration only: respondsToSelector still tests the production implementation.
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height;
@end

@implementation NBComputeEncoder
- (NmbEncoder *)handle { return _handle; }
- (bool)check:(bool)ok what:(const char *)what {
    if (!ok) {
        ++logs;
        fprintf(stderr, "native-metal: %s refused: %s\n", what, host_last_error());
    }
    return ok;
}
// @PRODUCTION_IMAGEBLOCK_METHOD@
@end

int main() {
    @autoreleasepool {
        NmbEncoder *handle = host_compute_new();
        NBComputeEncoder *encoder = [NBComputeEncoder new];
        encoder->_handle = handle;
        SEL selector = @selector(setImageblockWidth:height:);
        bool responds = [encoder respondsToSelector:selector];
        if (!responds) {
            printf("FAIL selector=0 missing=1\n");
            host_compute_free(handle);
            return 1;
        }
        const NSUInteger sizes[][2] = {{32, 32}, {16, 32}, {0, 5}, {17, 32}};
        const uint32_t extents[][2] = {{32, 32}, {16, 32}, {1, 1}, {32, 32}};
        bool pass = true;
        for (int i = 0; i < 4; ++i) {
            [encoder setImageblockWidth:sizes[i][0] height:sizes[i][1]];
            uint64_t w = 0, h = 0;
            uint32_t ew = 0, eh = 0;
            bool recorded = host_last_call(handle, &w, &h);
            host_extent(handle, &ew, &eh);
            pass &= recorded && w == sizes[i][0] && h == sizes[i][1];
            pass &= ew == extents[i][0] && eh == extents[i][1];
            printf("call %lux%lu extent %ux%u recorded=%d\n",
                   (unsigned long)w, (unsigned long)h, ew, eh, recorded);
        }
        [encoder setImageblockWidth:64 height:64];
        uint32_t ew = 0, eh = 0;
        host_extent(handle, &ew, &eh);
        const char *error = host_last_error();
        pass &= logs == 1 && error && strstr(error, "Invalid") != nullptr;
        pass &= ew == 32 && eh == 32;
        printf("Invalid 64x64 logs=%d extent=%ux%u error=%s\n", logs, ew, eh, error ?: "");
        printf("%s selector=1 calls=5 logs=%d\n", pass ? "PASS" : "FAIL", logs);
        host_compute_free(handle);
        return pass ? 0 : 1;
    }
}
