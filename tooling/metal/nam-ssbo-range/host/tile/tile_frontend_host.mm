// SPDX-License-Identifier: MIT
// The production tile wiring (frontend 0156 and bridge tile-functions-installed.patch) against a stand-in runtime.
// The production blocks arrive from test-tile-host.py at the @PRODUCTION@ marks; everything else here stands in for
// the frontend's own helpers. No translation, compilation or GPU execution happens here.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <array>
#include <stdarg.h>
#include <string.h>
#include <atomic>
#include <vector>
#include "bridge/NativeMetalObjects.h"

// The stand-in runtime's handles and readings (tile_bridge_host.rs).
extern "C" NmbDevice *host_device_new();
extern "C" NmbCommandBuffer *host_command_buffer_new();
extern "C" NmbFunction *host_function_new(uint64_t);
extern "C" NmbBuffer *host_buffer_new(uint64_t);
extern "C" NmbTexture *host_texture_new(uint64_t);
extern "C" NmbSampler *host_sampler_new(uint64_t);
extern "C" void host_reset();
extern "C" bool host_set_tile_state(NmbEncoder *,bool);
extern "C" void host_refuse_pipeline(const char *);
extern "C" uint64_t host_pipeline_field(size_t);
extern "C" const char *host_pipeline_label();
extern "C" uint64_t host_pass_field(size_t);
extern "C" size_t host_binds();
extern "C" bool host_bind(size_t,uint64_t *);
extern "C" bool host_tile_memory(uint64_t *);
extern "C" size_t host_dispatches();
extern "C" bool host_dispatch(size_t,uint64_t *);
extern "C" const char *nmb_last_error();
extern "C" const char *nmb_reflection_json(const NmbReflection *);
extern "C" void nmb_reflection_release(NmbReflection *);
extern "C" bool nmb_encoder_end(NmbEncoder *);
// A buffer, texture or sampler of the fixture: its stand-in handle.
@interface TestResource : NSObject
@property(nonatomic) void *handle;
- (void *)tag;
@end

