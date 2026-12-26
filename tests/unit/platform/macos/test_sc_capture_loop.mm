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
  #include <thread>
  #include <vector>

  // lib includes
  #import <CoreMedia/CoreMedia.h>
  #import <CoreVideo/CoreVideo.h>
  #import <Foundation/Foundation.h>

  // local includes
  #import <src/platform/macos/sc_capture.h>
  #include <src/platform/macos/sc_capture_loop.h>
  #include <src/utility.h>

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
    bool hdr_failed = false;  ///< Whether a failed start() came from HDR setup.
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

    [[nodiscard]] bool hdr_start_failed() const override {
      return hdr_failed;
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

/**
 * @brief Stand-in for SCRunningApplication.
 */
@interface FakeRunningApplication: NSObject
@property (nonatomic, copy) NSString *bundleIdentifier;  ///< Owning application's bundle identifier.
@end

@implementation FakeRunningApplication

- (void)dealloc {
  [_bundleIdentifier release];
  [super dealloc];
}

@end

/**
 * @brief Stand-in for SCWindow.
 */
@interface FakeWindow: NSObject
@property (nonatomic, copy) NSString *title;  ///< Window title.
@property (nonatomic, retain) FakeRunningApplication *owningApplication;  ///< Owning application, or nil for WindowServer.
@end

@implementation FakeWindow

- (void)dealloc {
  [_title release];
  [_owningApplication release];
  [super dealloc];
}

@end

/**
 * @brief Stand-in for SCDisplay.
 */
@interface FakeDisplay: NSObject
@property (nonatomic, assign) CGDirectDisplayID displayID;  ///< Display identifier.
@end

@implementation FakeDisplay
@end

/**
 * @brief Stand-in for SCShareableContent.
 */
@interface FakeShareableContent: NSObject
@property (nonatomic, retain) NSArray *windows;  ///< FakeWindow objects.
@property (nonatomic, retain) NSArray *displays;  ///< FakeDisplay objects.
@end

@implementation FakeShareableContent

- (void)dealloc {
  [_windows release];
  [_displays release];
  [super dealloc];
}

@end

/**
 * @brief Content filter recorded by TestSCCapture instead of an SCContentFilter.
 */
@interface FakeContentFilter: NSObject
@property (nonatomic, retain) id display;  ///< Display the filter captures.
@property (nonatomic, retain) NSArray *excludedWindows;  ///< Windows the filter leaves out.
@end

@implementation FakeContentFilter

- (void)dealloc {
  [_display release];
  [_excludedWindows release];
  [super dealloc];
}

@end

/**
 * @brief Stand-in for a started SCStream, recording filter updates.
 */
@interface FakeStream: NSObject
@property (nonatomic, retain) id initialFilter;  ///< Content filter the stream was started with.
@property (nonatomic, retain) NSMutableArray *updates;  ///< Filters passed to updateContentFilter, in order.
@property (nonatomic, retain) NSError *updateError;  ///< Error each update completes with, or nil.
@property (nonatomic, assign) int completions;  ///< Update completion handlers that ran.
@end

@implementation FakeStream

- (instancetype)init {
  self = [super init];
  if (self) {
    _updates = [[NSMutableArray alloc] init];
  }
  return self;
}

- (void)dealloc {
  [_initialFilter release];
  [_updates release];
  [_updateError release];
  [super dealloc];
}

- (void)updateContentFilter:(id)filter completionHandler:(void (^)(NSError *))completionHandler {
  [self.updates addObject:filter];
  completionHandler(self.updateError);
  self.completions = self.completions + 1;
}

- (void)stopCaptureWithCompletionHandler:(void (^)(NSError *))completionHandler {
  completionHandler(nil);
}

@end

/**
 * @brief SCCapture with ScreenCaptureKit replaced by fakes and the delayed check run by hand.
 */
API_AVAILABLE(macos(14.0))
@interface TestSCCapture: SCCapture
@property (nonatomic, retain) FakeShareableContent *currentContent;  ///< Returned by each content lookup; nil fails it.
@property (nonatomic, retain) NSMutableArray *filters;  ///< Content filters created, in order.
@property (nonatomic, retain) NSMutableArray *startedStreams;  ///< Streams started, in order.
@property (nonatomic, retain) NSMutableArray *scheduled;  ///< Delayed blocks, run by the test.
@property (nonatomic) BOOL stopDuringLookup;  ///< Stop the capture from inside the next content lookup.
@end

/**
 * @brief Number of TestSCCapture instances deallocated so far.
 */
static int test_capture_deallocs = 0;

@implementation TestSCCapture

- (instancetype)init {
  self = [super init];
  if (self) {
    _filters = [[NSMutableArray alloc] init];
    _startedStreams = [[NSMutableArray alloc] init];
    _scheduled = [[NSMutableArray alloc] init];
  }
  return self;
}

- (void)dealloc {
  [self stopCapture];
  [_currentContent release];
  [_filters release];
  [_startedStreams release];
  [_scheduled release];
  ++test_capture_deallocs;
  [super dealloc];
}

- (SCShareableContent *)copyCurrentShareableContent {
  if (self.stopDuringLookup) {
    self.stopDuringLookup = NO;
    [self stopCapture];
  }
  return (SCShareableContent *) [self.currentContent retain];
}

- (SCContentFilter *)newContentFilterWithDisplay:(SCDisplay *)display excludingWindows:(NSArray<SCWindow *> *)excludedWindows {
  FakeContentFilter *filter = [[FakeContentFilter alloc] init];
  filter.display = display;
  filter.excludedWindows = excludedWindows;
  [self.filters addObject:filter];
  return (SCContentFilter *) filter;
}

- (SCStream *)startConfiguredStream {
  FakeStream *stream = [[FakeStream alloc] init];
  stream.initialFilter = self.contentFilter;
  [self.startedStreams addObject:stream];
  return (SCStream *) stream;
}

- (void)afterDelay:(NSTimeInterval)delay perform:(dispatch_block_t)block {
  dispatch_block_t copied = [block copy];
  [self.scheduled addObject:copied];
  [copied release];
}

/**
 * @brief Run a delayed block that captureVideoWithCursor: scheduled.
 *
 * @param index Position of the block in scheduling order.
 */
- (void)runScheduled:(NSUInteger)index {
  ((dispatch_block_t) self.scheduled[index])();
}

@end

namespace {
  constexpr CGDirectDisplayID test_display_id = 7;  ///< Display the tests capture.

  /**
   * @brief Make a fake window.
   *
   * @param title Window title.
   * @param bundle_identifier Owning application's bundle identifier, or nil for a WindowServer window.
   * @return Autoreleased window.
   */
  FakeWindow *make_window(NSString *title, NSString *bundle_identifier) {
    FakeWindow *window = [[[FakeWindow alloc] init] autorelease];
    window.title = title;
    if (bundle_identifier) {
      FakeRunningApplication *app = [[[FakeRunningApplication alloc] init] autorelease];
      app.bundleIdentifier = bundle_identifier;
      window.owningApplication = app;
    }
    return window;
  }

  /**
   * @brief Make fake shareable content.
   *
   * @param display_ids Displays it lists.
   * @param windows Windows it lists.
   * @return Autoreleased content.
   */
  FakeShareableContent *make_content(std::vector<CGDirectDisplayID> display_ids, NSArray *windows) {
    NSMutableArray *displays = [NSMutableArray array];
    for (auto id : display_ids) {
      FakeDisplay *display = [[[FakeDisplay alloc] init] autorelease];
      display.displayID = id;
      [displays addObject:display];
    }
    FakeShareableContent *content = [[[FakeShareableContent alloc] init] autorelease];
    content.displays = displays;
    content.windows = windows;
    return content;
  }

  /**
   * @brief Release a test capture, first dropping the scheduled blocks that retain it.
   */
  struct capture_disposer_t {
    /**
     * @brief Clear the capture's scheduled blocks, then release it.
     *
     * @param capture Capture to release.
     */
    API_AVAILABLE(macos(14.0))

    void operator()(TestSCCapture *capture) const {
      [capture.scheduled removeAllObjects];
      [capture release];
    }
  };

  /**
   * @brief Owner of a test capture that releases it when the test exits, including early on a failed `ASSERT_*`.
   */
  API_AVAILABLE(macos(14.0))
  typedef std::unique_ptr<TestSCCapture, capture_disposer_t> capture_owner_t;

  /**
   * @brief Make a capture of `test_display_id` that sees `content`.
   *
   * @param content Shareable content for display lookup and every refresh.
   * @return Owner of the capture.
   */
  API_AVAILABLE(macos(14.0))

  capture_owner_t make_capture(FakeShareableContent *content) {
    capture_owner_t owner {[[TestSCCapture alloc] init]};
    TestSCCapture *capture = owner.get();
    capture.displayID = test_display_id;
    capture.frameRate = 60;
    capture.pixelFormat = kCVPixelFormatType_32BGRA;
    [capture setFrameWidth:1920 frameHeight:1080];
    capture.shareableContent = (SCShareableContent *) content;
    capture.currentContent = content;
    return owner;
  }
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

TEST(SCCaptureLoop, HdrStartFailureReturnsReinitWithoutDowngradingToAvFoundation) {
  fake_frame_source_t source;
  source.start_result = false;
  source.hdr_failed = true;
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;

  EXPECT_EQ(pipeline.run(source, policy), platf::capture_e::reinit);
  EXPECT_TRUE(policy.hdr_capture_failed());
  EXPECT_FALSE(policy.stream_start_failed());
  EXPECT_EQ(source.start_calls, 1);
  EXPECT_EQ(source.stop_calls, 0);
  EXPECT_TRUE(pipeline.pushed.empty());
}

TEST(SCCaptureLoop, BackendPolicyHdrCaptureFailureIsTakenOnce) {
  platf::sckit::backend_policy_t policy;

  EXPECT_FALSE(policy.hdr_capture_failed());
  EXPECT_FALSE(policy.take_hdr_capture_failure());

  policy.note_hdr_capture_failure();

  EXPECT_TRUE(policy.hdr_capture_failed());
  EXPECT_TRUE(policy.hdr_capture_failed());
  EXPECT_TRUE(policy.take_hdr_capture_failure());

  EXPECT_FALSE(policy.hdr_capture_failed());
  EXPECT_FALSE(policy.take_hdr_capture_failure());
}

TEST(SCCaptureLoop, HdrFailureThenSdrFailureEscalatesToAvFoundation) {
  using event_e = fake_frame_source_t::event_e;
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;
  pipeline.push_limit = 1;

  // First attempt fails specifically due to HDR configuration: keep ScreenCaptureKit for SDR retry.
  fake_frame_source_t hdr_failing;
  hdr_failing.start_result = false;
  hdr_failing.hdr_failed = true;
  EXPECT_EQ(pipeline.run(hdr_failing, policy), platf::capture_e::reinit);
  EXPECT_TRUE(policy.take_hdr_capture_failure());
  EXPECT_FALSE(policy.stream_start_failed());

  // Second attempt fails in SDR on ScreenCaptureKit: escalate to AVFoundation fallback.
  fake_frame_source_t sdr_failing;
  sdr_failing.start_result = false;
  EXPECT_EQ(pipeline.run(sdr_failing, policy), platf::capture_e::reinit);
  EXPECT_TRUE(policy.take_stream_start_failure());
  EXPECT_FALSE(policy.hdr_capture_failed());

  // Subsequent rebuild tries ScreenCaptureKit again and succeeds.
  fake_frame_source_t recovered;
  recovered.events = {event_e::frame};
  EXPECT_EQ(pipeline.run(recovered, policy), platf::capture_e::ok);
  EXPECT_EQ(pipeline.pushed, (std::vector<bool> {true}));
}

TEST(SCCaptureLoop, HdrFailureSurvivesInterleavedSdrAndSoftwareRequests) {
  platf::sckit::backend_policy_t policy;
  fake_pipeline_t pipeline;

  fake_frame_source_t hdr_failing;
  hdr_failing.start_result = false;
  hdr_failing.hdr_failed = true;
  EXPECT_EQ(pipeline.run(hdr_failing, policy), platf::capture_e::reinit);
  ASSERT_TRUE(policy.hdr_capture_failed());

  // Unrelated SDR or software display creation must leave the pending HDR retry intact.
  EXPECT_FALSE(policy.take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 0));
  EXPECT_TRUE(policy.hdr_capture_failed());

  EXPECT_FALSE(policy.take_hdr_capture_failure_for(platf::mem_type_e::system, 1));
  EXPECT_TRUE(policy.hdr_capture_failed());

  // Only the matching HDR VideoToolbox rebuild consumes the pending retry once.
  EXPECT_TRUE(policy.take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 1));
  EXPECT_FALSE(policy.hdr_capture_failed());
  EXPECT_FALSE(policy.take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 1));
}

