/**
 * @file src/platform/macos/sc_capture.mm
 * @brief ScreenCaptureKit-based display capture implementation.
 */
#import "sc_capture.h"

// local includes
#include "src/logging.h"

using namespace std::literals;

/**
 * @brief Describe an NSError for logging.
 *
 * @param error Error to describe, or nil.
 * @return UTF-8 description of the error.
 */
static const char *error_description(NSError *error) {
  return error && error.localizedDescription ? error.localizedDescription.UTF8String : "unknown error";
}

static SCShareableContent *copyShareableContent(void) {
  __block SCShareableContent *shareableContent = nil;
  dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);

  [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *content_error) {
    if (content_error) {
      BOOST_LOG(error) << "SCCapture failed to get shareable content: "sv << error_description(content_error);
    } else {
      shareableContent = [content retain];
    }

    dispatch_semaphore_signal(semaphore);
  }];

  dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
  dispatch_release(semaphore);

  return shareableContent;
}

BOOL SCIsPrivacyIndicatorWindow(NSString *title, NSString *bundle_identifier) {
  return [title isEqualToString:@"StatusIndicator"] && bundle_identifier.length == 0;
}

/**
 * @brief Collect the privacy indicator windows to exclude from capture.
 * @param content Shareable content to search, or nil.
 * @return Autoreleased array of windows; empty when there are none.
 */
static NSArray<SCWindow *> *privacyIndicatorWindows(SCShareableContent *content) {
  NSMutableArray<SCWindow *> *windows = [NSMutableArray array];
  for (SCWindow *window in content.windows) {
    if (SCIsPrivacyIndicatorWindow(window.title, window.owningApplication.bundleIdentifier)) {
      [windows addObject:window];
    }
  }
  return windows;
}

static BOOL isUsableImageSampleBuffer(CMSampleBufferRef sampleBuffer) {
  return sampleBuffer && CMSampleBufferIsValid(sampleBuffer) && CMSampleBufferGetImageBuffer(sampleBuffer);
}

API_AVAILABLE(macos(14.0))
@implementation SCCapture {
  BOOL _updatingCursor;  ///< Whether a cursor configuration update is in flight.
}

+ (BOOL)isAvailable {
  if (@available(macOS 14.0, *)) {
    return YES;
  }
  return NO;
}

+ (NSArray<NSDictionary *> *)displayNames {
  CGDirectDisplayID displays[kMaxDisplays];
  uint32_t count;
  if (CGGetActiveDisplayList(kMaxDisplays, displays, &count) != kCGErrorSuccess) {
    return [NSArray array];
  }

  NSMutableArray *result = [NSMutableArray array];

  for (uint32_t i = 0; i < count; i++) {
    [result addObject:@{
      @"id": [NSNumber numberWithUnsignedInt:displays[i]],
      @"name": [NSString stringWithFormat:@"%d", displays[i]],
      @"displayName": [self getDisplayName:displays[i]] ?: @"Unknown Display",
    }];
  }

  return [NSArray arrayWithArray:result];
}

+ (NSString *)getDisplayName:(CGDirectDisplayID)displayID {
  for (NSScreen *screen in [NSScreen screens]) {
    if ([screen.deviceDescription[@"NSScreenNumber"] isEqualToNumber:[NSNumber numberWithUnsignedInt:displayID]]) {
      return screen.localizedName;
    }
  }

  return nil;
}

- (instancetype)initWithDisplay:(CGDirectDisplayID)displayID
                      frameRate:(int)frameRate {
  self = [super init];
  if (self) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);

    self.displayID = displayID;
    self.frameRate = frameRate;
    self.pixelFormat = kCVPixelFormatType_32BGRA;
    self.hdrEnabled = NO;
    self.hdrStartFailed = NO;

    if (mode) {
      self.frameWidth = (int) CGDisplayModeGetPixelWidth(mode);
      self.frameHeight = (int) CGDisplayModeGetPixelHeight(mode);
      CFRelease(mode);
    } else {
      self.frameWidth = (int) CGDisplayPixelsWide(displayID);
      self.frameHeight = (int) CGDisplayPixelsHigh(displayID);
    }

    SCShareableContent *content = copyShareableContent();
    if (!content) {
      [self release];
      return nil;
    }

    self.shareableContent = content;
    [content release];
  }

  return self;
}

