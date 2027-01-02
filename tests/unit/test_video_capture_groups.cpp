/**
 * @file tests/unit/test_video_capture_groups.cpp
 * @brief Regressions for capture groups with mixed encoder backends.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// local includes
#include <src/video.h>
#include <src/video_capture_groups.h>

namespace {
  /**
   * @brief Capture context whose backend identity and pending frames must stay isolated.
   */
  struct capture_context_t {
    int backend = 0;  ///< Identity assigned by the capture backend.
    std::vector<int> pending_frames;  ///< Frames waiting only for this group's clients.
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
  const std::array<std::string, 2> names {"Left", "Right"};
  state.poll(request).apply(hardware_index, names, hardware_generation);
  EXPECT_EQ(hardware_index, 0);

  request->raise(1);
  state.poll(request).apply(hardware_index, names, hardware_generation);
  ASSERT_EQ(hardware_index, 1);
  state.poll(request).apply(software_index, {}, software_generation);
  EXPECT_EQ(software_generation, 0);
  state.poll(request).apply(software_index, names, software_generation);
  ASSERT_EQ(software_index, 1);
  EXPECT_EQ(software_generation, hardware_generation);

  // The selected output moved from position 1 to position 0 in the refreshed list.
  hardware_index = 0;
  state.poll(request).apply(hardware_index, names, hardware_generation);
  EXPECT_EQ(hardware_index, 0);
  EXPECT_EQ(software_index, 1);

  request->raise(4);
  state.poll(request).apply(hardware_index, names, hardware_generation);
  EXPECT_EQ(hardware_index, 1);
  EXPECT_GT(hardware_generation, software_generation);
  state.stop_worker();
  state.stop_worker();
}

/**
 * @brief Clients see only unambiguous selectors shared by every ready worker.
 */
TEST(VideoCaptureMonitorTest, ListsCommonOutputsOnlyWhileCapturing) {
  video::display_switch_state_t state;
  video::encoder_t hardware {};
  video::encoder_t software {};
  EXPECT_FALSE(state.select("Right"));
  state.start_worker();
  state.start_worker();
  state.publish(hardware, {"Left", "Right", "Extra", "", "Duplicate"}, 0);
  EXPECT_TRUE(state.displays().empty());
  EXPECT_FALSE(state.select("Left"));
  state.publish(software, {"Right", "Left", "Duplicate", "Duplicate", ""}, 1);
  const auto displays = state.displays();
  ASSERT_EQ(displays.size(), 2);
  EXPECT_TRUE(std::ranges::any_of(displays, [](const auto &display) {
    return display.name == "Left" && display.active;
  }));
  EXPECT_TRUE(std::ranges::any_of(displays, [](const auto &display) {
    return display.name == "Right" && !display.active;
  }));
  EXPECT_FALSE(state.select(""));
  EXPECT_FALSE(state.select("Duplicate"));
  EXPECT_FALSE(state.select("Extra"));
  EXPECT_FALSE(state.select("right"));
  state.withdraw(software);
  EXPECT_FALSE(state.select("Right"));
  state.stop_worker();
  EXPECT_TRUE(state.select("Right"));
  state.withdraw(hardware);
  state.stop_worker();
  EXPECT_TRUE(state.displays().empty());
  EXPECT_FALSE(state.select("Right"));
}

/**
 * @brief Named requests survive reordering, skip unplugged targets and yield to keyboard requests.
 */
TEST(VideoCaptureMonitorTest, SelectsByNameAcrossWorkersAndHandlesHotplug) {
  video::display_switch_state_t state;
  video::encoder_t hardware {};
  auto mailbox = std::make_shared<safe::mail_raw_t>();
  const auto request = mailbox->event<int>("monitor");
  state.start_worker();
  state.publish(hardware, {"Left", "Right"}, 0);
  ASSERT_TRUE(state.select("Right"));
  const std::array<std::string, 2> original {"Left", "Right"};
  const std::array<std::string, 2> reordered {"Right", "Left"};
  const std::array<std::string, 2> replaced {"Left", "New"};
  int first = 0;
  int second = 1;
  int removed = 0;
  std::uint64_t first_generation = 0;
  std::uint64_t second_generation = 0;
  std::uint64_t removed_generation = 0;
  state.poll(request).apply(first, original, first_generation);
  state.poll(request).apply(second, reordered, second_generation);
  state.poll(request).apply(removed, replaced, removed_generation);
  EXPECT_EQ(first, 1);
  EXPECT_EQ(second, 0);
  EXPECT_EQ(removed, 0);
  EXPECT_EQ(first_generation, removed_generation);
  const std::array<std::string, 3> ambiguous {"Left", "Right", "Right"};
  std::uint64_t ambiguous_generation = 0;
  state.poll(request).apply(removed, ambiguous, ambiguous_generation);
  EXPECT_EQ(removed, 0);
  EXPECT_EQ(first_generation, ambiguous_generation);
  request->raise(0);
  state.poll(request).apply(first, original, first_generation);
  EXPECT_EQ(first, 0);
  ASSERT_TRUE(state.select("Right"));
  state.withdraw(hardware);
  state.stop_worker();
  state.start_worker();
  EXPECT_FALSE(state.poll(request).name);
  state.stop_worker();
}

/**
 * @brief NvFBC slots can be reused after an unplug or move with their original output.
 */
