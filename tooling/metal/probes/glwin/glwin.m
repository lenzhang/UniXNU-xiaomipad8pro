/* SPDX-License-Identifier: MIT */
// glwin: a plain windowed OpenGL app (NSOpenGLView, legacy profile) for the GL drawable proof.
// Usage: glwin SECONDS  -> an orange window with a green triangle turning; prints frames drawn.
#define GL_SILENCE_DEPRECATION 1
#import <Cocoa/Cocoa.h>
#import <OpenGL/gl.h>
static unsigned frames;
@interface GLWView : NSOpenGLView
@end
@implementation GLWView
- (void)drawRect:(NSRect)rect
{
    (void)rect;
    [[self openGLContext] makeCurrentContext];
    const NSSize size = [self convertSizeToBacking:self.bounds.size];
    glViewport(0, 0, (GLsizei)size.width, (GLsizei)size.height);
    glClearColor(1.0f, 0.5f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glRotatef((float)(frames % 360), 0, 0, 1);
    glBegin(GL_TRIANGLES);
    glColor3f(0, 0.8f, 0.2f); glVertex2f(-0.6f, -0.5f);
    glColor3f(0, 0.8f, 0.2f); glVertex2f(0.6f, -0.5f);
    glColor3f(0.1f, 0.2f, 0.9f); glVertex2f(0.0f, 0.7f);
    glEnd();
    [[self openGLContext] flushBuffer];
    ++frames;
}
@end
int main(int argc, char** argv)
{
    @autoreleasepool {
        const double seconds = argc > 1 ? atof(argv[1]) : 10;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSOpenGLPixelFormatAttribute attributes[] = {NSOpenGLPFADoubleBuffer, NSOpenGLPFAAccelerated,
            NSOpenGLPFAColorSize, 24, NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersionLegacy, 0};
        NSOpenGLPixelFormat* format = [[NSOpenGLPixelFormat alloc] initWithAttributes:attributes];
        if (!format) { fprintf(stderr, "glwin: no pixel format\n"); return 2; }
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(300, 300, 640, 420)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
        window.title = @"glwin GL drawable";
        GLWView* view = [[GLWView alloc] initWithFrame:NSMakeRect(0, 0, 640, 420) pixelFormat:format];
        view.wantsBestResolutionOpenGLSurface = YES;
        window.contentView = view;
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        [NSTimer scheduledTimerWithTimeInterval:1.0 / 30 repeats:YES block:^(NSTimer* timer) { (void)timer; [view setNeedsDisplay:YES]; }];
        [NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO block:^(NSTimer* timer) {
            (void)timer;
            printf("glwin: frames=%u renderer=%s\n", frames, (const char*)glGetString(GL_RENDERER));
            fflush(stdout);
            [NSApp terminate:nil];
        }];
        [NSApp run];
    }
    return 0;
}
