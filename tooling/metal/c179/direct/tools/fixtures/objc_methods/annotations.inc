@implementation Resource
+ (id)create NS_RETURNS_RETAINED
    __attribute__((annotate("label: with {braces}")))
{
    return nil;
}
- (id)setObject:(id) __attribute__((ns_consumed))object
       callback:(void (^ __attribute__((noescape)))(id))callback
    NS_SWIFT_NAME(set(object:callback:))
{
    return object;
}
- (id) __attribute__((ns_returns_retained)) copyObject { return nil; }
@end
