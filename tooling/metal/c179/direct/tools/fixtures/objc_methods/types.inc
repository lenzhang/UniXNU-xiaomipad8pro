@implementation Queue
- (id<MTLTexture>)submit:(void (^)(id<MTLCommandBuffer>))callback
            texture:(id<MTLTexture> const *)texture
          transform:(int (*)(const void *, int))transform
{
    return *texture;
}
@end