TEST(VideoCaptureMonitorTest, ResolvesStableSelectorsBeforeOpeningNumericSlots) {
  video::display_switch_state_t state;
  video::encoder_t encoder {};
  const auto event = std::make_shared<safe::mail_raw_t>()->event<int>("monitor");
  const platf::capture_outputs_t original {{"0", "1", "2"}, {"A", "B", "C"}};
  const platf::capture_outputs_t removed {{"0", "1"}, {"A", "C"}};
  video::capture_selection_t worker;
  worker.refresh(original, "0", {});
  state.start_worker();
  state.publish(encoder, worker.outputs.selectors, worker.index);
  EXPECT_FALSE(state.select("1"));
  ASSERT_TRUE(state.select("B"));
  worker.refresh(removed, "", state.poll(event));
  EXPECT_EQ(worker.index, 0);
  EXPECT_EQ(worker.identity, "A");

  ASSERT_TRUE(state.select("C"));
  worker.refresh(removed, "", state.poll(event));
  EXPECT_EQ(worker.outputs.names[worker.index], "1");
  EXPECT_EQ(worker.identity, "C");
  worker.refresh(original, "", state.poll(event));
  EXPECT_EQ(worker.index, 2);
  EXPECT_EQ(worker.identity, "C");
  state.stop_worker();
}

/**
 * @brief Retry the monitor selected by a hotkey even if the next probe lists it in a different slot.
 */
TEST(VideoCaptureMonitorTest, RetriesHotkeyAfterFailedOpen) {
  video::capture_selection_t worker;
  const auto probe = platf::capture_outputs_t::named({"Left", "Right"});
  worker.refresh(probe, "Left", {});
  const video::display_switch_state_t::request_t hotkey {1, 1, {}};
  EXPECT_FALSE(worker.try_open(probe, "", hotkey, [](const auto &name, const auto &selector) {
    EXPECT_EQ(name, "Right");
    EXPECT_EQ(selector, "Right");
    return false;
  }));
  const auto reordered = platf::capture_outputs_t::named({"Right", "Left"});
  ASSERT_TRUE(worker.try_open(reordered, "", hotkey, [](const auto &name, const auto &selector) {
    return name == "Right" && selector == "Right";
  }));
  EXPECT_EQ(worker.index, 0);
  EXPECT_EQ(worker.generation, 1U);
  EXPECT_EQ(worker.identity, "Right");
}

/**
 * @brief Consume a failed switch and reprobe the last working output even if its slot moved.
 */
TEST(VideoCaptureMonitorTest, FailedOpenKeepsLastSuccessfulSelection) {
  video::capture_selection_t worker;
  const platf::capture_outputs_t original {{"0", "1", "2"}, {"A", "B", "C"}};
  worker.refresh(original, "2", {});
  const video::display_switch_state_t::request_t request {1, {}, std::make_shared<const std::string>("B")};
  EXPECT_FALSE(worker.try_open(original, "0", request, [](const auto &name, const auto &selector) {
    EXPECT_EQ(name, "1");
    EXPECT_EQ(selector, "B");
    return false;
  }));
  EXPECT_EQ(worker.generation, 1U);
  EXPECT_EQ(worker.index, 2);
  EXPECT_EQ(worker.identity, "C");

  const platf::capture_outputs_t reordered {{"0", "1", "2"}, {"A", "C", "B"}};
  EXPECT_TRUE(worker.try_open(reordered, "0", request, [](const auto &name, const auto &selector) {
    return name == "1" && selector == "C";
  }));
  EXPECT_EQ(worker.index, 1);
  EXPECT_EQ(worker.identity, "C");
}

/**
 * @brief An unnamed startup fallback must not mask the configured output once it wakes.
 */
TEST(VideoCaptureMonitorTest, UsesConfiguredOutputAfterUnnamedFallback) {
  video::capture_selection_t worker;
  worker.refresh({}, "", {});
  worker.refresh(platf::capture_outputs_t::named({"Left", "Right"}), "Right", {});
  EXPECT_EQ(worker.index, 1);
  EXPECT_EQ(worker.identity, "Right");
}

/**
 * @brief A failed worker probe may reuse the current device but cannot validate a queued target.
 */
TEST(VideoCaptureMonitorTest, FailedRefreshConsumesSwitchAndWithdrawsCachedSelectors) {
  video::display_switch_state_t state;
  video::encoder_t encoder {};
  const auto event = std::make_shared<safe::mail_raw_t>()->event<int>("monitor");
  video::capture_selection_t worker;
  worker.refresh({}, "Left", {});
  EXPECT_EQ(worker.outputs.names, std::vector<std::string> {"Left"});
  EXPECT_EQ(worker.outputs.selectors, std::vector<std::string> {""});
  const auto available = platf::capture_outputs_t::named({"Left", "Right"});
  worker.refresh(available, "", {});
  state.start_worker();
  state.publish(encoder, worker.outputs.selectors, worker.index);
  ASSERT_TRUE(state.select("Right"));
  state.withdraw(encoder);
  worker.refresh({}, "", state.poll(event));
  EXPECT_EQ(worker.outputs.names[worker.index], "Left");
  EXPECT_EQ(worker.generation, state.poll(event).generation);
  state.publish(encoder, worker.outputs.selectors, worker.index);
  EXPECT_TRUE(state.displays().empty());
  EXPECT_FALSE(state.select("Right"));
  worker.refresh(available, "", state.poll(event));
  EXPECT_EQ(worker.identity, "Left");

  event->raise(1);
  worker.refresh({}, "", state.poll(event));
  EXPECT_EQ(worker.outputs.names[worker.index], "Right");
  worker.refresh(available, "", state.poll(event));
  EXPECT_EQ(worker.identity, "Right");
  state.stop_worker();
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
