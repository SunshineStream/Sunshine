/**
 * @file tests/unit/test_video_capture_groups.cpp
 * @brief Regressions for capture groups with mixed encoder backends.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include <src/video.h>
#include <src/video_capture_groups.h>

namespace {
  /**
   * @brief Capture context whose backend identity and pending frames must stay isolated.
   */
  struct capture_context_t {
    video::config_t config {};  ///< Stream settings used when reopening the display.
    int backend = 0;  ///< Identity assigned by the capture backend.
    std::vector<int> pending_frames {};  ///< Frames waiting only for this group's clients.
  };

  /**
   * @brief Display that can open a capture session but supports only one hardware codec.
   */
  struct capture_adapter_t {
    std::string_view codec;  ///< Codec accepted by this adapter.

    /**
     * @brief Check the codec requested by an active stream.
     *
     * @param name Encoder-specific codec name.
     * @param config Client stream settings, limited to SDR on this adapter.
     * @return Whether the adapter can encode this stream.
     */
    bool is_codec_supported(std::string_view name, const video::config_t &config) const {
      return name == codec && !config.dynamicRange;
    }
  };

  /**
   * @brief Exercise software-first and hardware-first session arrival orders.
   */
  class CaptureGroupOrderTest: public BaseTest, public testing::WithParamInterface<bool> {};
}  // namespace

/**
 * @brief Sessions on different backends never inherit the first session's capture context.
 */
TEST_P(CaptureGroupOrderTest, SeparatesBackendsAndRetainsOtherClientsAfterOneLeaves) {
  int starts = 0;
  int stops = 0;
  video::capture_group_pool_t<capture_context_t> groups {
    [&starts](auto &) {
      ++starts;
      return 0;
    },
    [&stops](auto &) {
      ++stops;
    },
  };
  video::encoder_t hardware {};
  video::encoder_t software {};
  const auto *first_encoder = GetParam() ? &software : &hardware;
  const auto *second_encoder = GetParam() ? &hardware : &software;
  auto first = groups.ref(first_encoder);
  auto second = groups.ref(second_encoder);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_NE(first.get(), second.get());
  first->backend = 1;
  second->backend = 2;
  first->pending_frames.push_back(10);
  second->pending_frames.push_back(20);

  auto same_backend = groups.ref(first_encoder);
  EXPECT_EQ(same_backend.get(), first.get());
  EXPECT_EQ(starts, 2);
  first = {};
  EXPECT_EQ(stops, 0);
  EXPECT_EQ(same_backend->pending_frames, std::vector<int> {10});
  same_backend = {};
  EXPECT_EQ(stops, 1);
  EXPECT_EQ(second->backend, 2);
  EXPECT_EQ(second->pending_frames, std::vector<int> {20});
  second = {};
  EXPECT_EQ(stops, 2);
  auto restarted = groups.ref(first_encoder);
  EXPECT_EQ(starts, 3);
  EXPECT_TRUE(restarted->pending_frames.empty());
  EXPECT_EQ(restarted->backend, 0);
  EXPECT_FALSE(groups.ref(nullptr));
}

INSTANTIATE_TEST_SUITE_P(SessionArrivalOrder, CaptureGroupOrderTest, testing::Bool());

/**
 * @brief A monitor request reaches every active group after its raw event has been consumed.
 */
TEST(VideoCaptureMonitorTest, BroadcastsRequestsAndResetsBetweenStreamEpochs) {
  video::display_switch_state_t state;
  auto mailbox = std::make_shared<safe::mail_raw_t>();
  auto request = mailbox->event<int>("monitor");
  state.start_worker();
  state.start_worker();
  request->raise(2);
  const auto hardware = state.poll(request);
  const auto software = state.poll(request);
  ASSERT_TRUE(hardware.index);
  EXPECT_EQ(*hardware.index, 2);
  EXPECT_EQ(software.index, hardware.index);
  EXPECT_EQ(software.generation, hardware.generation);
  EXPECT_FALSE(request->peek());
  request->raise(0);
  EXPECT_GT(state.poll(request).generation, software.generation);
  state.start_worker();
  EXPECT_EQ(state.poll(request).index, 0);
  state.stop_worker();
  state.stop_worker();
  state.stop_worker();
  state.start_worker();
  EXPECT_FALSE(state.poll(request).index);
  state.stop_worker();
}