TEST(SCCaptureLoop, BackendPolicyIsScopedPerCaptureThread) {
  auto clear_thread_policy = util::fail_guard([]() {
    (void) platf::sckit::backend_policy().take_hdr_capture_failure();
    (void) platf::sckit::backend_policy().take_stream_start_failure();
  });
  (void) platf::sckit::backend_policy().take_hdr_capture_failure();
  (void) platf::sckit::backend_policy().take_stream_start_failure();

  fake_pipeline_t pipeline;
  fake_frame_source_t hdr_failing;
  hdr_failing.start_result = false;
  hdr_failing.hdr_failed = true;
  EXPECT_EQ(pipeline.run(hdr_failing, platf::sckit::backend_policy()), platf::capture_e::reinit);
  ASSERT_TRUE(platf::sckit::backend_policy().hdr_capture_failed());

  // Another capture group / encoder probe thread neither sees nor clears this thread's retry state.
  std::thread other_group([]() {
    EXPECT_FALSE(platf::sckit::backend_policy().hdr_capture_failed());
    EXPECT_FALSE(platf::sckit::backend_policy().take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 1));
    EXPECT_FALSE(platf::sckit::backend_policy().take_stream_start_failure());
    platf::sckit::backend_policy().note_stream_start_failure();
  });
  other_group.join();

  EXPECT_TRUE(platf::sckit::backend_policy().hdr_capture_failed());
  EXPECT_FALSE(platf::sckit::backend_policy().stream_start_failed());
  EXPECT_TRUE(platf::sckit::backend_policy().take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 1));
  EXPECT_FALSE(platf::sckit::backend_policy().take_hdr_capture_failure_for(platf::mem_type_e::videotoolbox, 1));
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