- (void)dealloc {
  [self stopCapture];
  self.shareableContent = nil;

  [super dealloc];
}

- (void)setFrameWidth:(int)frameWidth frameHeight:(int)frameHeight {
  self.frameWidth = frameWidth;
  self.frameHeight = frameHeight;
}

- (SCDisplay *)findDisplayWithID:(CGDirectDisplayID)displayID {
  for (SCDisplay *display in self.shareableContent.displays) {
    if (display.displayID == displayID) {
      return display;
    }
  }

  return nil;
}

- (SCDisplay *)findDisplayWithIDRetrying:(CGDirectDisplayID)displayID {
  SCDisplay *display = [self findDisplayWithID:displayID];
  if (display) {
    return display;
  }

  for (int attempt = 1; attempt <= 3; attempt++) {
    BOOST_LOG(warning) << "SCCapture display "sv << displayID << " not found in SCShareableContent, refreshing (attempt "sv << attempt << "/3)"sv;
    [NSThread sleepForTimeInterval:1.0];

    SCShareableContent *content = [self copyCurrentShareableContent];
    if (!content) {
      continue;
    }

    self.shareableContent = content;
    [content release];

    display = [self findDisplayWithID:displayID];
    if (display) {
      BOOST_LOG(info) << "SCCapture found display "sv << displayID << " after refresh"sv;
      return display;
    }
  }

  return nil;
}

- (void)releaseCaptureSignals {
  if (self.frameSignal) {
    dispatch_semaphore_signal(self.frameSignal);
    dispatch_release(self.frameSignal);
    self.frameSignal = NULL;
  }

  if (self.captureSignal) {
    dispatch_semaphore_signal(self.captureSignal);
    dispatch_release(self.captureSignal);
    self.captureSignal = NULL;
  }
}

- (void)clearLatestSampleBuffer {
  if (self.latestSampleBuffer) {
    CFRelease(self.latestSampleBuffer);
    self.latestSampleBuffer = NULL;
  }
}

- (void)storeSampleBuffer:(CMSampleBufferRef)sampleBuffer {
  @synchronized(self) {
    if (self.stopping) {
      return;
    }

    BOOL shouldSignal = self.latestSampleBuffer == NULL;

    [self clearLatestSampleBuffer];
    self.latestSampleBuffer = (CMSampleBufferRef) CFRetain(sampleBuffer);

    if (shouldSignal && self.frameSignal) {
      dispatch_semaphore_signal(self.frameSignal);
    }
  }
}

- (SCShareableContent *)copyCurrentShareableContent {
  return copyShareableContent();
}

- (SCContentFilter *)newContentFilterWithDisplay:(SCDisplay *)display excludingWindows:(NSArray<SCWindow *> *)excludedWindows {
  return [[SCContentFilter alloc] initWithDisplay:display excludingWindows:excludedWindows];
}

- (void)afterDelay:(NSTimeInterval)delay perform:(dispatch_block_t)block {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (delay * NSEC_PER_SEC)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), block);
}

- (void)excludePrivacyIndicatorFromStream:(SCStream *)stream {
  SCStream *current = nil;
  CGDirectDisplayID displayID = 0;
  @synchronized(self) {
    if (self.stopping || self.stream != stream) {
      return;
    }
    current = [self.stream retain];
    displayID = self.displayID;
  }

  SCShareableContent *content = [self copyCurrentShareableContent];
  SCDisplay *display = nil;
  for (SCDisplay *candidate in content.displays) {
    if (candidate.displayID == displayID) {
      display = candidate;
      break;
    }
  }
  NSArray<SCWindow *> *excluded = privacyIndicatorWindows(content);
  if (display && excluded.count > 0) {
    SCContentFilter *filter = [self newContentFilterWithDisplay:display excludingWindows:excluded];
    // The lookup can block long enough for the capture to stop or move to a new stream; recheck under
    // the lock stopCapture takes so the update never reaches a stream that is being torn down.
    @synchronized(self) {
      if (!self.stopping && self.stream == current) {
        [current updateContentFilter:filter
                   completionHandler:^(NSError *update_error) {
                     if (update_error) {
                       BOOST_LOG(warning) << "SCCapture could not exclude the privacy indicator: "sv << error_description(update_error);
                     }
                   }];
      }
    }
    [filter release];
  }
  [content release];
  [current release];
}

