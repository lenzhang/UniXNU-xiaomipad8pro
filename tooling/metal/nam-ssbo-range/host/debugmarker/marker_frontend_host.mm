// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>

typedef struct NmbEncoder NmbEncoder;
typedef struct NmbCommandBuffer NmbCommandBuffer;
extern "C" bool nmb_debug_marker(NmbEncoder *, NmbCommandBuffer *, const char *);
extern "C" NmbCommandBuffer *host_command_buffer_new();
extern "C" void host_command_buffer_free(NmbCommandBuffer *);
extern "C" void host_set_render_open(bool);
extern "C" size_t host_blit_calls();
extern "C" size_t host_refusals();
extern "C" const char *host_last_error();

static int logs;
static NSString *lastError() {
    const char *text = host_last_error();
    return text ? [NSString stringWithUTF8String:text] : @"";
}
#define NBLOG(format, ...) do { \
    ++logs; \
    NSString *line = [NSString stringWithFormat:format, __VA_ARGS__]; \
    fprintf(stderr, "%s\n", line.UTF8String); \
} while (0)
#define ENCODE(code) do { code; } while (0)

// @PRODUCTION_DEBUG_FORMATTER@

@interface NBCommandBuffer : NSObject {
@public
    NmbCommandBuffer *_handle;
    NSMutableArray<NSString *> *_debugGroups;
}
@property(nonatomic) BOOL committed;
- (void)pushDebugGroup:(NSString *)name;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)name;
@end

@implementation NBCommandBuffer
// @PRODUCTION_COMMAND_MARKERS@
@end

int main() {
    @autoreleasepool {
        NmbCommandBuffer *handle = host_command_buffer_new();
        NBCommandBuffer *commands = [NBCommandBuffer new];
        commands->_handle = handle;
        host_set_render_open(true);
        bool exception = false;
        @try {
            [commands pushDebugGroup:@"Weather"];
            [commands insertDebugSignpost:@"animated sky"];
            [commands popDebugGroup];
        } @catch (NSException *error) {
            exception = true;
            fprintf(stderr, "marker call threw: %s\n", error.reason.UTF8String);
        }
        size_t blits = host_blit_calls();
        size_t refusals = host_refusals();
        bool pass = !exception && blits == 0 && refusals == 0 && logs == 0 && commands->_debugGroups.count == 0;
        printf("%s calls=3 exception=%d blit=%zu refusals=%zu logs=%d groups=%lu\n",
               pass ? "PASS" : "FAIL", exception, blits, refusals, logs,
               (unsigned long)commands->_debugGroups.count);
        host_command_buffer_free(handle);
        return pass ? 0 : 1;
    }
}
