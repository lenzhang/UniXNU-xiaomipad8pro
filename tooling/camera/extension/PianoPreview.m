// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from userland/camera/App.m and CameraClient.m. The Piano extension
// owns the single ABI 2 session. This client consumes its native output.
#import "PianoPreview.h"
#import "Devices.h"
#import <AVFoundation/AVFoundation.h>
#import <CoreImage/CoreImage.h>
#import <QuartzCore/QuartzCore.h>

// Main queue only. An output belongs to one session, even across a switch
// back to the same sensor. Never display a callback queued by the old one.
@interface PianoPreviewFrames : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, strong) AVCaptureVideoDataOutput *output;
@property(nonatomic, strong) id latest;
@property(nonatomic, copy) void (^display)(CMSampleBufferRef, BOOL);
@end

@implementation PianoPreviewFrames
- (void)setOutput:(AVCaptureVideoDataOutput *)output
{
  _output = output;
  self.latest = nil;
}
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection
{
  if (output != _output || !_output || !CMSampleBufferGetImageBuffer(sample)) return;
  BOOL first = !_latest;
  self.latest = (__bridge id)sample;
  self.display(sample, first);
}
@end

static AVCaptureDeviceFormat *nativePreviewFormat(AVCaptureDevice *device)
{
  // RAW has one native BGRA format. Spectra's largest 420f is its unscaled output.
  AVCaptureDeviceFormat *best = nil;
  int32_t width = 0;
  for (AVCaptureDeviceFormat *format in device.formats) {
    CMFormatDescriptionRef desc = format.formatDescription;
    OSType type = CMFormatDescriptionGetMediaSubType(desc);
    if (type != kCVPixelFormatType_32BGRA && type != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) continue;
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(desc);
    if (size.width > width) {
      width = size.width;
      best = format;
    }
  }
  return best;
}

// What an app without a camera of its own opens: AVFoundation's default. A running session puts its camera first in the list that decides
// it, so the camera shown here is that default, and stays it after a restart (docs/drivers/camera.md, "The default camera").
static BOOL rearIsDefault(void)
{
  NSString *identifier = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo].uniqueID;
  return identifier && [identifier caseInsensitiveCompare:PIANO_REAR_ID] == NSOrderedSame;
}

@implementation PianoPreview {
  dispatch_queue_t _queue;
  AVCaptureSession *_session;  // Capture queue only.
  PianoPreviewFrames *_frames;
  AVSampleBufferDisplayLayer *_layer;
  NSPopUpButton *_sensor;
  NSTextField *_status;
  NSButton *_photo;
}

- (instancetype)initWithWindow:(NSWindow *)window
{
  if (!(self = [super init])) return nil;
  _queue = dispatch_queue_create("com.unixnu.PianoCamera.preview", DISPATCH_QUEUE_SERIAL);
  _frames = [PianoPreviewFrames new];
  NSStackView *column = (NSStackView *)window.contentView;
  NSView *view = [NSView new];
  _layer = [AVSampleBufferDisplayLayer layer];
  _layer.videoGravity = AVLayerVideoGravityResizeAspect;
  view.layer = _layer;
  view.wantsLayer = YES;
  _sensor = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
  [_sensor addItemsWithTitles:@[PIANO_FRONT_NAME, PIANO_REAR_NAME]];
  _sensor.target = self;
  _sensor.action = @selector(switchCamera:);
  _photo = [NSButton buttonWithTitle:@"Take Photo" target:self action:@selector(takePhoto:)];
  _status = [NSTextField labelWithString:@""];
  _status.lineBreakMode = NSLineBreakByTruncatingMiddle;
  NSStackView *controls = [NSStackView stackViewWithViews:@[_sensor, _photo, _status]];
  NSTextField *where = [NSTextField wrappingLabelWithString:
      @"Apps without a camera choice of their own open the camera selected here. Photo Booth keeps its own: change it "
       "there, in the menu bar under Camera."];
  where.textColor = NSColor.secondaryLabelColor;
  NSSize size = column.frame.size;
  CGFloat width = size.width - column.edgeInsets.left - column.edgeInsets.right;
  CGFloat height = width * 9 / 16; // Front and hardware preview aspect.
  where.preferredMaxLayoutWidth = width;
  [column addArrangedSubview:view];
  [column addArrangedSubview:controls];
  [column addArrangedSubview:where];
  [NSLayoutConstraint activateConstraints:@[
    [view.widthAnchor constraintEqualToConstant:width],
    [view.heightAnchor constraintEqualToConstant:height],
    [controls.widthAnchor constraintEqualToConstant:width],
    [where.widthAnchor constraintEqualToConstant:width]
  ]];
  size.height += height + controls.fittingSize.height + where.fittingSize.height + 3 * column.spacing;
  [window setContentSize:size];
  [window center];
  __weak PianoPreview *weakSelf = self;
  _frames.display = ^(CMSampleBufferRef sample, BOOL first) {
    PianoPreview *owner = weakSelf;
    if (!owner) return;
    [owner->_layer.sampleBufferRenderer enqueueSampleBuffer:sample];
    if (first) {
      owner->_status.stringValue = @"Preview";
      owner->_photo.enabled = YES;
    }
  };
  [self switchCamera:nil];
  return self;
}

