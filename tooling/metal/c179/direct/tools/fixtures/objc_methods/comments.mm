// @implementation LineComment
// - (void)fakeLine {}
/* @implementation BlockComment
- (void)fakeBlock {}
@end */

@implementation Visible
/* @end
   - (void)fakeInsideBlock {} */
// + (void)fakeInsideLine {}
- (void)set/* A comment separates the keyword from its colon. */:(int)x
    value:(int)y // { - (void)fakeAfterParameter {} }
{
    // } @end
}
- (void)done {}
@end
