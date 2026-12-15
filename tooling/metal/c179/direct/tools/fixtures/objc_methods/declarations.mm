@protocol Runner
- (void)protocolOnly;
+ (id)protocolFactory;
@end

@interface RunnerImpl : NSObject <Runner>
- (void)interfaceOnly;
- (void)run;
@end

@implementation RunnerImpl
- (void)run {}
@end

@interface RunnerImpl (Extra)
- (void)categoryOnly;
@end
