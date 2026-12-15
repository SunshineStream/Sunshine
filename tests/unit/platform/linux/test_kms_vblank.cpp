/**
 * @file tests/unit/platform/linux/test_kms_vblank.cpp
 * @brief Tests for pacing KMS capture on the vertical blanks of the captured CRTC.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <chrono>
  #include <cstddef>
  #include <cstdint>
  #include <cstring>
  #include <vector>

  // local includes
  #include "src/platform/linux/kms_vblank.h"
  #ifdef SUNSHINE_BUILD_DRM
    #include "src/platform/linux/kms_vblank_wait.h"
  #endif

using namespace std::literals;

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;  ///< An arbitrary starting time.
  constexpr auto fps_120 = 8'333'333ns;  ///< Frame interval of a 120 fps stream.
  constexpr auto fps_119_88 = 8'341'666ns;  ///< Frame interval of a 119.88 fps stream.
  constexpr auto hz_119_88 = 8'341'675ns;  ///< Refresh interval of a 1920x1080 119.88 Hz mode.
  constexpr auto hz_240 = 4'166'666ns;  ///< Refresh interval of a 240 Hz mode.
  constexpr auto hz_120 = 8'333'333ns;  ///< Refresh interval of a 120 Hz mode.
  constexpr auto hz_60 = 16'666'666ns;  ///< Refresh interval of a 60 Hz mode.

  /**
   * @brief Whether a pacer decision captures a frame.
   *
   * @param action The decision.
   * @return True for a new frame or a repeat.
   */
  bool captured(platf::kms::vblank_capture_e action) {
    return action != platf::kms::vblank_capture_e::none;
  }

  /**
   * @brief Run a pacer over a series of vblanks.
   *
   * @param pacer The pacer to drive.
   * @param refresh Interval between vblanks.
   * @param vblanks Number of vblanks to run.
   * @param new_frame_every A new framebuffer is committed every this many vblanks, or never when 0.
   * @return Indices of the vblanks at which a capture was requested.
   */
  std::vector<int> run(platf::kms::vblank_pacer_t &pacer, std::chrono::nanoseconds refresh, int vblanks, int new_frame_every) {
    std::vector<int> captures;
    std::uint32_t fb_id = 1;
    for (int i = 0; i < vblanks; ++i) {
      if (new_frame_every > 0 && i % new_frame_every == 0) {
        fb_id = fb_id % 3 + 1;
      }
      if (captured(pacer.on_vblank({fb_id, 0}, start + refresh * i))) {
        captures.push_back(i);
      }
    }
    return captures;
  }
}  // namespace

TEST(KmsVblankTest, UsableWhenDisplayIsAtLeastAsFastAsStream) {
  using platf::kms::vblank_pacer_t;
  EXPECT_TRUE(vblank_pacer_t::usable(fps_119_88, hz_119_88));
  EXPECT_TRUE(vblank_pacer_t::usable(fps_120, hz_119_88));
  EXPECT_TRUE(vblank_pacer_t::usable(fps_120, hz_240));
  EXPECT_FALSE(vblank_pacer_t::usable(fps_120, fps_120 * 2));
  EXPECT_FALSE(vblank_pacer_t::usable(fps_120, 0ns));
}