TEST(SCCaptureLoop, PrivacyIndicatorWindowIsRecognized) {
  EXPECT_TRUE(SCIsPrivacyIndicatorWindow(@"StatusIndicator", nil));
  EXPECT_TRUE(SCIsPrivacyIndicatorWindow(@"StatusIndicator", @""));
  // An app's own window that happens to use the title is still captured.
  EXPECT_FALSE(SCIsPrivacyIndicatorWindow(@"StatusIndicator", @"com.example.app"));
  EXPECT_FALSE(SCIsPrivacyIndicatorWindow(@"Menubar", nil));
  EXPECT_FALSE(SCIsPrivacyIndicatorWindow(nil, nil));
}

TEST(SCCaptureLoop, InitialFilterExcludesOnlyTheSystemPrivacyIndicator) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      FakeWindow *indicator = make_window(@"StatusIndicator", nil);
      NSArray *windows = @[indicator, make_window(@"StatusIndicator", @"com.example.app"), make_window(@"Menubar", nil)];
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, windows));
      TestSCCapture *capture = capture_owner.get();

      ASSERT_NE([capture captureVideoWithCursor:NO], nullptr);
      EXPECT_FALSE(capture.streamConfiguration.showsCursor);
      ASSERT_EQ(capture.filters.count, 1U);
      FakeContentFilter *filter = capture.filters[0];
      EXPECT_EQ([filter.display displayID], test_display_id);
      EXPECT_TRUE([filter.excludedWindows isEqualToArray:@[indicator]]);
      ASSERT_EQ(capture.startedStreams.count, 1U);
      EXPECT_EQ([capture.startedStreams[0] initialFilter], filter);
    }
  }
}

