@implementation Derived : Base {
    struct State {
        int value;
    } state;
}
- (int)value { return state.value; }
@end

@implementation Counter {
    int count;
}
- (int)count { return count; }
@end