- (SCStream *)startConfiguredStream {
  SCStream *stream = [[SCStream alloc] initWithFilter:self.contentFilter configuration:self.streamConfiguration delegate:self];
  NSError *output_error = nil;
  if (!stream || ![stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:nil error:&output_error]) {
    BOOST_LOG(error) << "SCCapture failed to create stream output: "sv << error_description(output_error);
    [stream release];
    return nil;
  }

  __block NSError *start_error = nil;
  dispatch_semaphore_t started = dispatch_semaphore_create(0);
  [stream startCaptureWithCompletionHandler:^(NSError *completion_error) {
    start_error = [completion_error retain];
    dispatch_semaphore_signal(started);
  }];
  dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
  dispatch_release(started);

  if (start_error) {
    BOOST_LOG(error) << "SCCapture failed to start capture stream: "sv << error_description(start_error);
    [start_error release];
    [stream release];
    return nil;
  }

  return stream;
}

- (dispatch_semaphore_t)captureVideoWithCursor:(BOOL)visible {
  dispatch_semaphore_t capture_signal = nil;

  @synchronized(self) {
    [self clearLatestSampleBuffer];
    [self releaseCaptureSignals];

    self.stopping = NO;
    self.streamFailed = NO;
    self.hdrStartFailed = NO;
    _updatingCursor = NO;
    self.captureSignal = dispatch_semaphore_create(0);
    self.frameSignal = dispatch_semaphore_create(0);

    SCDisplay *display = [self findDisplayWithIDRetrying:self.displayID];
    if (!display) {
      BOOST_LOG(error) << "SCCapture display not found after retries: "sv << self.displayID;
      [self releaseCaptureSignals];
      return nil;
    }

    // Fresh content, so indicator windows created since the last lookup are excluded too.
    SCShareableContent *content = [self copyCurrentShareableContent];
    SCContentFilter *filter = [self newContentFilterWithDisplay:display excludingWindows:privacyIndicatorWindows(content)];
    [content release];
    self.contentFilter = filter;
    [filter release];

    SCStreamConfiguration *config = [[SCStreamConfiguration alloc] init];
    config.width = self.frameWidth;
    config.height = self.frameHeight;
    config.pixelFormat = self.pixelFormat;
    config.showsCursor = visible;
    config.captureResolution = SCCaptureResolutionBest;
    config.preservesAspectRatio = YES;
    if (@available(macOS 15.0, *)) {
      if (self.hdrEnabled) {
        config.captureDynamicRange = SCCaptureDynamicRangeHDRCanonicalDisplay;
        config.colorSpaceName = kCGColorSpaceITUR_2100_PQ;
        config.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
      }
    }
    // Slightly below the target interval: an interval of exactly 1/fps beats against
    // WindowServer's delivery clock and suppresses frames that arrive marginally early.
    const int fps = MAX(self.frameRate, 1);
    config.minimumFrameInterval = CMTimeMake(9, fps * 10);
    // Request the documented maximum explicitly (the default has varied across macOS
    // releases). WindowServer only delivers while it has a free surface, so the pipeline
    // must keep the number of sample buffers it holds at once (latest-wins slot, image in
    // flight, encoder reference) well below this, or delivery stalls until one is returned.
    config.queueDepth = 8;
    self.streamConfiguration = config;
    [config release];

    capture_signal = self.captureSignal;
  }

  // Start the stream outside the lock: delivery callbacks synchronize on self.
  SCStream *stream = [self startConfiguredStream];

  // If HDR dynamic range capture is rejected by the runtime or display configuration, fail cleanly
  // so the capture loop can tear down and reinitialize both capture and VideoToolbox in SDR.
  if (!stream && self.hdrEnabled) {
    BOOST_LOG(warning) << "SCCapture HDR stream start failed; reinitializing capture in SDR"sv;
    @synchronized(self) {
      self.hdrStartFailed = YES;
      [self releaseCaptureSignals];
    }
    return nil;
  }

  // Apple documents only BGRA, l10r, 420v and 420f for SCStreamConfiguration.pixelFormat;
  // 10-bit sessions request the undocumented (but in practice accepted) x420. If the
  // runtime rejects it, retry with 8-bit 420v: VideoToolbox accepts 8-bit input into a
  // Main10 encode session, so the negotiated stream survives with 8-bit-sourced content.
  if (!stream && self.pixelFormat == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
    BOOST_LOG(warning) << "SCCapture 10-bit capture format was rejected, falling back to 8-bit capture"sv;
    @synchronized(self) {
      self.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
      self.streamConfiguration.pixelFormat = self.pixelFormat;
    }
    stream = [self startConfiguredStream];
  }

  if (!stream) {
    @synchronized(self) {
      [self releaseCaptureSignals];
    }
    return nil;
  }

  self.stream = stream;
  [stream release];

  BOOST_LOG(info) << "SCCapture stream configured: "sv << self.frameWidth << 'x' << self.frameHeight << " @ "sv << self.frameRate << " fps"sv
                  << (self.hdrEnabled ? " (HDR)"sv : ""sv);

  // Starting the capture is what makes macOS show the privacy indicator, so its windows may only
  // exist now. Look again shortly after and drop them from the filter.
  [self afterDelay:2.0
           perform:^{
             [self excludePrivacyIndicatorFromStream:stream];
           }];

  return capture_signal;
}