- (void)stopWithCompletion:(dispatch_block_t)completion
{
  _frames.output = nil;
  _photo.enabled = NO;
  [_layer.sampleBufferRenderer flushWithRemovalOfDisplayedImage:YES completionHandler:nil];
  dispatch_async(_queue, ^{
    [self->_session stopRunning];
    self->_session = nil;
    if (completion) dispatch_async(dispatch_get_main_queue(), completion);
  });
}

- (void)switchCamera:(id)sender
{
  [self stopWithCompletion:nil];
  // Nobody chose at the start (sender nil): show the present default instead of making the front the default again.
  const BOOL chosen = sender != nil, chosenRear = _sensor.indexOfSelectedItem == 1;
  _status.stringValue = @"Starting camera…";
  AVCaptureVideoDataOutput *output = [AVCaptureVideoDataOutput new];
  _frames.output = output;
  output.alwaysDiscardsLateVideoFrames = YES;
  [output setSampleBufferDelegate:_frames queue:dispatch_get_main_queue()];
  // Ask first: a session without the user's yes runs the sensor and gets no picture (tablet 1, 2027-01-01: 240 sent, 0 received).
  [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
    dispatch_async(dispatch_get_main_queue(), ^{
      if (self->_frames.output != output) return;   // another choice or Quit came before the answer
      if (granted) {
        [self start:output chosen:chosen rear:chosenRear];
        return;
      }
      self->_frames.output = nil;
      self->_status.stringValue = @"Allow the camera in Settings › Privacy";
    });
  }];
}

- (void)start:(AVCaptureVideoDataOutput *)output chosen:(BOOL)chosen rear:(BOOL)chosenRear
{
  dispatch_async(_queue, ^{
    @autoreleasepool {
      NSError *error = nil;
      const BOOL rear = chosen ? chosenRear : rearIsDefault();
      if (!chosen) dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_frames.output == output) [self->_sensor selectItemAtIndex:rear];
      });
      AVCaptureDevice *device = [AVCaptureDevice deviceWithUniqueID:rear ? PIANO_REAR_ID : PIANO_FRONT_ID];
      AVCaptureDeviceFormat *format = nativePreviewFormat(device);
      AVCaptureDeviceInput *input = format ? [AVCaptureDeviceInput deviceInputWithDevice:device error:&error] : nil;
      AVCaptureSession *session = [AVCaptureSession new];
      [session beginConfiguration];
      if (input && [session canAddInput:input]) {
        [session addInput:input];
        if ([session canAddOutput:output]) {
          [session addOutput:output];
          if ([device lockForConfiguration:&error]) {
            device.activeFormat = format;
            device.activeVideoMinFrameDuration = CMTimeMake(1, 30);
            device.activeVideoMaxFrameDuration = CMTimeMake(1, 30);
            [device unlockForConfiguration];
            output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey:
                                     @(CMFormatDescriptionGetMediaSubType(format.formatDescription))};
            self->_session = session;
          }
        }
      }
      [session commitConfiguration];
      [self->_session startRunning];
      if (!self->_session.running) {
        self->_session = nil;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (self->_frames.output != output) return;
          self->_frames.output = nil;
          self->_status.stringValue = error.localizedDescription ?: @"Camera unavailable";
        });
      }
    }
  });
}

- (void)takePhoto:(id)sender
{
  id latest = _frames.latest;
  if (!latest) return;
  // Retain the same sample across a switch. Only a requested PNG needs encoding.
  dispatch_async(_queue, ^{
    @autoreleasepool {
      CVImageBufferRef pixel = CMSampleBufferGetImageBuffer((__bridge CMSampleBufferRef)latest);
      CIImage *image = [CIImage imageWithCVPixelBuffer:pixel];
      NSURL *dir = [NSFileManager.defaultManager URLsForDirectory:NSPicturesDirectory inDomains:NSUserDomainMask].firstObject;
      NSURL *file = [dir URLByAppendingPathComponent:[NSString stringWithFormat:@"Piano-%@.png", NSUUID.UUID.UUIDString]];
      NSError *error = nil;
      CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      BOOL saved = file && [NSFileManager.defaultManager createDirectoryAtURL:dir withIntermediateDirectories:YES
                                                                 attributes:nil error:&error] &&
          [[CIContext contextWithOptions:@{kCIContextUseSoftwareRenderer:@YES}] writePNGRepresentationOfImage:image
                  toURL:file format:kCIFormatRGBA8 colorSpace:space options:@{} error:&error];
      CGColorSpaceRelease(space);
      dispatch_async(dispatch_get_main_queue(), ^{
        self->_status.stringValue = saved ? file.lastPathComponent : error.localizedDescription ?: @"PNG encoding failed";
      });
    }
  });
}
@end
