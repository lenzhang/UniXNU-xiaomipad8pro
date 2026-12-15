@implementation Encoder
#if 0
- (void)disabled {
#elif WIDE
- (void)wide {
#else
- (void)narrow {
#endif
    [self finish];
}
- (void)finish {}
@end
