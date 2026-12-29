/**
 * @file tests/unit/test_video_capture_groups.cpp
 * @brief Regressions for capture groups with mixed encoder backends.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <latch>
#include <memory>
#include <stdexcept>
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

/**
 * @brief Different capture workers can overlap, but only the last shutdown can run idle cleanup.
 */
TEST(VideoCaptureResourceGateTest, CleansUpOnlyAfterLastWorkerStops) {
  video::capture_resource_gate_t gate;
  int cleanups = 0;
  const auto on_idle = [&cleanups] {
    ++cleanups;
  };

  gate.acquire_worker();
  gate.acquire_worker();
  EXPECT_FALSE(gate.try_acquire_probe());
  gate.release_worker(on_idle);
  EXPECT_EQ(cleanups, 0);
  EXPECT_FALSE(gate.try_acquire_probe());
  gate.release_worker(on_idle);
  EXPECT_EQ(cleanups, 1);
  EXPECT_TRUE(gate.try_acquire_probe());
}

/**
 * @brief A failed group start must return its gate slot before the next probe or worker can start.
 */
TEST(VideoCaptureResourceGateTest, RollsBackFailedWorkerStartAndAllowsRetry) {
  video::capture_resource_gate_t gate;
  video::encoder_t encoder {};
  int attempts = 0;
  int cleanups = 0;
  const auto on_idle = [&cleanups] {
    ++cleanups;
  };
  video::capture_group_pool_t<capture_context_t> groups {
    [&gate, &attempts, &on_idle](auto &) {
      gate.acquire_worker();
      if (++attempts == 1) {
        gate.release_worker(on_idle);
        return -1;
      }
      return 0;
    },
    [&gate, &on_idle](auto &) {
      gate.release_worker(on_idle);
    },
  };

  EXPECT_FALSE(groups.ref(&encoder));
  EXPECT_EQ(cleanups, 1);
  EXPECT_TRUE(gate.try_acquire_probe());
  auto retry = groups.ref(&encoder);
  ASSERT_TRUE(retry);
  EXPECT_FALSE(gate.try_acquire_probe());
  retry = {};
  EXPECT_EQ(cleanups, 2);
}

/**
 * @brief Workers and probes cannot enter while cleanup runs after either kind of resource user.
 */
TEST(VideoCaptureResourceGateTest, BlocksWorkerAndProbeUntilCleanupCompletes) {
  using namespace std::chrono_literals;

  for (const bool after_probe : {false, true}) {
    SCOPED_TRACE(after_probe);
    video::capture_resource_gate_t gate;
    std::promise<void> cleanup_entered;
    std::promise<void> finish_cleanup;
    auto cleanup_done = finish_cleanup.get_future();
    std::latch contenders_started {2};
    const auto on_idle = [&] {
      cleanup_entered.set_value();
      EXPECT_EQ(cleanup_done.wait_for(5s), std::future_status::ready);
    };
    auto release = std::async(std::launch::async, [&] {
      if (after_probe) {
        auto probe = gate.acquire_probe();
        probe.release(true, on_idle);
      } else {
        gate.acquire_worker();
        gate.release_worker(on_idle);
      }
    });
    ASSERT_EQ(cleanup_entered.get_future().wait_for(5s), std::future_status::ready);
    // A nonblocking attempt must be able to take the gate mutex during cleanup, but cannot enter.
    EXPECT_FALSE(gate.try_acquire_probe());

    auto worker = std::async(std::launch::async, [&] {
      contenders_started.count_down();
      gate.acquire_worker();
      gate.release_worker();
    });
    auto probe = std::async(std::launch::async, [&] {
      contenders_started.count_down();
      auto guard = gate.acquire_probe();
    });
    contenders_started.wait();
    EXPECT_EQ(worker.wait_for(25ms), std::future_status::timeout);
    EXPECT_EQ(probe.wait_for(25ms), std::future_status::timeout);

    finish_cleanup.set_value();
    release.get();
    worker.get();
    probe.get();
  }
}

/**
 * @brief A cache hit or an unused guard never triggers CUDA cleanup.
 */
TEST(VideoCaptureResourceGateTest, CleansUpOnlyIfAProbeRan) {
  video::capture_resource_gate_t gate;
  int cleanups = 0;
  const auto on_idle = [&cleanups] {
    ++cleanups;
  };

  {
    auto unused = gate.acquire_probe();
    EXPECT_FALSE(gate.try_acquire_probe());
  }
  auto cache_hit = gate.try_acquire_probe();
  ASSERT_TRUE(cache_hit);
  cache_hit->release(false, on_idle);
  EXPECT_EQ(cleanups, 0);
  auto actual_probe = gate.acquire_probe();
  actual_probe.release(true, on_idle);
  EXPECT_EQ(cleanups, 1);
  EXPECT_TRUE(gate.try_acquire_probe());
}

/**
 * @brief A throwing cleanup still clears the gate so the next worker or probe can enter.
 */
TEST(VideoCaptureResourceGateTest, ClearsCleanupStateOnException) {
  video::capture_resource_gate_t gate;
  const auto on_idle = [] {
    throw std::runtime_error {"cleanup failed"};
  };

  gate.acquire_worker();
  EXPECT_THROW(gate.release_worker(on_idle), std::runtime_error);
  auto probe = gate.try_acquire_probe();
  ASSERT_TRUE(probe);
  EXPECT_THROW(probe->release(true, on_idle), std::runtime_error);
  EXPECT_TRUE(gate.try_acquire_probe());
}