TEST(KmsVblankTest, RefreshIntervalFromMode) {
  EXPECT_EQ(platf::kms::mode_refresh_interval(296'703, 2200, 1125), hz_119_88);
  EXPECT_EQ(platf::kms::mode_refresh_interval(0, 2200, 1125), 0ns);
  EXPECT_EQ(platf::kms::mode_refresh_interval(296'703, 0, 1125), 0ns);
}

TEST(KmsVblankTest, VblankTimeUsesSteadyClockEpoch) {
  const auto time = platf::kms::vblank_time(12, 345'678);
  EXPECT_EQ(time.time_since_epoch(), 12s + 345'678us);
}

TEST(KmsVblankTest, SequenceTimeKeepsNanoseconds) {
  const auto time = platf::kms::sequence_time(31'374'953'854'128);
  EXPECT_EQ(time.time_since_epoch(), 31'374'953'854'128ns);
  EXPECT_EQ(platf::kms::sequence_time(12'345'678'000), platf::kms::vblank_time(12, 345'678));
}

TEST(KmsVblankEventsTest, TriesSequenceThenVblankUntilDecided) {
  using enum platf::kms::vblank_event_e;
  platf::kms::vblank_event_select_t select;
  EXPECT_EQ(select.chosen(), undecided);
  EXPECT_TRUE(select.try_sequence());
  EXPECT_TRUE(select.try_vblank());
}

TEST(KmsVblankEventsTest, KeepsSequenceEventsOnceQueued) {
  using enum platf::kms::vblank_event_e;
  platf::kms::vblank_event_select_t select;
  EXPECT_TRUE(select.queued(sequence));
  EXPECT_TRUE(select.try_sequence());
  EXPECT_FALSE(select.try_vblank());
  EXPECT_FALSE(select.queued(sequence));
  EXPECT_EQ(select.chosen(), sequence);
}

TEST(KmsVblankEventsTest, KeepsVblankEventsWhenSequenceFailedFirst) {
  using enum platf::kms::vblank_event_e;
  platf::kms::vblank_event_select_t select;
  EXPECT_TRUE(select.queued(vblank));
  EXPECT_FALSE(select.try_sequence());
  EXPECT_TRUE(select.try_vblank());
  EXPECT_FALSE(select.queued(vblank));
  EXPECT_EQ(select.chosen(), vblank);
}

TEST(KmsVblankSequenceTest, CountsMissedVblanks) {
  platf::kms::vblank_sequence_t sequence;
  EXPECT_EQ(sequence.next(100), 0u);
  EXPECT_EQ(sequence.next(101), 0u);
  EXPECT_EQ(sequence.next(104), 2u);
  EXPECT_EQ(sequence.next(105), 0u);
}

TEST(KmsVblankSequenceTest, IgnoresGapAfterResetOrWrap) {
  platf::kms::vblank_sequence_t sequence;
  EXPECT_EQ(sequence.next(0xffff'fffe), 0u);
  EXPECT_EQ(sequence.next(3), 0u);
  sequence.reset();
  EXPECT_EQ(sequence.next(50), 0u);
  EXPECT_EQ(sequence.next(51), 0u);
}

TEST(KmsVblankTest, CaptureDelayIsSigned) {
  EXPECT_DOUBLE_EQ(platf::kms::capture_delay_ms(start, start + 40us), 0.04);
  EXPECT_DOUBLE_EQ(platf::kms::capture_delay_ms(start + 285us, start), -0.285);
  EXPECT_DOUBLE_EQ(platf::kms::capture_delay_ms(start, start), 0.0);
}

TEST(KmsVblankTest, CapturesEveryNewFrameAtMatchingRates) {
  platf::kms::vblank_pacer_t pacer {fps_119_88, hz_119_88};
  const auto captures = run(pacer, hz_119_88, 1000, 1);
  EXPECT_EQ(captures.size(), 1000);
}

TEST(KmsVblankTest, StaysAtStreamRateOnSlightlyFasterDisplay) {
  constexpr int vblanks = 3000;
  platf::kms::vblank_pacer_t pacer {fps_119_88, fps_120};
  const auto captures = run(pacer, fps_120, vblanks, 1);
  const auto captured = static_cast<std::int64_t>(captures.size());
  const auto allowed = (fps_120 * vblanks) / fps_119_88 + 1;
  EXPECT_LE(captured, allowed);
  EXPECT_GE(captured, allowed - 2);
}

TEST(KmsVblankTest, CapturesEveryOtherVblankOnDoubleRateDisplay) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  const auto captures = run(pacer, hz_240, 100, 1);
  ASSERT_EQ(captures.size(), 50);
  for (std::size_t i = 1; i < captures.size(); ++i) {
    EXPECT_EQ(captures[i] - captures[i - 1], 2);
  }
}

TEST(KmsVblankTest, KeepsStreamCadenceWithSlowerContent) {
  platf::kms::vblank_pacer_t pacer {fps_119_88, hz_119_88};
  const auto captures = run(pacer, hz_119_88, 100, 2);
  EXPECT_EQ(captures.size(), 100);
}

TEST(KmsVblankTest, RepeatsStaticScreenAtStreamCadence) {
  platf::kms::vblank_pacer_t pacer {fps_119_88, hz_119_88};
  const auto captures = run(pacer, hz_119_88, 100, 0);
  EXPECT_EQ(captures.size(), 100);
}

TEST(KmsVblankTest, RepeatsStaticScreenAtLastVblankOfSlot) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  const auto captures = run(pacer, hz_240, 101, 0);
  ASSERT_EQ(captures.size(), 50);
  for (std::size_t i = 1; i < captures.size(); ++i) {
    EXPECT_EQ(captures[i], static_cast<int>(i) * 2 + 1);
  }
}

TEST(KmsVblankTest, CapturesNewFrameAtFirstVblankOfSlot) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  EXPECT_TRUE(captured(pacer.on_vblank({1, 0}, start)));
  EXPECT_FALSE(captured(pacer.on_vblank({1, 0}, start + hz_240)));
  EXPECT_FALSE(captured(pacer.on_vblank({1, 0}, start + hz_240 * 2)));
  EXPECT_TRUE(captured(pacer.on_vblank({1, 0}, start + hz_240 * 3)));
  EXPECT_TRUE(captured(pacer.on_vblank({2, 0}, start + hz_240 * 4)));
  EXPECT_FALSE(captured(pacer.on_vblank({2, 0}, start + hz_240 * 5)));
}

TEST(KmsVblankTest, NewFrameInClosedSlotIsCapturedAtNextSlot) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  EXPECT_TRUE(captured(pacer.on_vblank({1, 0}, start)));
  EXPECT_FALSE(captured(pacer.on_vblank({2, 0}, start + hz_240)));
  EXPECT_TRUE(captured(pacer.on_vblank({2, 0}, start + hz_240 * 2)));
}

TEST(KmsVblankTest, CursorChangeCountsAsNewFrame) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  EXPECT_TRUE(captured(pacer.on_vblank({1, 5}, start)));
  EXPECT_FALSE(captured(pacer.on_vblank({1, 5}, start + hz_240)));
  EXPECT_TRUE(captured(pacer.on_vblank({1, 6}, start + hz_240 * 2)));
}

TEST(KmsVblankTest, CursorMoveCountsAsNewFrame) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  EXPECT_TRUE(captured(pacer.on_vblank({1, 5, 100, 200}, start)));
  EXPECT_FALSE(captured(pacer.on_vblank({1, 5, 100, 200}, start + hz_240)));
  EXPECT_EQ(pacer.on_vblank({1, 5, 101, 200}, start + hz_240 * 2), platf::kms::vblank_capture_e::new_frame);
}

TEST(KmsVblankTest, ReadsCursorStateFromProperties) {
  const platf::kms::cursor_prop_ids_t ids {18, 14, 15};
  const std::array<std::uint32_t, 4> props {7, 14, 15, 18};
  const std::array<std::uint64_t, 4> values {1, 640, 360, 42};
  platf::kms::plane_state_t state {449, 0, 0, 0};
  platf::kms::read_cursor_state(ids, props, values, state);
  EXPECT_EQ(state, (platf::kms::plane_state_t {449, 42, 640, 360}));
}

TEST(KmsVblankTest, ResumesWithoutBurstAfterLongGap) {
  platf::kms::vblank_pacer_t pacer {fps_120, hz_240};
  EXPECT_TRUE(captured(pacer.on_vblank({1, 0}, start)));
  const auto resumed = start + 1s;
  EXPECT_TRUE(captured(pacer.on_vblank({2, 0}, resumed)));
  EXPECT_FALSE(captured(pacer.on_vblank({3, 0}, resumed + hz_240)));
  EXPECT_TRUE(captured(pacer.on_vblank({3, 0}, resumed + hz_240 * 2)));
}

TEST(KmsVblankTest, TellsNewFramesFromRepeats) {
  using enum platf::kms::vblank_capture_e;
  platf::kms::vblank_pacer_t pacer {fps_119_88, hz_119_88};
  EXPECT_EQ(pacer.on_vblank({1, 0}, start), new_frame);
  EXPECT_EQ(pacer.on_vblank({1, 0}, start + hz_119_88), repeat);
  EXPECT_EQ(pacer.on_vblank({2, 0}, start + hz_119_88 * 2), new_frame);
  EXPECT_EQ(pacer.on_vblank({2, 0}, start + hz_119_88 * 3), repeat);
}

TEST(KmsVblankModeTest, StartsWithoutMode) {
  platf::kms::vblank_mode_t mode {fps_120};
  EXPECT_EQ(mode.pacer(), nullptr);
  EXPECT_EQ(mode.refresh_interval(), 0ns);
  EXPECT_TRUE(mode.update(0ns));
  EXPECT_EQ(mode.pacer(), nullptr);
  EXPECT_FALSE(mode.update(0ns));
}

TEST(KmsVblankModeTest, UsesTimerAfterDropTo60HzAtSameResolution) {
  platf::kms::vblank_mode_t mode {fps_120};
  ASSERT_TRUE(mode.update(hz_120));
  ASSERT_NE(mode.pacer(), nullptr);
  EXPECT_EQ(run(*mode.pacer(), hz_120, 120, 1).size(), 120);

  EXPECT_TRUE(mode.update(hz_60));
  EXPECT_EQ(mode.pacer(), nullptr);
  EXPECT_EQ(mode.refresh_interval(), hz_60);
}

TEST(KmsVblankModeTest, ReturnsToVblanksAfterRefreshRateRecovers) {
  platf::kms::vblank_mode_t mode {fps_120};
  mode.update(hz_120);
  mode.update(hz_60);
  ASSERT_TRUE(mode.update(hz_120));
  ASSERT_NE(mode.pacer(), nullptr);
  EXPECT_EQ(run(*mode.pacer(), hz_120, 120, 1).size(), 120);
}

TEST(KmsVblankModeTest, KeepsPacerWhileModeIsUnchanged) {
  platf::kms::vblank_mode_t mode {fps_120};
  mode.update(hz_240);
  const auto *pacer = mode.pacer();
  EXPECT_FALSE(mode.update(hz_240));
  EXPECT_EQ(mode.pacer(), pacer);
}

TEST(KmsVblankModeTest, TimeoutFollowsRefreshRate) {
  platf::kms::vblank_mode_t mode {fps_120};
  mode.update(hz_60);
  EXPECT_EQ(mode.timeout(), 2 * hz_60);
  mode.update(hz_240);
  EXPECT_EQ(mode.timeout(), 10ms);
}

TEST(KmsVblankFallbackTest, SingleFailureKeepsVblank) {
  platf::kms::vblank_fallback_t fallback {1s, 60s};
  EXPECT_EQ(fallback.fail(start), 0);
  EXPECT_TRUE(fallback.use_vblank(start));
  fallback.succeed();
  EXPECT_EQ(fallback.fail(start + 1s), 0);
  EXPECT_TRUE(fallback.use_vblank(start + 1s));
}

TEST(KmsVblankFallbackTest, ConsecutiveFailuresUseTimerUntilRetry) {
  platf::kms::vblank_fallback_t fallback {1s, 60s};
  EXPECT_TRUE(fallback.use_vblank(start));
  EXPECT_EQ(fallback.fail(start), 0);
  EXPECT_EQ(fallback.fail(start + 10ms), 1);
  EXPECT_FALSE(fallback.use_vblank(start + 1009ms));
  EXPECT_TRUE(fallback.use_vblank(start + 1010ms));
}

TEST(KmsVblankFallbackTest, RateLimitsWarnings) {
  platf::kms::vblank_fallback_t fallback {1s, 60s, 1};
  EXPECT_EQ(fallback.fail(start), 1);
  EXPECT_EQ(fallback.fail(start + 2s), 0);
  EXPECT_EQ(fallback.fail(start + 4s), 0);
  EXPECT_EQ(fallback.fail(start + 60s), 3);
  EXPECT_EQ(fallback.fail(start + 61s), 0);
}

TEST(KmsVblankRequestTest, QueuesOneEventPerWait) {
  platf::kms::vblank_request_t request;
  request.begin(start);
  ASSERT_TRUE(request.needs_request());
  request.queued();
  EXPECT_FALSE(request.needs_request());
  EXPECT_TRUE(request.accept(start + 5ms));
  request.begin(start + 6ms);
  EXPECT_TRUE(request.needs_request());
}

TEST(KmsVblankRequestTest, DropsLateEventFromTimedOutWait) {
  platf::kms::vblank_request_t request;
  request.begin(start);
  request.queued();

  request.begin(start + 20ms);
  ASSERT_FALSE(request.needs_request());
  EXPECT_FALSE(request.accept(start + 8ms));
  ASSERT_TRUE(request.needs_request());
  request.queued();
  EXPECT_TRUE(request.accept(start + 25ms));
}

TEST(KmsVblankRequestTest, AcceptsReusedEventNewerThanWait) {
  platf::kms::vblank_request_t request;
  request.begin(start);
  request.queued();

  request.begin(start + 20ms);
  EXPECT_TRUE(request.accept(start + 21ms));
}

TEST(KmsVblankRequestTest, RepeatedTimeoutsKeepOneEventQueued) {
  platf::kms::vblank_request_t request;
  request.begin(start);
  request.queued();
  for (int wait = 1; wait <= 100; ++wait) {
    request.begin(start + 20ms * wait);
    ASSERT_FALSE(request.needs_request()) << "wait " << wait;
  }

  EXPECT_TRUE(request.accept(start + 2s + 1ms));
  request.begin(start + 2s + 2ms);
  EXPECT_TRUE(request.needs_request());
}

TEST(KmsVblankRequestTest, DropsOnlyOneStaleEvent) {
  platf::kms::vblank_request_t request;
  request.begin(start);
  request.queued();

  request.begin(start + 20ms);
  EXPECT_FALSE(request.accept(start + 8ms));
  request.queued();
  EXPECT_TRUE(request.accept(start + 16ms));
}

TEST(KmsVblankStatsTest, DueOncePerInterval) {
  platf::kms::vblank_stats_t stats;
  EXPECT_FALSE(stats.due(start, 20s));
  stats.new_frames = 5;
  EXPECT_FALSE(stats.due(start + 19s, 20s));
  EXPECT_TRUE(stats.due(start + 20s, 20s));
  stats.reset(start + 20s);
  EXPECT_EQ(stats.new_frames, 0);
  EXPECT_FALSE(stats.due(start + 39s, 20s));
}

  #ifdef SUNSHINE_BUILD_DRM
namespace {
  /**
   * @brief Append a DRM event to a buffer as the kernel writes it.
   *
   * @tparam Event Type of the DRM event.
   * @param buffer The buffer to append to.
   * @param event The event, with its header filled in.
   */
  template<typename Event>
  void append_event(std::vector<std::byte> &buffer, const Event &event) {
    const auto offset = buffer.size();
    buffer.resize(offset + sizeof(event));
    std::memcpy(buffer.data() + offset, &event, sizeof(event));
  }

  /**
   * @brief Build a CRTC sequence event.
   *
   * @param sequence Vblank counter.
   * @param ns Timestamp in nanoseconds.
   * @return The event.
   */
  drm_event_crtc_sequence sequence_event(std::uint64_t sequence, std::int64_t ns) {
    drm_event_crtc_sequence event {};
    event.base = {DRM_EVENT_CRTC_SEQUENCE, sizeof(event)};
    event.sequence = sequence;
    event.time_ns = ns;
    return event;
  }
}  // namespace

TEST(KmsVblankParseTest, ReadsSequenceEvent) {
  std::vector<std::byte> buffer;
  append_event(buffer, sequence_event(42, 1'000'000'123));
  const auto vblank = platf::kms::parse_vblank_events(buffer);
  ASSERT_TRUE(vblank);
  EXPECT_EQ(vblank->sequence, 42);
  EXPECT_EQ(vblank->time.time_since_epoch(), 1'000'000'123ns);
}

TEST(KmsVblankParseTest, ReadsVblankEvent) {
  drm_event_vblank event {};
  event.base = {DRM_EVENT_VBLANK, sizeof(event)};
  event.sequence = 7;
  event.tv_sec = 12;
  event.tv_usec = 345'678;
  std::vector<std::byte> buffer;
  append_event(buffer, event);
  const auto vblank = platf::kms::parse_vblank_events(buffer);
  ASSERT_TRUE(vblank);
  EXPECT_EQ(vblank->sequence, 7);
  EXPECT_EQ(vblank->time.time_since_epoch(), 12s + 345'678us);
}

TEST(KmsVblankParseTest, KeepsLatestVblankAndSkipsOtherEvents) {
  drm_event_vblank flip {};
  flip.base = {DRM_EVENT_FLIP_COMPLETE, sizeof(flip)};
  flip.sequence = 99;
  std::vector<std::byte> buffer;
  append_event(buffer, sequence_event(1, 1'000));
  append_event(buffer, sequence_event(2, 2'000));
  append_event(buffer, flip);
  const auto vblank = platf::kms::parse_vblank_events(buffer);
  ASSERT_TRUE(vblank);
  EXPECT_EQ(vblank->sequence, 2);
}

TEST(KmsVblankParseTest, IgnoresTruncatedEvents) {
  std::vector<std::byte> buffer;
  append_event(buffer, sequence_event(1, 1'000));
  buffer.resize(buffer.size() - 1);
  EXPECT_FALSE(platf::kms::parse_vblank_events(buffer));
  EXPECT_FALSE(platf::kms::parse_vblank_events({}));
}
  #endif

#endif
