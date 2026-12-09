// SPDX-License-Identifier: GPL-2.0-or-later
// Host bridge for the production 0155 helper and the render-pipeline refusal block.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <atomic>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

@interface NBLibrary : NSObject
@property(nonatomic,retain) NSData *data;
@end
@implementation NBLibrary
- (const uint8_t *)bytes { return (const uint8_t *)self.data.bytes; }
- (NSUInteger)length { return self.data.length; }
@end

@interface NBFunction : NSObject
@property(nonatomic,copy) NSString *name;
@property(nonatomic,retain) NBLibrary *library;
@end
@implementation NBFunction
- (MTLFunctionType)functionType { return MTLFunctionTypeFragment; }
@end

@interface NBForeignFunction : NSObject
@property(nonatomic,copy) NSString *name;
@end
@implementation NBForeignFunction
- (MTLFunctionType)functionType { return MTLFunctionTypeFragment; }
@end

static NSString *gLastError;
static std::atomic<unsigned> gStitchMade{3},gStitchFailed{1};
static const char gCompilerLoaded[]="host";
static NSMutableArray<NSString *> *gLogs;
static NSString *lastError(void) { return gLastError; }
static NSError *nbError(NSString *text) {
 return [NSError errorWithDomain:@"NAMStitchDumpTest" code:319 userInfo:@{NSLocalizedDescriptionKey:text}];
}
static void testLog(NSString *text) { [gLogs addObject:text]; }
static void noteProblem(NSString *text) { testLog(text); }
#define NBLOG(format, ...) testLog([NSString stringWithFormat:format, ##__VA_ARGS__])
// This macOS Foundation may ignore TMPDIR in NSTemporaryDirectory; keep the production call but give the host test a controllable stub.
static NSString *testTemporaryDirectory(void) {
 const char *path=getenv("TMPDIR");
 return path?[NSString stringWithUTF8String:path]:@"/tmp/";
}
#define NSTemporaryDirectory testTemporaryDirectory

// @PRODUCTION_STITCH_HELPER@

static id renderRefusalBefore(MTLRenderPipelineDescriptor *d,NSError **error) {
 void *handle=nullptr;
 (void)handle;
// @PRODUCTION_BEFORE_REFUSAL@
 return (id)@"unexpected pipeline";
}

static id renderRefusalAfter(MTLRenderPipelineDescriptor *d,NSError **error) {
 void *handle=nullptr;
 (void)handle;
// @PRODUCTION_AFTER_REFUSAL@
 return (id)@"unexpected pipeline";
}

static NBFunction *testFunction(NSString *name,NSString *contents) {
 NBLibrary *library=[NBLibrary new];
 library.data=[contents dataUsingEncoding:NSUTF8StringEncoding];
 NBFunction *function=[NBFunction new];
 function.name=name;
 function.library=library;
 return function;
}

static MTLRenderPipelineDescriptor *testDescriptor(bool unusual) {
 MTLRenderPipelineDescriptor *d=[MTLRenderPipelineDescriptor new];
 d.fragmentFunction=(id<MTLFunction>)testFunction(@"custom_effect_fragment",@"MTLB fragment bytes");
 MTLLinkedFunctions *links=[MTLLinkedFunctions new];
 NBFunction *publicFunction=testFunction(@"public_fn",@"MTLB public linked bytes");
 NBForeignFunction *foreign=[NBForeignFunction new];
 foreign.name=@"foreign/name";
 NSString *privateName=unusual?[@"bad/:" stringByAppendingString:[[@"" stringByPaddingToLength:70 withString:@"x" startingAtIndex:0] stringByAppendingString:@"!"]]:@"custom_fn";
 NBFunction *privateFunction=testFunction(privateName,@"MTLB stitched private bytes");
 links.functions=@[(id<MTLFunction>)publicFunction,(id<MTLFunction>)foreign];
 links.privateFunctions=@[(id<MTLFunction>)privateFunction];
 d.fragmentLinkedFunctions=links;
 return d;
}

static void printError(NSError *error) {
 printf("domain=%s\ncode=%ld\n",error.domain.UTF8String,(long)error.code);
 for(NSString *line in gLogs)printf("log=%s\n",line.UTF8String);
 printf("error=%s\n",error.localizedDescription.UTF8String);
}

static int collideIndex(void) {
 NSString *directory=[NSTemporaryDirectory() stringByAppendingPathComponent:@"nam-stitched"];
 if(mkdir(directory.fileSystemRepresentation,0700) && errno!=EEXIST)return 1;
 NSString *path=[directory stringByAppendingPathComponent:[NSString stringWithFormat:@"%d-1.txt",getpid()]];
 int fd=open(path.fileSystemRepresentation,O_WRONLY|O_CREAT|O_EXCL,0600);
 if(fd<0)return 1;
 if(write(fd,"keep",4)!=4){close(fd);return 1;}
 return close(fd)!=0;
}

int main(int argc,char **argv) {
 @autoreleasepool {
  if(argc!=3)return 2;
  bool after=!strcmp(argv[1],"after");
  if(!after && strcmp(argv[1],"before"))return 2;
  bool unusual=!strcmp(argv[2],"names");
  bool signature=strcmp(argv[2],"other")!=0;
  gLastError=signature?@"render pipeline: Compile(InvalidDescriptor(LinkedFunction { name: \"custom_fn\", problem: Signature }))":
      @"render pipeline: Compile(InvalidDescriptor(LinkedFunction { name: \"custom_fn\", problem: Type }))";
  if(!strcmp(argv[2],"cap")) {
   for(unsigned i=0;i<10;i++) {
    gLogs=[NSMutableArray array];
    MTLRenderPipelineDescriptor *d=testDescriptor(false);
    NSError *error=nil;
    id state=renderRefusalAfter(d,&error);
    if(state){fprintf(stderr,"FAIL: cap refusal returned a pipeline\n");return 1;}
    printf("error=%s\n",error.localizedDescription.UTF8String);
   }
   return 0;
  }
  if(!strcmp(argv[2],"index-collision") && collideIndex()) {
   fprintf(stderr,"FAIL: could not make the index collision fixture\n");return 1;
  }
  gLogs=[NSMutableArray array];
  MTLRenderPipelineDescriptor *d=testDescriptor(unusual);
  NSError *error=nil;
  id state=after?renderRefusalAfter(d,&error):renderRefusalBefore(d,&error);
  if(state){fprintf(stderr,"FAIL: refusal returned a pipeline\n");return 1;}
  if(!error){fprintf(stderr,"FAIL: refusal returned no NSError\n");return 1;}
  printError(error);
  return 0;
 }
}
