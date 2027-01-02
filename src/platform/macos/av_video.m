/**
 * @file src/platform/macos/av_video.m
 * @brief Definitions for video capture on macOS.
 */
// local includes
#import "av_video.h"

@implementation AVVideo {
  AVCaptureScreenInput *_screenInput;  ///< Session-owned screen input, kept to toggle the cursor while capturing.
  AVCaptureVideoDataOutput *_videoOutput;  ///< The stream's only output. Encoder probes use a synthetic frame.
  dispatch_queue_t _recordingQueue;  ///< Serial delivery queue, drained before releasing the output.
  dispatch_semaphore_t _frameReady;  ///< Signaled when the latest-frame slot goes from empty to full.
  CMSampleBufferRef _latestFrame;  ///< Retained until replaced or transferred to the capture thread.
}

- (id)initWithDisplay:(CGDirectDisplayID)displayID frameRate:(int)frameRate {
  self = [super init];

  CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);
  if (!mode) {
    [self release];
    return nil;
  }

  self.displayID = displayID;
  self.pixelFormat = kCVPixelFormatType_32BGRA;
  self.frameWidth = (int) CGDisplayModeGetPixelWidth(mode);
  self.frameHeight = (int) CGDisplayModeGetPixelHeight(mode);
  self.minFrameDuration = CMTimeMake(1, frameRate);
  self.session = [[AVCaptureSession alloc] init];

  CFRelease(mode);

  AVCaptureScreenInput *screenInput = [[AVCaptureScreenInput alloc] initWithDisplayID:self.displayID];
  [screenInput setMinFrameDuration:self.minFrameDuration];

  if ([self.session canAddInput:screenInput]) {
    [self.session addInput:screenInput];
    // The session retains its inputs, so the borrowed pointer stays valid for the lifetime
    // of the capture and can be used to toggle the cursor without restarting the session.
    _screenInput = screenInput;
  } else {
    [screenInput release];
    [self release];
    return nil;
  }

  [screenInput release];
  return self;
}

- (void)dealloc {
  [self.session stopRunning];
  [self.session release];
  [super dealloc];
}

- (void)setFrameWidth:(int)frameWidth frameHeight:(int)frameHeight {
  self.frameWidth = frameWidth;
  self.frameHeight = frameHeight;
}

- (void)setCapturesCursor:(BOOL)visible {
  if (_screenInput.capturesCursor != visible) {
    _screenInput.capturesCursor = visible;
  }
}

/**
 * @brief Attach the stream output after the encoder has selected its pixel format.
 * @return YES if the session accepted the output.
 */
- (BOOL)startCapture {
  _videoOutput = [[AVCaptureVideoDataOutput alloc] init];
  if (![self.session canAddOutput:_videoOutput]) {
    [_videoOutput release];
    _videoOutput = nil;
    return NO;
  }

  _videoOutput.videoSettings = @{
    (NSString *) kCVPixelBufferPixelFormatTypeKey: @(self.pixelFormat),
    (NSString *) kCVPixelBufferWidthKey: @(self.frameWidth),
    (NSString *) kCVPixelBufferHeightKey: @(self.frameHeight),
    (NSString *) AVVideoScalingModeKey: AVVideoScalingModeResizeAspect,
  };

  _frameReady = dispatch_semaphore_create(0);
  dispatch_queue_attr_t qos = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0);
  _recordingQueue = dispatch_queue_create("videoCaptureQueue", qos);
  [_videoOutput setSampleBufferDelegate:self queue:_recordingQueue];
  [self.session addOutput:_videoOutput];
  [self.session startRunning];
  return YES;
}

/**
 * @brief Prevent new delegate calls and finish any in-flight delivery before releasing its state.
 */
- (void)stopCapture {
  [_videoOutput setSampleBufferDelegate:nil queue:NULL];
  [self.session stopRunning];
  dispatch_sync(_recordingQueue, ^ {});
  [self.session removeOutput:_videoOutput];
  [_videoOutput release];
  _videoOutput = nil;
  dispatch_release(_recordingQueue);
  _recordingQueue = nil;
  if (_latestFrame) {
    CFRelease(_latestFrame);
    _latestFrame = NULL;
  }
  dispatch_release(_frameReady);
  _frameReady = nil;
}

/**
 * @brief Check the selected display, since a still desktop can also stop delivering samples.
 * @return YES while the display is asleep.
 */
- (BOOL)isDisplayAsleep {
  return CGDisplayIsAsleep(self.displayID) != 0;
}

- (AVVideoCaptureResult)capture:(FrameCallbackBlock)frameCallback cursorVisibility:(BOOL (^)(void))cursorVisibility {
  [self setCapturesCursor:cursorVisibility()];
  if (![self startCapture]) {
    return AVVideoCaptureFailed;
  }
  if (!self.session.isRunning) {
    [self stopCapture];
    return AVVideoCaptureFailed;
  }

  AVVideoCaptureResult result = AVVideoCaptureStopped;
  BOOL wasAsleep = NO;
  while (YES) {
    CMSampleBufferRef frame = NULL;
    const BOOL timedOut = dispatch_semaphore_wait(_frameReady, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0;
    if (!timedOut) {
      @synchronized(self) {
        frame = _latestFrame;
        _latestFrame = NULL;
      }
    }

    // Poll the pipeline even when AVFoundation is silent. A disconnect must win
    // over a wake, since rebuilding capture would power the display back on.
    const bool running = frameCallback(frame);
    if (frame) {
      CFRelease(frame);
    }
    if (!running) {
      break;
    }

    if (timedOut || wasAsleep) {
      const BOOL asleep = [self isDisplayAsleep];
      if (wasAsleep && !asleep) {
        result = AVVideoCaptureWoke;
        break;
      }
      wasAsleep = asleep;
    }
    [self setCapturesCursor:cursorVisibility()];
  }

  [self stopCapture];
  return result;
}

- (void)captureOutput:(AVCaptureOutput *)captureOutput
  didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer
         fromConnection:(AVCaptureConnection *)connection {
  // Keep at most one pending frame. Only the capture thread calls the pipeline,
  // so an idle poll can never race a delivery or outlive the caller's callbacks.
  @synchronized(self) {
    CMSampleBufferRef previous = _latestFrame;
    _latestFrame = (CMSampleBufferRef) CFRetain(sampleBuffer);
    if (previous) {
      CFRelease(previous);
    } else {
      dispatch_semaphore_signal(_frameReady);
    }
  }
}

@end