- (void)updateCursorVisibility:(BOOL)visible {
  SCStream *stream = self.stream;
  @synchronized(self) {
    // Coalesce requests: SCStream rejects overlapping configuration updates, and the capture
    // loop re-reads the flag after every completion, so only the in-flight value matters.
    if (!stream || self.streamFailed || _updatingCursor || self.streamConfiguration.showsCursor == visible) {
      return;
    }

    self.streamConfiguration.showsCursor = visible;
    _updatingCursor = YES;
  }

  // Keep capturing while the update is in flight: updateConfiguration: is asynchronous and
  // blocking here would stall frame delivery.
  [stream updateConfiguration:self.streamConfiguration
            completionHandler:^(NSError *update_error) {
              @synchronized(self) {
                if (self.stream != stream) {
                  // The stream was stopped or replaced while the update was in flight, so this
                  // outcome no longer describes the active capture.
                  return;
                }

                _updatingCursor = NO;
                if (update_error) {
                  BOOST_LOG(error) << "SCCapture failed to update cursor visibility: "sv << error_description(update_error);
                  self.streamFailed = YES;
                  if (self.frameSignal) {
                    dispatch_semaphore_signal(self.frameSignal);
                  }
                }
              }
            }];
}

- (CMSampleBufferRef)copyLatestSampleBuffer {
  @synchronized(self) {
    CMSampleBufferRef sampleBuffer = self.latestSampleBuffer;
    self.latestSampleBuffer = NULL;
    return sampleBuffer;
  }
}

- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
  if (type != SCStreamOutputTypeScreen) {
    return;
  }

  // No SCFrameStatus filtering: any sample buffer carrying pixels is a real update.
  if (!isUsableImageSampleBuffer(sampleBuffer)) {
    return;
  }

  [self storeSampleBuffer:sampleBuffer];
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)stop_error {
  @synchronized(self) {
    if (self.stopping) {
      return;
    }

    BOOST_LOG(error) << "SCCapture stream stopped: "sv << error_description(stop_error);
    self.streamFailed = YES;

    // Wake the capture loop so the pipeline tears down and reinitializes.
    if (self.frameSignal) {
      dispatch_semaphore_signal(self.frameSignal);
    }
    if (self.captureSignal) {
      dispatch_semaphore_signal(self.captureSignal);
    }
  }
}

- (void)stopCapture {
  SCStream *stream = nil;

  @synchronized(self) {
    self.stopping = YES;

    stream = [self.stream retain];
    self.stream = nil;
    self.contentFilter = nil;
    self.streamConfiguration = nil;

    [self clearLatestSampleBuffer];
    [self releaseCaptureSignals];
  }

  if (stream) {
    [stream stopCaptureWithCompletionHandler:^(NSError *stop_error) {}];
    [stream release];
  }
}

@end
