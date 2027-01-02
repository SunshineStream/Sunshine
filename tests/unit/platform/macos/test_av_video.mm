/**
 * @file tests/unit/platform/macos/test_av_video.mm
 * @brief Regression tests for AVFoundation capture, display sleep and cursor visibility.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // lib includes
  #import <objc/runtime.h>

  // local includes
  #import "src/platform/macos/av_video.h"

/**
 * @brief Screen input double that records cursor visibility writes.
 */
@interface CursorTestInput: NSObject
@property (nonatomic, assign) BOOL capturesCursor;  ///< Most recently applied cursor visibility.
@property (nonatomic, assign) int writes;  ///< Number of cursor visibility writes.
@end

@implementation CursorTestInput
@synthesize capturesCursor = _capturesCursor;

- (void)setCapturesCursor:(BOOL)visible {
  _capturesCursor = visible;
  ++self.writes;
}

@end

/**
 * @brief Exercise the real output and delegate queue without needing screen recording permission.
 */
@interface TestCaptureSession: NSObject
@property (nonatomic, assign) AVCaptureVideoDataOutput *output;  ///< Output attached by the capture loop.
@property (nonatomic, assign, getter=isRunning) BOOL running;  ///< Whether the loop started the session.
@property (nonatomic, assign) BOOL failStart;  ///< Simulate a session that cannot start running.
@property (nonatomic, assign) BOOL rejectOutput;  ///< Simulate failure to attach an output.
@end

@implementation TestCaptureSession

- (BOOL)canAddOutput:(AVCaptureOutput *)output {
  return !self.rejectOutput;
}

- (void)addOutput:(AVCaptureVideoDataOutput *)output {
  self.output = output;
}

- (void)startRunning {
  self.running = !self.failStart;
}

- (void)stopRunning {
  self.running = NO;
}

- (void)removeOutput:(AVCaptureVideoDataOutput *)output {
  EXPECT_FALSE(self.running);
  EXPECT_EQ(self.output, output);
  EXPECT_EQ(output.sampleBufferDelegate, nil);
  self.output = nil;
}

@end

/**
 * @brief Control display sleep independently of frame delivery.
 */
@interface TestAVVideo: AVVideo
@property (nonatomic, assign) BOOL asleep;  ///< Simulated display power state.
@end

@implementation TestAVVideo

- (instancetype)init {
  self = [super init];
  self.session = (AVCaptureSession *) [[TestCaptureSession alloc] init];
  self.pixelFormat = kCVPixelFormatType_32BGRA;
  [self setFrameWidth:1280 frameHeight:720];
  return self;
}

- (BOOL)isDisplayAsleep {
  return self.asleep;
}

@end

/**
 * @brief Exercise the real setter against a screen input double.
 */
TEST(AVVideoCursor, HidesAndRestoresCursorWithoutRedundantWrites) {
  @autoreleasepool {
    AVVideo *capture = [[[AVVideo alloc] init] autorelease];
    CursorTestInput *input = [[[CursorTestInput alloc] init] autorelease];
    input.capturesCursor = YES;
    input.writes = 0;
    Ivar screen_input = class_getInstanceVariable([AVVideo class], "_screenInput");
    ASSERT_NE(screen_input, nullptr);
    object_setIvar(capture, screen_input, input);

    [capture setCapturesCursor:NO];
    EXPECT_FALSE(input.capturesCursor);
    EXPECT_EQ(input.writes, 1);
    [capture setCapturesCursor:NO];
    EXPECT_EQ(input.writes, 1);
    [capture setCapturesCursor:YES];
    EXPECT_TRUE(input.capturesCursor);
    EXPECT_EQ(input.writes, 2);
  }
}

TEST(AVVideoCursor, StartsHiddenAndAppliesToggleWithNoFrames) {
  @autoreleasepool {
    TestAVVideo *capture = [[[TestAVVideo alloc] init] autorelease];
    CursorTestInput *input = [[[CursorTestInput alloc] init] autorelease];
    input.capturesCursor = YES;
    input.writes = 0;
    Ivar screen_input = class_getInstanceVariable([AVVideo class], "_screenInput");
    ASSERT_NE(screen_input, nullptr);
    object_setIvar(capture, screen_input, input);

    __block int polls = 0;
    const auto result = [capture
      capture:^bool(CMSampleBufferRef sample) {
        EXPECT_EQ(sample, nullptr);
        return ++polls < 3;
      }
      cursorVisibility:^BOOL {
        return polls > 0;
      }];
    EXPECT_EQ(result, AVVideoCaptureStopped);
    EXPECT_EQ(polls, 3);
    EXPECT_TRUE(input.capturesCursor);
    EXPECT_EQ(input.writes, 2);
  }
}

