/**
 * @file tests/unit/platform/macos/test_sc_capture_loop.mm
 * @brief Unit tests for src/platform/macos/sc_capture_loop.* and the SCCapture stop delegate.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <deque>
  #include <memory>
  #include <vector>

  // lib includes
  #import <CoreMedia/CoreMedia.h>
  #import <CoreVideo/CoreVideo.h>
  #import <Foundation/Foundation.h>

  // local includes
  #import <src/platform/macos/sc_capture.h>
  #include <src/platform/macos/sc_capture_loop.h>

/**
 * @brief Stream double that completes configuration updates on demand.
 */
@interface CursorTestStream: NSObject
@property (nonatomic, copy) void (^updateCompletion)(NSError *);
@property (nonatomic, assign) int updateCount;
@end

@implementation CursorTestStream

- (void)updateConfiguration:(SCStreamConfiguration *)configuration completionHandler:(void (^)(NSError *))completion {
  ++self.updateCount;
  self.updateCompletion = completion;
}

- (void)stopCaptureWithCompletionHandler:(void (^)(NSError *))completion {
  completion(nil);
}

- (void)completeUpdateWithError:(NSError *)error {
  void (^completion)(NSError *) = [self.updateCompletion copy];
  self.updateCompletion = nil;
  if (completion) {
    completion(error);
    [completion release];
  }
}

@end

namespace {
  using namespace std::chrono_literals;

  /**
   * @brief Build a small sample buffer that needs no capture permission.
   *
   * @return Retained sample buffer wrapping a blank NV12 pixel buffer.
   */
  CMSampleBufferRef make_sample_buffer() {
    CVPixelBufferRef pixel_buffer = nullptr;
    CVPixelBufferCreate(kCFAllocatorDefault, 16, 16, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, nullptr, &pixel_buffer);

    CMVideoFormatDescriptionRef format_desc = nullptr;
    CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, &format_desc);

    CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
    CMSampleBufferRef sample_buffer = nullptr;
    CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, YES, nullptr, nullptr, format_desc, &timing, &sample_buffer);

    CFRelease(format_desc);
    CVPixelBufferRelease(pixel_buffer);
    return sample_buffer;
  }

  /**
   * @brief Image type handed out by the fake pipeline.
   */
  struct test_img_t: platf::img_t {};

  /**
   * @brief Scripted stand-in for an SCStream.
   *
   * Each wait consumes the next event: a frame delivers a sample buffer, a timeout delivers
   * nothing, and a stop makes the source report an unexpected stream stop.
   */
  class fake_frame_source_t: public platf::sckit::frame_source_t {
  public:
    /**
     * @brief Scripted stream events.
     */
    enum class event_e {
      timeout,  ///< No frame arrived within the poll interval.
      frame,  ///< A frame is available.
      stop  ///< The stream stopped on its own.
    };

    bool start_result = true;  ///< Result returned by start().
    std::deque<event_e> events;  ///< Events replayed in order.
    int start_calls = 0;  ///< Number of start() calls.
    int stop_calls = 0;  ///< Number of stop() calls.
    int waits = 0;  ///< Number of wait_frame() calls.

    bool initial_cursor = true;  ///< Cursor visibility passed to start().
    std::vector<bool> cursor_updates;  ///< Cursor visibility sampled on each poll.

    bool start(bool cursor_visible) override {
      initial_cursor = cursor_visible;
      ++start_calls;
      return start_result;
    }

    void update_cursor_visibility(bool cursor_visible) override {
      cursor_updates.push_back(cursor_visible);
    }

    void wait_frame(std::chrono::nanoseconds) override {
      ++waits;
    }

    [[nodiscard]] bool stopped() const override {
      return !events.empty() && events.front() == event_e::stop;
    }

    CMSampleBufferRef copy_latest_sample_buffer() override {
      if (events.empty()) {
        return nullptr;
      }
      const auto event = events.front();
      events.pop_front();
      return event == event_e::frame ? make_sample_buffer() : nullptr;
    }

    void stop() override {
      ++stop_calls;
    }
  };

  /**
   * @brief Fake pipeline recording what the loop pushes and controlling when it interrupts.
   */
  struct fake_pipeline_t {
    std::atomic<bool> cursor {true};  ///< Cursor visibility shared with the loop.
    bool toggle_cursor_on_push = false;  ///< Whether each push simulates a shortcut press.
    bool pull_ok = true;  ///< Whether pull_free_image_cb hands out an image.
    bool process_ok = true;  ///< Whether process_frame accepts the sample buffer.
    int push_limit = 1000;  ///< push_captured_image_cb interrupts once this many pushes happened.
    int processed = 0;  ///< Number of process_frame calls.
    std::vector<bool> pushed;  ///< frame_captured flag of every push, in order.

    /**
     * @brief Run the loop against this pipeline.
     *
     * @param source Scripted stream.
     * @param policy Backend policy under test.
     * @return Loop status.
     */
    platf::capture_e run(fake_frame_source_t &source, platf::sckit::backend_policy_t &policy) {
      return platf::sckit::run_capture_loop(
        source,
        policy,
        [this](std::shared_ptr<platf::img_t> &&, bool frame_captured) {
          pushed.push_back(frame_captured);
          if (toggle_cursor_on_push) {
            cursor = !cursor;
          }
          return static_cast<int>(pushed.size()) < push_limit;
        },
        [this](std::shared_ptr<platf::img_t> &img_out) {
          img_out = std::make_shared<test_img_t>();
          return pull_ok;
        },
        [this](CMSampleBufferRef, platf::img_t *) {
          ++processed;
          return process_ok;
        },
        1ms,
        cursor
      );
    }
  };
}  // namespace

