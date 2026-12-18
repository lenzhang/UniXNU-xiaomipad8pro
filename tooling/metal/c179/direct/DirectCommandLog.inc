/* SPDX-License-Identifier: MIT */
// Diagnostic annotations for Direct command buffers: nested debug groups, signposts and a bounded
// command log ring. A log record starts with four u32 fields (size, level, format, argument count)
// followed by u64 values, matching the Metal log-state record shape. Overflow is reported without
// writing past the ring.

struct DirectDebugFrame {
    NSString* label;
    NSUInteger index; // The encoder ordinal active when the group was pushed.
};

enum DirectDebugLevel : uint32_t {
    DirectDebugLevelPush = 1,
    DirectDebugLevelPop = 2,
    DirectDebugLevelSignpost = 3,
};

// A frame is keyed by an ordered token so a pop matches the most recent push, including nesting.
struct DirectDebugStack {
    std::vector<DirectDebugFrame> frames;
    NSUInteger depth = 0;

    void push(NSString* label, NSUInteger index)
    {
        frames.push_back({[label copy], index});
        ++depth;
    }
    // Pops the most recent frame. An unbalanced pop leaves the stack intact and reports nothing
    // to the GPU: annotations never change execution.
    BOOL pop()
    {
        if (frames.empty())
            return NO;
        frames.pop_back();
        --depth;
        return YES;
    }
    // Labels still open at this point, innermost last, for the error report.
    NSArray<NSString*>* openLabels() const
    {
        NSMutableArray* labels = [NSMutableArray array];
        for (const auto& frame : frames)
            [labels addObject:frame.label];
        return labels;
    }
};

// The record header mirrors MTLLogState's shader-log record: four u32 fields followed by the
// argument values. The token identifies an annotation; the depth preserves nesting order.
struct DirectLogRecord {
    uint32_t size = 0, level = 0, format = 0, argumentCount = 0;
    std::array<uint64_t, 2> values{};
};

struct DirectLogRing {
    static constexpr NSUInteger capacity = 64;
    std::array<DirectLogRecord, capacity> records;
    NSUInteger used = 0;
    NSUInteger overflow = 0;

    bool append(uint32_t level, uint32_t format, std::initializer_list<uint64_t> values)
    {
        if (used == capacity) {
            ++overflow; // Report the overflow without writing past the ring.
            return false;
        }
        auto& record = records[used++];
        record.level = level;
        record.format = format;
        record.argumentCount = uint32_t(values.size());
        record.size = uint32_t(sizeof(record) + values.size() * sizeof(uint64_t));
        size_t index = 0;
        for (uint64_t value : values)
            record.values[index++] = value;
        return true;
    }
    void reset() { used = 0; }
};

// Encoder execution status for a failed command buffer, in recording order.
@interface NAMDirectEncoderInfo : NSObject <MTLCommandBufferEncoderInfo>
- (instancetype)initWithLabel:(NSString*)label signposts:(NSArray<NSString*>*)signposts
                   errorState:(MTLCommandEncoderErrorState)state;
@end

@implementation NAMDirectEncoderInfo {
    NSString* _label;
    NSArray<NSString*>* _debugSignposts;
    MTLCommandEncoderErrorState _errorState;
}
- (instancetype)initWithLabel:(NSString*)label signposts:(NSArray<NSString*>*)signposts
                   errorState:(MTLCommandEncoderErrorState)state
{
    if ((self = [super init])) {
        _label = [label copy];
        _debugSignposts = [signposts copy] ?: @[];
        _errorState = state;
    }
    return self;
}
- (NSString*)label { return _label; }
- (NSArray<NSString*>*)debugSignposts { return _debugSignposts; }
- (MTLCommandEncoderErrorState)errorState { return _errorState; }
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector
{
    return [super methodSignatureForSelector:selector] ?: directProtocolSignature(self, selector);
}
- (void)forwardInvocation:(NSInvocation*)invocation
{
    forwardUnsupportedDirectInvocation(invocation);
}
@end
