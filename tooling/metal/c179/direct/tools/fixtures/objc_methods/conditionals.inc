#define UNUSED_DEFINITION \
    @implementation MacroHidden \
    - (void)fromMacro {} \
    @end

# if /* comment */ 0
@implementation Disabled
- (void)hidden {}
# ifdef NESTED
- (void)alsoHidden {}
# else
- (void)stillHidden {}
# endif
@end
# endif

@implementation Visible
#if 0
- (void)disabled {} }
@end
#elif 0
- (void)alsoDisabled {}
#else
+ (void)enabled {}
#endif
- (void)afterGuard
{
#if 0
    } @end
#endif
}
@end