static int logs;
static std::atomic<unsigned> gPipelines{0};
static NmbDevice *gDevice;
static uint64_t nowUs() {return 0;}
struct Timed {void add(uint64_t) {}};
static Timed gTimePipeline;
#define NBLOG(...) do{++logs;fprintf(stderr,"%s\n",[NSString stringWithFormat:__VA_ARGS__].UTF8String);}while(0)
static void noteProblem(NSString *what) {NBLOG(@"%@",what);}
static NSString *lastError() {return [NSString stringWithUTF8String:nmb_last_error()];}
static NSError *nbError(NSString *why) {return [NSError errorWithDomain:@"NativeAdrenoMetal.tile" code:1 userInfo:@{NSLocalizedDescriptionKey:why}];}
static void compileAsync(dispatch_block_t work) {work();}
static void completeCompilation(dispatch_block_t handler) {handler();}
static bool wantsReflection(MTLPipelineOption options) {return options&(MTLPipelineOptionBindingInfo|MTLPipelineOptionBufferTypeInfo);}
static bool pipelineArchives(NSArray *list,std::vector<NmbBinaryArchive *> &archives,NSError **error) {
 for(id archive in list) {
  if(![(id)archive isKindOfClass:[NSNull class]]){if(error)*error=nbError(@"foreign binary archive");return false;}
  archives.push_back(nullptr);
 }
 return true;
}
// The runtime's JSON as objects, and its bindings as their dictionaries (the frontend's make MTLBinding objects of them).
static NSDictionary *reflectionJSON(NmbReflection *reflection,const char *what) {
 const char *text=nmb_reflection_json(reflection);
 NSDictionary *json=text?[NSJSONSerialization JSONObjectWithData:[NSData dataWithBytes:text length:strlen(text)] options:0 error:nil]:nil;
 nmb_reflection_release(reflection);
 return [json isKindOfClass:[NSDictionary class]]?json:nil;
}
static NSArray *reflectionArguments(NSArray *bindings) {
 NSMutableArray *out=[NSMutableArray array];
 for(NSDictionary *binding in bindings)if([binding isKindOfClass:[NSDictionary class]])[out addObject:binding];
 return out;
}
// The frontend's existing linked-function and preloaded-library readers: every function must be this frontend's.
@interface NBObject : NSObject @end
@implementation NBObject @end
@interface NBFunction : NBObject
@property(nonatomic) NmbFunction *handle;
@end
@implementation NBFunction @end
static bool handles(NSArray<id<MTLFunction>> *functions,std::vector<NmbFunction *> &out) {
 for(id<MTLFunction> function in functions) {
  if(![(id)function isKindOfClass:[NBFunction class]] || ![(NBFunction *)function handle])return false;
  out.push_back([(NBFunction *)function handle]);
 }
 return true;
}
static bool readPipelineLinks(MTLLinkedFunctions *links,std::vector<NmbFunction *> &functions,
                              std::vector<NmbFunction *> &privateFunctions,std::vector<NmbFunction *> &binaries) {
 return handles(links.functions,functions) && handles(links.privateFunctions,privateFunctions) && handles(links.binaryFunctions,binaries);
}
static bool preloadedHandles(NSArray<id<MTLDynamicLibrary>> *libraries,std::vector<NmbDynamicLibrary *> &out) {return libraries.count==0;}
@interface NBRenderPipeline : NBObject
@property(nonatomic) NmbRenderPipeline *handle;
@property(nonatomic,copy) NSString *label;
@property(nonatomic) uint32_t stateFormat;
@end
@implementation NBRenderPipeline @end
// @PRODUCTION_TILE_STATE@
@interface NBRenderPipelineReflection : MTLRenderPipelineReflection
@property(nonatomic,strong) NSArray *tileList;
@end
@implementation NBRenderPipelineReflection
- (NSArray *)tileBindings {return _tileList?:@[];}
@end
// 0154's refusal, the base's factory: nil, an NSError and one line.
static id pipelineUnavailable(NSError **error,NSString *what) {
 NSString *why=[NSString stringWithFormat:@"%@ is unavailable on A830",what];
 NBLOG(@"native-metal: %@ refused: %@",what,why);
 if(error)*error=nbError(why);
 return nil;
}
@interface NBDevice : NSObject @end
@implementation NBDevice
// @PRODUCTION_FACTORY@
@end
@interface NBCommandBuffer : NSObject
@property(nonatomic) unsigned refusals;
- (void)refuse:(NSString *)why;
@end
@implementation NBCommandBuffer
- (void)refuse:(NSString *)why {++_refusals;fprintf(stderr,"native-metal: command buffer refused: %s\n",why.UTF8String);}
@end
#define ENCODE(...) do { __VA_ARGS__; } while (0)
// The frontend's stage helpers: a binding's handle, offset and index go to the bridge export of its stage.
@interface NBRenderEncoder : NSObject {
@public NBCommandBuffer *_commandBuffer;
}
@property(nonatomic) NmbEncoder *handle;
@property(nonatomic) NSUInteger tileWidth,tileHeight;
@end
@implementation NBRenderEncoder
- (bool)check:(bool)ok what:(const char *)what {
 if(!ok)[_commandBuffer refuse:[NSString stringWithFormat:@"%s: %@",what,lastError()]];
 return ok;
}
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {[self buffer:buffer offset:offset index:index stage:1];}
- (void)buffer:(id)buffer offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 NmbBuffer *handle=[buffer isKindOfClass:[TestResource class]]?(NmbBuffer *)[(TestResource *)buffer tag]:nullptr;
 ENCODE([self check:nmb_encoder_set_buffer(self.handle,stage,handle,offset,(uint32_t)index) what:"setBuffer"]);
}
- (void)sampler:(id)sampler lodMin:(float)lodMin max:(float)lodMax index:(NSUInteger)index stage:(uint32_t)stage {
 [self sampler:sampler index:index stage:stage];
}
- (void)offset:(NSUInteger)offset index:(NSUInteger)index stage:(uint32_t)stage {
 ENCODE([self check:nmb_encoder_set_buffer_offset(self.handle,stage,offset,(uint32_t)index) what:"setBufferOffset"]);
}
- (void)bytes:(const void *)bytes length:(NSUInteger)length index:(NSUInteger)index stage:(uint32_t)stage {
 ENCODE([self check:nmb_encoder_set_bytes(self.handle,stage,bytes,length,(uint32_t)index) what:"setBytes"]);
}
- (void)texture:(id)texture index:(NSUInteger)index stage:(uint32_t)stage {
 NmbTexture *handle=[texture isKindOfClass:[TestResource class]]?(NmbTexture *)[(TestResource *)texture tag]:nullptr;
 ENCODE([self check:nmb_encoder_set_texture(self.handle,stage,handle,(uint32_t)index) what:"setTexture"]);
}
- (void)sampler:(id)sampler index:(NSUInteger)index stage:(uint32_t)stage {
 NmbSampler *handle=[sampler isKindOfClass:[TestResource class]]?(NmbSampler *)[(TestResource *)sampler tag]:nullptr;
 ENCODE([self check:nmb_encoder_set_sampler(self.handle,stage,handle,(uint32_t)index) what:"setSamplerState"]);
}
// @PRODUCTION_ENCODER@
@end
// @PRODUCTION_PASS@
static NmbEncoder *renderEncoderWithTile(NmbCommandBuffer *,const struct NmbRenderPassDescriptor *,MTLRenderPassDescriptor *) {return nullptr;}