TEST(SCCaptureLoop, StreamStartFailureReturnsReinitAndRecordsFailure) {
  fake_frame_source_t source;
  source.start_result = false;
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::reinit);
  EXPECT_TRUE(policy.stream_start_failed());
  EXPECT_EQ(source.start_calls, 1);
  EXPECT_EQ(source.stop_calls, 0);
  EXPECT_TRUE(pipeline.pushed.empty());
}

TEST(SCCaptureLoop, UnexpectedStreamStopReturnsReinit) {
  using event_e = fake_frame_source_t::event_e;
  fake_frame_source_t source;
  source.events = {event_e::frame, event_e::frame, event_e::stop};
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::reinit);
  EXPECT_EQ(pipeline.pushed, (std::vector<bool> {true, true}));
  EXPECT_EQ(pipeline.processed, 2);
  EXPECT_EQ(source.stop_calls, 1);
  EXPECT_FALSE(policy.stream_start_failed());
}

TEST(SCCaptureLoop, PollTimeoutReportsRepeatFrame) {
  using event_e = fake_frame_source_t::event_e;
  fake_frame_source_t source;
  source.events = {event_e::timeout, event_e::frame};
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.push_limit = 2;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::ok);
  EXPECT_EQ(pipeline.pushed, (std::vector<bool> {false, true}));
  EXPECT_EQ(pipeline.processed, 1);
  EXPECT_EQ(source.stop_calls, 1);
}

TEST(SCCaptureLoop, SamplesCursorAtStartupAndOnPollsWithoutFrames) {
  using event_e = fake_frame_source_t::event_e;
  fake_frame_source_t source;
  source.events = {event_e::frame, event_e::timeout, event_e::frame};
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.cursor = false;
  pipeline.toggle_cursor_on_push = true;
  pipeline.push_limit = 3;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::ok);
  EXPECT_FALSE(source.initial_cursor);
  EXPECT_EQ(source.cursor_updates, (std::vector<bool> {false, true, false}));
  EXPECT_EQ(source.start_calls, 1);
  EXPECT_EQ(source.stop_calls, 1);
}

TEST(SCCaptureLoop, PipelineInterruptOnPullReturnsOk) {
  using event_e = fake_frame_source_t::event_e;
  fake_frame_source_t source;
  source.events = {event_e::frame};
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.pull_ok = false;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::ok);
  EXPECT_TRUE(pipeline.pushed.empty());
  EXPECT_EQ(pipeline.processed, 0);
  EXPECT_EQ(source.stop_calls, 1);
}

TEST(SCCaptureLoop, UnusableFrameIsSkipped) {
  using event_e = fake_frame_source_t::event_e;
  fake_frame_source_t source;
  source.events = {event_e::frame, event_e::stop};
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.process_ok = false;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::reinit);
  EXPECT_EQ(pipeline.processed, 1);
  EXPECT_TRUE(pipeline.pushed.empty());
  EXPECT_EQ(source.stop_calls, 1);
}

TEST(SCCaptureLoop, BackendPolicyStreamStartFailureIsTakenOnce) {
  platf::sckit::backend_policy_t policy;

  EXPECT_FALSE(policy.stream_start_failed());
  EXPECT_FALSE(policy.take_stream_start_failure());

  policy.note_stream_start_failure();

  // Peeking leaves the failure for the display rebuild to take.
  EXPECT_TRUE(policy.stream_start_failed());
  EXPECT_TRUE(policy.stream_start_failed());
  EXPECT_TRUE(policy.take_stream_start_failure());

  // Only that rebuild falls back; later displays try ScreenCaptureKit again.
  EXPECT_FALSE(policy.stream_start_failed());
  EXPECT_FALSE(policy.take_stream_start_failure());

  // Repeated failures before a rebuild still steer only one rebuild.
  policy.note_stream_start_failure();
  policy.note_stream_start_failure();
  EXPECT_TRUE(policy.take_stream_start_failure());
  EXPECT_FALSE(policy.take_stream_start_failure());
}