/**
 * @brief A capture reinit preserves the selected output when display ordering changes.
 */
TEST(VideoCaptureMonitorTest, EachWorkerAppliesARequestOnlyOnce) {
  video::display_switch_state_t state;
  auto mailbox = std::make_shared<safe::mail_raw_t>();
  auto request = mailbox->event<int>("monitor");
  state.start_worker();
  state.start_worker();
  std::uint64_t hardware_generation = 0;
  std::uint64_t software_generation = 0;
  int hardware_index = 0;
  int software_index = 0;
  state.poll(request).apply(hardware_index, 2, hardware_generation);
  EXPECT_EQ(hardware_index, 0);

  request->raise(1);
  state.poll(request).apply(hardware_index, 2, hardware_generation);
  ASSERT_EQ(hardware_index, 1);
  state.poll(request).apply(software_index, 0, software_generation);
  EXPECT_EQ(software_generation, 0);
  state.poll(request).apply(software_index, 2, software_generation);
  ASSERT_EQ(software_index, 1);
  EXPECT_EQ(software_generation, hardware_generation);

  // The selected output moved from position 1 to position 0 in the refreshed list.
  hardware_index = 0;
  state.poll(request).apply(hardware_index, 2, hardware_generation);
  EXPECT_EQ(hardware_index, 0);
  EXPECT_EQ(software_index, 1);

  request->raise(4);
  state.poll(request).apply(hardware_index, 2, hardware_generation);
  EXPECT_EQ(hardware_index, 1);
  EXPECT_GT(hardware_generation, software_generation);
  state.stop_worker();
  state.stop_worker();
}

/**
 * @brief A temporary AMD-only topology must not redirect an NVENC stream away from its returning output.
 */
TEST(VideoCaptureMonitorTest, KeepsLastWorkingDisplayUntilItsEncoderIsSupported) {
  video::encoder_t encoder {};
  encoder.hevc.name = "hevc_nvenc";
  safe::queue_t<capture_context_t> queue;
  const std::vector<capture_context_t> contexts {{.config = {.videoFormat = video::format_hevc}}};
  std::vector<std::string> names {"DISPLAY5", "DISPLAY1"};
  int index = 1;
  auto display = std::make_shared<capture_adapter_t>("hevc_nvenc");
  std::weak_ptr<capture_adapter_t> previous = display;
  int attempts = 0;
  video::reopen_capture_display(display, names, index, encoder, contexts, queue, [&previous, &attempts, &queue](auto &outputs, int &selected, const auto &) {
    EXPECT_TRUE(previous.expired());
    EXPECT_EQ(outputs, (std::vector<std::string> {"DISPLAY5", "DISPLAY1"}));
    EXPECT_EQ(selected, 1);
    EXPECT_EQ(outputs.at(selected), "DISPLAY1");
    selected = 0;
    if (++attempts == 1) {
      outputs = {"DISPLAY5"};
      auto fallback = std::make_shared<capture_adapter_t>("hevc_amf");
      previous = fallback;
      return fallback;
    }
    if (attempts > 2) {
      ADD_FAILURE() << "Compatible adapter was rejected";
      queue.stop();
    }
    outputs = {"DISPLAY1", "DISPLAY5"};
    return std::make_shared<capture_adapter_t>("hevc_nvenc");
  });
  ASSERT_TRUE(display);
  EXPECT_EQ(display->codec, "hevc_nvenc");
  EXPECT_EQ(attempts, 2);
  EXPECT_EQ(index, 0);
  EXPECT_EQ(names.at(index), "DISPLAY1");
}

/**
 * @brief A compatible replacement can take over immediately, subject to the actual stream settings.
 */