TEST(SCCaptureLoop, DelayedCheckExcludesPrivacyIndicatorThatAppearsAfterStart) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, @[make_window(@"Menubar", nil)]));
      TestSCCapture *capture = capture_owner.get();
      ASSERT_NE([capture captureVideoWithCursor:YES], nullptr);
      EXPECT_EQ([capture.filters[0] excludedWindows].count, 0U);
      ASSERT_EQ(capture.scheduled.count, 1U);

      // Starting the capture made macOS show the indicator
      FakeWindow *indicator = make_window(@"StatusIndicator", nil);
      capture.currentContent = make_content({1, test_display_id}, @[indicator]);
      [capture runScheduled:0];

      FakeStream *stream = capture.startedStreams[0];
      ASSERT_EQ(stream.updates.count, 1U);
      FakeContentFilter *update = stream.updates[0];
      EXPECT_EQ([update.display displayID], test_display_id);
      EXPECT_TRUE([update.excludedWindows isEqualToArray:@[indicator]]);
    }
  }
}

TEST(SCCaptureLoop, DelayedCheckSkipsStoppedOrReplacedStream) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      FakeShareableContent *with_indicator = make_content({test_display_id}, @[make_window(@"StatusIndicator", nil)]);

      // Stopped before the check runs
      capture_owner_t stopped_owner = make_capture(with_indicator);
      TestSCCapture *stopped = stopped_owner.get();
      ASSERT_NE([stopped captureVideoWithCursor:YES], nullptr);
      [stopped stopCapture];
      [stopped runScheduled:0];
      EXPECT_EQ([stopped.startedStreams[0] updates].count, 0U);

      // Replaced by a newer stream before the check runs: only the newer stream's check applies
      capture_owner_t replaced_owner = make_capture(with_indicator);
      TestSCCapture *replaced = replaced_owner.get();
      ASSERT_NE([replaced captureVideoWithCursor:YES], nullptr);
      ASSERT_NE([replaced captureVideoWithCursor:YES], nullptr);
      ASSERT_EQ(replaced.scheduled.count, 2U);
      [replaced runScheduled:0];
      EXPECT_EQ([replaced.startedStreams[0] updates].count, 0U);
      EXPECT_EQ([replaced.startedStreams[1] updates].count, 0U);
      [replaced runScheduled:1];
      EXPECT_EQ([replaced.startedStreams[1] updates].count, 1U);
    }
  }
}