@implementation TestResource
- (void *)tag {return _handle;}
@end

static bool pass_=true;
static void check(bool ok,const char *format,...) __attribute__((format(printf,2,3)));
static void check(bool ok,const char *format,...) {
 pass_&=ok;
 va_list arguments;va_start(arguments,format);
 printf("%s ",ok?"ok":"FAIL");vprintf(format,arguments);printf("\n");
 va_end(arguments);
}
static id<MTLFunction> function(NmbFunction *handle) {NBFunction *f=[NBFunction new];f.handle=handle;return (id<MTLFunction>)f;}
static id resource(void *handle) {TestResource *r=[TestResource new];r.handle=handle;return r;}

int main() {
 @autoreleasepool {
  host_reset();
  gDevice=host_device_new();
  NBDevice *device=[NBDevice new];
  __block bool wired=true;
  // ---- the factory: MTLTileRenderPipelineDescriptor through the bridge record into the runtime's tile descriptor ----
  MTLTileRenderPipelineDescriptor *d=[MTLTileRenderPipelineDescriptor new];
  d.label=@"tile blur";
  d.tileFunction=function(host_function_new(7));
  d.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA8Unorm;
  d.colorAttachments[1].pixelFormat=MTLPixelFormatR32Float;
  d.rasterSampleCount=1;
  d.threadgroupSizeMatchesTileSize=YES;
  d.maxTotalThreadsPerThreadgroup=64;
  d.maxCallStackDepth=2;
  d.requiredThreadsPerThreadgroup=MTLSizeMake(16,8,1);
  d.supportAddingBinaryFunctions=YES;
  NSError *error=nil;
  id<MTLRenderPipelineState> state=[device newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo reflection:nil error:&error];
  if(!state) {
   printf("FAIL tile pipeline refused where the descriptor is valid: %s\n",error.localizedDescription.UTF8String?:"");
   wired=false;
  } else {
   const uint64_t fields[][2]={{0,7},{1,0},{5,70},{6,55},{7,1},{8,1},{9,64},{10,2},{11,16},{12,8},{13,1},{14,1},{16,1},{17,0}};
   bool fieldsOk=true;
   for(const auto &field:fields) {
    const uint64_t got=host_pipeline_field((size_t)field[0]);
    if(got!=field[1])printf("field %llu: got %llu, want %llu",(unsigned long long)field[0],(unsigned long long)got,(unsigned long long)field[1]);
    fieldsOk&=got==field[1];
   }

   check(fieldsOk,"tile descriptor fields: function 7, formats 70/115, 1 sample, tile-sized, 64 threads, depth 2, required 16x8x1, binding info");
   check(host_pipeline_field(9)!=UINT64_MAX && strcmp(host_pipeline_label(),"tile blur")==0,"tile pipeline label reaches the runtime");
#if TILE_FIXED
   check([(id)state isKindOfClass:[NBTileRenderPipeline class]] && state.maxTotalThreadsPerThreadgroup==64 && state.threadgroupSizeMatchesTileSize &&
         state.imageblockSampleLength==16 && [state imageblockMemoryLengthForDimensions:MTLSizeMake(32,32,1)]==16384 &&
         state.requiredThreadsPerTileThreadgroup.width==16,"tile state answers from the runtime: 64 threads, tile-sized, 16-byte samples, 16384-byte 32x32 imageblock");
#endif
  }
  MTLRenderPipelineReflection *reflection=nil;
  error=nil;
  id<MTLRenderPipelineState> reflected=[device newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionBindingInfo reflection:&reflection error:&error];
  check(reflected && !error && reflection && reflection.tileBindings.count==2,"reflection: tileBindings holds the runtime's two tile bindings");
  check(host_pipeline_field(16)==((uint64_t)MTLPipelineOptionBindingInfo|(1ull<<9)) && host_pipeline_field(17)==1,
        "a reflection slot asks the runtime for binding information (%llu)",(unsigned long long)host_pipeline_field(16));
  // The runtime's refusal is the factory's, with its reason; one line.
  logs=0;
  host_refuse_pipeline("Unsupported(Compile): the tile function reaches a refuted feature");
  error=nil;
  id refused=[device newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionNone reflection:nil error:&error];
  check(!refused && error && strstr(error.localizedDescription.UTF8String,"Unsupported(Compile)")!=nullptr && logs==1,
        "a refused compile: nil, its reason in NSError, one refusal line (logs=%d)",logs);
  host_refuse_pipeline(nullptr);
  // The capability-truth tile row: a descriptor with no tile function still answers nil with an NSError, one line naming tile.
  logs=0;
  error=nil;
  MTLTileRenderPipelineDescriptor *empty=[MTLTileRenderPipelineDescriptor new];
  id none=[device newRenderPipelineStateWithTileDescriptor:empty options:MTLPipelineOptionNone reflection:nil error:&error];
  const char *message=error.localizedDescription.UTF8String?:"";
  check(!none && error.domain && strstr(message,"tile")!=nullptr && logs==1,"tile row without a tile function: nil, NSError, one refusal line (logs=%d)",logs);
  __block NSInteger handlers=0;
  [device newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionNone completionHandler:^(id<MTLRenderPipelineState> s,MTLRenderPipelineReflection *r,NSError *e) {
   ++handlers;wired&=s && !e;
  }];
  check(handlers==1,"completionHandler form builds the same pipeline");
  // ---- the pass: its four tile fields reach the runtime's pass descriptor, or the runtime refuses the pass ----
  MTLRenderPassDescriptor *p=[MTLRenderPassDescriptor new];
  p.tileWidth=16;p.tileHeight=16;p.imageblockSampleLength=32;p.threadgroupMemoryLength=1024;
  p.renderTargetWidth=640;p.renderTargetHeight=480;
  NmbTexture *target=host_texture_new(3);
  struct NmbRenderPassDescriptor pass={};
  pass.width=640;pass.height=480;pass.samples=1;pass.colors[0].texture=target;pass.colors[0].level=2;
  NmbEncoder *encoder=renderEncoderWithTile(host_command_buffer_new(),&pass,p);
  const uint64_t expected[]={16,16,32,1024,640,480,1,3,2};
  bool fieldsOk=encoder!=nullptr;
  for(size_t i=0;i<9 && encoder;++i)fieldsOk&=host_pass_field(i)==expected[i];
  check(fieldsOk,"render pass: tile 16x16, 32 sample bytes, 1024 threadgroup bytes, 640x480, colour 0 level 2 reach the runtime");
  MTLRenderPassDescriptor *bad=[MTLRenderPassDescriptor new];
  bad.tileWidth=8;bad.tileHeight=8;
  check(renderEncoderWithTile(host_command_buffer_new(),&pass,bad)==nullptr && strstr(lastError().UTF8String,"Invalid tile dimensions")!=nullptr,
        "an 8x8 tile: the runtime refuses the pass (Invalid tile dimensions)");
#if TILE_FIXED
  check(passTileWidth([MTLRenderPassDescriptor new])==32 && passTileHeight([MTLRenderPassDescriptor new])==32,"tileWidth/tileHeight unset: 32x32");
  MTLRenderPassDescriptor *quad=[MTLRenderPassDescriptor new];
  quad.defaultRasterSampleCount=4;
  check(passTileHeight(quad)==16 && passTileWidth(p)==16 && passTileHeight(p)==16,"four samples: 32x16; a set tile answers itself");
#endif
  if(!encoder)wired=false;
  // ---- the encoder: tile bindings, tile memory and tile dispatches through the bridge's tile stage ----
  NBCommandBuffer *commandBuffer=[NBCommandBuffer new];
  NBRenderEncoder *renderEncoder=[NBRenderEncoder new];
  renderEncoder->_commandBuffer=commandBuffer;renderEncoder.handle=encoder;
#if TILE_FIXED
  renderEncoder.tileWidth=passTileWidth(p);renderEncoder.tileHeight=passTileHeight(p);
#endif
#if TILE_FIXED
  check(renderEncoder.tileWidth==16 && renderEncoder.tileHeight==16,"encoder tileWidth/tileHeight answer the pass's tile");
#endif
  [renderEncoder setVertexBuffer:resource(host_buffer_new(90)) offset:1 atIndex:0];
  [renderEncoder setTileBuffer:resource(host_buffer_new(5)) offset:16 atIndex:2];
  [renderEncoder setTileBufferOffset:32 atIndex:3];
  const uint8_t words[16]={};
  [renderEncoder setTileBytes:words length:sizeof words atIndex:4];
  [renderEncoder setTileTexture:resource(host_texture_new(6)) atIndex:1];
  [renderEncoder setTileSamplerState:resource(host_sampler_new(7)) atIndex:0];
  [renderEncoder setTileSamplerState:resource(host_sampler_new(8)) lodMinClamp:0 lodMaxClamp:4 atIndex:1];
  id buffers[]={resource(host_buffer_new(51)),resource(host_buffer_new(52))};
  NSUInteger offsets[]={4,8};
  [renderEncoder setTileBuffers:buffers offsets:offsets withRange:NSMakeRange(5,2)];
  id textures[]={resource(host_texture_new(61)),resource(host_texture_new(62))};
  [renderEncoder setTileTextures:textures withRange:NSMakeRange(3,2)];
  id samplers[]={resource(host_sampler_new(71)),resource(host_sampler_new(72))};
  [renderEncoder setTileSamplerStates:samplers withRange:NSMakeRange(4,2)];
  [renderEncoder setThreadgroupMemoryLength:256 offset:16 atIndex:1];
  // kind, tag, offset or length, index
  const uint64_t bindings[][4]={{1,90,1,0},{1,5,16,2},{1,UINT64_MAX,32,3},{2,UINT64_MAX,16,4},{3,6,0,1},{4,7,0,0},{4,8,0,1},
                                {1,51,4,5},{1,52,8,6},{3,61,0,3},{3,62,0,4},{4,71,0,4},{4,72,0,5}};
  // The vertex binding above went to stage 1: it records nothing in the tile table, so the table holds the twelve tile bindings.
  bool table=host_binds()==12;
  for(size_t i=0;table && i<12;++i) {
   uint64_t got[4]={};
   host_bind(i,got);
   const uint64_t *want=bindings[i+1];
   table&=got[0]==want[0] && got[1]==want[1] && got[2]==want[2] && got[3]==want[3];
  }
  check(table,"twelve tile bindings (buffer, offset, bytes, texture, samplers, ranges) reach the tile table with their offsets and indexes; the vertex one does not");
  uint64_t memory[3]={};
  check(host_tile_memory(memory) && memory[0]==256 && memory[1]==16 && memory[2]==1,"setThreadgroupMemoryLength:offset:atIndex: 256+16 at 1 reaches the tile memory");
  host_set_tile_state(encoder,true);
  [renderEncoder dispatchThreadsPerTile:MTLSizeMake(16,16,1)];
  [renderEncoder dispatchThreadsPerTile:MTLSizeMake(8,8,1) inRegion:MTLRegionMake3D(16,16,0,32,32,1)];
  uint64_t first[10]={},second[10]={};
  check(host_dispatches()==2 && host_dispatch(0,first) && host_dispatch(1,second) && first[0]==16 && first[1]==16 && first[2]==1 && first[3]==0 &&
        second[0]==8 && second[1]==8 && second[3]==1 && second[4]==16 && second[5]==16 && second[6]==0 && second[7]==32 && second[8]==32 && second[9]==1,
        "two tile dispatches reach the runtime: 16x16x1, and 8x8x1 in the region 16,16 32x32x1");
  // A dispatch without a tile pipeline set is refused, not skipped: the count does not move.
  host_set_tile_state(encoder,false);
  const unsigned before=commandBuffer.refusals;
  [renderEncoder dispatchThreadsPerTile:MTLSizeMake(16,16,1)];
  check(host_dispatches()==2 && commandBuffer.refusals==before+1 && strstr(lastError().UTF8String,"tileDescriptor")!=nullptr,
        "a dispatch on a non-tile pipeline: refused with the runtime's reason, nothing recorded");
  host_set_tile_state(encoder,true);
  [renderEncoder dispatchThreadsPerTile:MTLSizeMake(32,32,1)];
  check(host_dispatches()==2 && commandBuffer.refusals==before+2,"threads per tile wider than the tile: refused, nothing recorded");
  nmb_encoder_end(encoder);
  printf("%s tile-wired=%d\n",wired && pass_ ? "PASS" : "FAIL",wired);
  return wired && pass_ ? 0 : 1;
 }
}
