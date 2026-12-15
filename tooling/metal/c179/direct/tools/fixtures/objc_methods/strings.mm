static const char *outside = R"objc(
@implementation Fake
- (void)fakeOutside {}
@end
)objc";

@implementation Visible
- (void)write
{
    const char *c = "escaped quote: \" } @end - (void)fakeC {}";
    id objc = @"} @end + (void)fakeObjC {}";
    char brace = '}';
    int number = 1'000;
    const char *raw = u8R"objc(
}
@end
#if 0
- (void)fakeRaw {}
)objc";
}
- (void)done {}
@end