TEST(SCCaptureLoop, DelayedCheckSkipsUpdateWhenStoppedDuringLookup) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, @[make_window(@"StatusIndicator", nil)]));
      TestSCCapture *capture = capture_owner.get();
      ASSERT_NE([capture captureVideoWithCursor:YES], nullptr);
      FakeStream *stream = capture.startedStreams[0];

      // The session ends while the content lookup is still pending
      capture.stopDuringLookup = YES;
      [capture runScheduled:0];
      EXPECT_EQ(stream.updates.count, 0U);
    }
  }
}

TEST(SCCaptureLoop, CaptureOwnerReleasesCaptureWithScheduledBlocks) {
  if (@available(macOS 14.0, *)) {
    const int deallocs_before = test_capture_deallocs;
    @autoreleasepool {
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, @[make_window(@"StatusIndicator", nil)]));
      TestSCCapture *capture = capture_owner.get();
      ASSERT_NE([capture captureVideoWithCursor:YES], nullptr);
      ASSERT_EQ(capture.scheduled.count, 1U);
      [capture runScheduled:0];
    }
    EXPECT_EQ(test_capture_deallocs, deallocs_before + 1);
  }
}

TEST(SCCaptureLoop, DelayedCheckSkipsUpdateWithoutDisplayOrIndicator) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, @[]));
      TestSCCapture *capture = capture_owner.get();
      ASSERT_NE([capture captureVideoWithCursor:YES], nullptr);
      FakeStream *stream = capture.startedStreams[0];

      // Content lookup failed
      capture.currentContent = nil;
      [capture runScheduled:0];
      EXPECT_EQ(stream.updates.count, 0U);

      // The captured display is gone
      capture.currentContent = make_content({1}, @[make_window(@"StatusIndicator", nil)]);
      [capture runScheduled:0];
      EXPECT_EQ(stream.updates.count, 0U);

      // No indicator yet
      capture.currentContent = make_content({test_display_id}, @[make_window(@"StatusIndicator", @"com.example.app")]);
      [capture runScheduled:0];
      EXPECT_EQ(stream.updates.count, 0U);
    }
  }
}

TEST(SCCaptureLoop, DelayedCheckHandlesFilterUpdateError) {
  if (@available(macOS 14.0, *)) {
    @autoreleasepool {
      capture_owner_t capture_owner = make_capture(make_content({test_display_id}, @[make_window(@"StatusIndicator", nil)]));
      TestSCCapture *capture = capture_owner.get();
      ASSERT_NE([capture captureVideoWithCursor:YES], nullptr);
      FakeStream *stream = capture.startedStreams[0];
      stream.updateError = [NSError errorWithDomain:@"test" code:1 userInfo:nil];

      [capture runScheduled:0];
      EXPECT_EQ(stream.updates.count, 1U);
      EXPECT_EQ(stream.completions, 1);
    }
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
