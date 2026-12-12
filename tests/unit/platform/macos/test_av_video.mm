/**
 * @file tests/unit/platform/macos/test_av_video.mm
 * @brief Regression tests for AVFoundation cursor visibility.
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
 * @brief AVVideo controller that simulates startup without creating a capture session.
 */
@interface CursorTestAVVideo: AVVideo
@property (nonatomic, copy) dispatch_semaphore_t (^startCapture)(void);  ///< Supplies the stop signal or nil on startup failure.
@end

@implementation CursorTestAVVideo

- (dispatch_semaphore_t)capture:(FrameCallbackBlock)frameCallback {
  return self.startCapture();
}

- (void)dealloc {
  [_startCapture release];
  [super dealloc];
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
    CursorTestAVVideo *capture = [[[CursorTestAVVideo alloc] init] autorelease];
    CursorTestInput *input = [[[CursorTestInput alloc] init] autorelease];
    input.capturesCursor = YES;
    input.writes = 0;
    Ivar screen_input = class_getInstanceVariable([AVVideo class], "_screenInput");
    ASSERT_NE(screen_input, nullptr);
    object_setIvar(capture, screen_input, input);

    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
    // Unblock the test if capture stops polling cursor visibility.
    dispatch_retain(stopped);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
      dispatch_semaphore_signal(stopped);
      dispatch_release(stopped);
    });

    __block BOOL visible = NO;
    capture.startCapture = ^dispatch_semaphore_t {
      EXPECT_FALSE(input.capturesCursor);
      visible = YES;
      return stopped;
    };

    const BOOL completed = [capture
      capture:^bool(CMSampleBufferRef) {
        ADD_FAILURE() << "This capture should deliver no frames";
        return false;
      }
      cursorVisibility:^BOOL {
        if (visible) {
          dispatch_semaphore_signal(stopped);
        }
        return visible;
      }];
    EXPECT_TRUE(completed);
    EXPECT_TRUE(input.capturesCursor);
    EXPECT_EQ(input.writes, 2);
    dispatch_release(stopped);
  }
}

TEST(AVVideoCursor, ReturnsFailureWhenCaptureCannotStart) {
  @autoreleasepool {
    CursorTestAVVideo *capture = [[[CursorTestAVVideo alloc] init] autorelease];
    capture.startCapture = ^dispatch_semaphore_t {
      return nil;
    };

    EXPECT_FALSE([capture
      capture:^bool(CMSampleBufferRef) {
        return false;
      }
      cursorVisibility:^BOOL {
        return NO;
      }]);
  }
}
#endif