TEST(AVVideoCapture, ReturnsFailureWhenCaptureCannotStart) {
  @autoreleasepool {
    TestAVVideo *capture = [[[TestAVVideo alloc] init] autorelease];
    auto *session = (TestCaptureSession *) capture.session;
    for (const bool reject : {true, false}) {
      session.rejectOutput = reject;
      session.failStart = !reject;
      const auto result = [capture
        capture:^bool(CMSampleBufferRef) {
          ADD_FAILURE() << "Unexpected frame callback";
          return false;
        }
        cursorVisibility:^BOOL {
          return NO;
        }];
      EXPECT_EQ(result, AVVideoCaptureFailed);
      EXPECT_EQ(session.output, nil);
      EXPECT_FALSE(session.running);
    }
  }
}

TEST(AVVideoCapture, RebuildsOnlyAfterSleepAndWakeWithoutFrames) {
  @autoreleasepool {
    TestAVVideo *capture = [[[TestAVVideo alloc] init] autorelease];
    auto *session = (TestCaptureSession *) capture.session;
    __block int polls = 0;
    const auto result = [capture
      capture:^bool(CMSampleBufferRef sample) {
        EXPECT_EQ(sample, nullptr);
        EXPECT_TRUE(session.running);
        ++polls;
        capture.asleep = polls == 2 || polls == 3;
        return polls < 5;
      }
      cursorVisibility:^BOOL {
        return YES;
      }];
    EXPECT_EQ(result, AVVideoCaptureWoke);
    EXPECT_EQ(polls, 4);
    EXPECT_FALSE(session.running);
    EXPECT_EQ(session.output, nil);
  }
}

TEST(AVVideoCapture, DisconnectStopsWithoutWakingOrRebuilding) {
  @autoreleasepool {
    TestAVVideo *capture = [[[TestAVVideo alloc] init] autorelease];
    auto *session = (TestCaptureSession *) capture.session;
    for (const bool wake_on_disconnect : {false, true}) {
      capture.asleep = YES;
      __block int polls = 0;
      const auto result = [capture
        capture:^bool(CMSampleBufferRef sample) {
          EXPECT_EQ(sample, nullptr);
          if (++polls == 1) {
            return true;
          }
          capture.asleep = !wake_on_disconnect;
          return false;
        }
        cursorVisibility:^BOOL {
          return YES;
        }];
      EXPECT_EQ(result, AVVideoCaptureStopped);
      EXPECT_EQ(polls, 2);
      EXPECT_FALSE(session.running);
      EXPECT_EQ(session.output, nil);
    }
  }
}

TEST(AVVideoCapture, DeliversNewestSampleAndDrainsPendingDeliveryOnStop) {
  @autoreleasepool {
    TestAVVideo *capture = [[[TestAVVideo alloc] init] autorelease];
    auto *session = (TestCaptureSession *) capture.session;
    CMSampleBufferRef first = nullptr;
    CMSampleBufferRef second = nullptr;
    ASSERT_EQ(CMSampleBufferCreateReady(nullptr, nullptr, nullptr, 0, 0, nullptr, 0, nullptr, &first), noErr);
    ASSERT_EQ(CMSampleBufferCreateReady(nullptr, nullptr, nullptr, 0, 0, nullptr, 0, nullptr, &second), noErr);
    __block int polls = 0;
    const auto result = [capture
      capture:^bool(CMSampleBufferRef sample) {
        auto *output = session.output;
        auto *connection = [AVCaptureConnection connectionWithInputPorts:@[] output:output];
        dispatch_queue_t queue = output.sampleBufferCallbackQueue;
        if (++polls == 1) {
          EXPECT_EQ(sample, nullptr);
          dispatch_sync(queue, ^{
            [capture captureOutput:output didOutputSampleBuffer:first fromConnection:connection];
            [capture captureOutput:output didOutputSampleBuffer:second fromConnection:connection];
          });
          return true;
        }
        EXPECT_EQ(sample, second);
        dispatch_async(queue, ^{
          [capture captureOutput:output didOutputSampleBuffer:first fromConnection:connection];
        });
        return false;
      }
      cursorVisibility:^BOOL {
        return NO;
      }];
    EXPECT_EQ(result, AVVideoCaptureStopped);
    EXPECT_EQ(polls, 2);
    EXPECT_EQ(session.output, nil);
    EXPECT_EQ(CFGetRetainCount(first), 1);
    EXPECT_EQ(CFGetRetainCount(second), 1);
    CFRelease(first);
    CFRelease(second);
  }
}
#endif