TEST(VideoCaptureMonitorTest, ChecksStreamRequirementsBeforeAcceptingAReplacement) {
  video::encoder_t encoder {};
  encoder.h264.name = "h264_qsv";
  std::vector<std::string> names {"first"};
  int index = 0;
  std::shared_ptr<capture_adapter_t> display;
  const auto try_once = [&display, &names, &index, &encoder](const video::config_t &config) {
    safe::queue_t<capture_context_t> queue;
    video::reopen_capture_display(display, names, index, encoder, {{.config = config}}, queue, [&queue](auto &outputs, int &, const auto &) {
      queue.stop();
      outputs = {"second"};
      return std::make_shared<capture_adapter_t>("h264_qsv");
    });
  };
  try_once({.dynamicRange = 1});
  EXPECT_FALSE(display);
  EXPECT_EQ(names.front(), "first");
  try_once({});
  EXPECT_TRUE(display);
  EXPECT_EQ(names.front(), "second");
}

/**
 * @brief A failed platform open does not commit a provisional monitor selection.
 */
TEST(VideoCaptureMonitorTest, PreservesSelectionWhenDisplayOpenFails) {
  std::vector<std::string> names {"original"};
  int index = 0;
  auto display = std::make_shared<capture_adapter_t>("hevc_nvenc");
  safe::queue_t<capture_context_t> queue;
  video::reopen_capture_display(display, names, index, {}, {{}}, queue, [&queue](auto &outputs, int &selected, const auto &) {
    queue.stop();
    outputs.clear();
    selected = -1;
    return std::shared_ptr<capture_adapter_t> {};
  });
  EXPECT_FALSE(display);
  EXPECT_FALSE(queue.running());
  EXPECT_EQ(index, 0);
  EXPECT_EQ(names, std::vector<std::string> {"original"});
}

/**
 * @brief A worker stopped before re-enumeration must release the display without opening another one.
 */
TEST(VideoCaptureMonitorTest, ReleasesDisplayWithoutReopeningAfterShutdown) {
  auto display = std::make_shared<capture_adapter_t>("hevc_nvenc");
  std::vector<std::string> names {"original"};
  int index = 0;
  safe::queue_t<capture_context_t> queue;
  const auto unexpected_open = [&queue](auto &, int &, const auto &) {
    ADD_FAILURE() << "Attempted to reopen a display during shutdown";
    queue.stop();
    return std::shared_ptr<capture_adapter_t> {};
  };
  video::reopen_capture_display(display, names, index, {}, {}, queue, unexpected_open);
  EXPECT_FALSE(display);

  display = std::make_shared<capture_adapter_t>("hevc_nvenc");
  queue.stop();
  video::reopen_capture_display(display, names, index, {}, {{}}, queue, unexpected_open);
  EXPECT_FALSE(display);
}

/**
 * @brief Failed capture startup destroys its context and permits a fresh retry.
 */
TEST(VideoCaptureGroupTest, CleansUpFailedStartupBeforeRetry) {
  /**
   * @brief Track resources owned by a capture worker during startup and shutdown.
   */
  struct context_t {
    std::shared_ptr<int> lifetime;  ///< Resource whose lifetime follows the capture context.
  };

  auto resource = std::make_shared<int>(1);
  int starts = 0;
  int stops = 0;
  video::capture_group_pool_t<context_t> groups {
    [&resource, &starts](auto &context) {
      context.lifetime = resource;
      return ++starts == 1 ? -1 : 0;
    },
    [&stops](auto &) {
      ++stops;
    },
  };
  video::encoder_t encoder {};
  EXPECT_FALSE(groups.ref(&encoder));
  EXPECT_EQ(resource.use_count(), 1);
  EXPECT_EQ(stops, 0);
  auto retry = groups.ref(&encoder);
  ASSERT_TRUE(retry);
  EXPECT_EQ(resource.use_count(), 2);
  retry = {};
  EXPECT_EQ(stops, 1);
  EXPECT_EQ(resource.use_count(), 1);
}
