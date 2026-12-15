#define ARG_CONSUMED __attribute__((ns_consumed))
@implementation Resource
- (void)take:(id) ARG_CONSUMED x other:(int)y {}
@end