TEST(SCCaptureLoop, StreamStartFailureFallsBackForOneRebuildThenRetriesSckit) {
  using event_e = fake_frame_source_t::event_e;
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.push_limit = 1;

  // The first stream can't start (e.g. the session is locked).
  fake_frame_source_t failing;
  failing.start_result = false;
  EXPECT_EQ(pipeline.run(failing, policy), platf::capture_e::reinit);

  // The rebuild that follows takes the failure and uses AVFoundation.
  EXPECT_TRUE(policy.take_stream_start_failure());

  // The next rebuild tries ScreenCaptureKit, which now starts and captures.
  EXPECT_FALSE(policy.take_stream_start_failure());
  fake_frame_source_t recovered;
  recovered.events = {event_e::frame};
  EXPECT_EQ(pipeline.run(recovered, policy), platf::capture_e::ok);
  EXPECT_EQ(pipeline.pushed, (std::vector<bool> {true}));
  EXPECT_FALSE(policy.stream_start_failed());
}

TEST(SCCaptureLoop, StopDelegateMarksStreamFailedUnlessStopping) {
  if (@available(macOS 14.0, *)) {
    SCCapture *capture = [[SCCapture alloc] init];
    ASSERT_NE(capture, nil);

    SCStream *stream = nil;
    NSError *error = [NSError errorWithDomain:@"test" code:1 userInfo:nil];
    [capture stream:stream didStopWithError:error];
    EXPECT_TRUE(capture.streamFailed);

    // A stop requested by the backend itself must not look like a failure.
    capture.streamFailed = NO;
    [capture stopCapture];
    [capture stream:stream didStopWithError:error];
    EXPECT_FALSE(capture.streamFailed);

    [capture release];
  }
}

TEST(SCCaptureLoop, SerializesCursorUpdatesAndPreservesStreamConfiguration) {
  if (@available(macOS 14.0, *)) {
    SCCapture *capture = [[[SCCapture alloc] init] autorelease];
    CursorTestStream *stream = [[[CursorTestStream alloc] init] autorelease];
    capture.stream = (SCStream *) stream;
    capture.streamConfiguration = [[[SCStreamConfiguration alloc] init] autorelease];
    capture.streamConfiguration.showsCursor = YES;
    capture.streamConfiguration.pixelFormat = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;

    [capture updateCursorVisibility:YES];
    EXPECT_EQ(stream.updateCount, 0);
    [capture updateCursorVisibility:NO];
    EXPECT_EQ(stream.updateCount, 1);
    EXPECT_FALSE(capture.streamConfiguration.showsCursor);

    [capture updateCursorVisibility:YES];
    EXPECT_EQ(stream.updateCount, 1);
    [stream completeUpdateWithError:nil];
    [capture updateCursorVisibility:YES];
    EXPECT_EQ(stream.updateCount, 2);
    EXPECT_TRUE(capture.streamConfiguration.showsCursor);
    EXPECT_EQ(capture.streamConfiguration.pixelFormat, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

    [capture stopCapture];
    [stream completeUpdateWithError:[NSError errorWithDomain:@"test" code:1 userInfo:nil]];
    EXPECT_FALSE(capture.streamFailed);
    [capture updateCursorVisibility:NO];
    EXPECT_EQ(stream.updateCount, 2);
  }
}

TEST(SCCaptureLoop, FailedCursorUpdateWakesCaptureForReinitialization) {
  if (@available(macOS 14.0, *)) {
    SCCapture *capture = [[[SCCapture alloc] init] autorelease];
    CursorTestStream *stream = [[[CursorTestStream alloc] init] autorelease];
    capture.stream = (SCStream *) stream;
    capture.streamConfiguration = [[[SCStreamConfiguration alloc] init] autorelease];
    capture.streamConfiguration.showsCursor = YES;
    capture.frameSignal = dispatch_semaphore_create(0);

    [capture updateCursorVisibility:NO];
    [stream completeUpdateWithError:[NSError errorWithDomain:@"test" code:1 userInfo:nil]];
    EXPECT_TRUE(capture.streamFailed);
    EXPECT_EQ(dispatch_semaphore_wait(capture.frameSignal, DISPATCH_TIME_NOW), 0);
    [capture updateCursorVisibility:YES];
    EXPECT_EQ(stream.updateCount, 1);
    [capture stopCapture];
  }
}
#endif
