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
#include <exception>
#include <future>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

// local includes
#include <src/nvhttp.h>
#include <src/utility.h>
#include <src/video.h>
#include <src/video_capture_groups.h>

namespace {
  /**
   * @brief Dedicated exception type thrown by cleanup recovery tests.
   */
  struct cleanup_failure_t final: std::exception {
    const char *what() const noexcept override {
      return "cleanup failed";
    }
  };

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
    const auto on_idle = [&cleanup_entered, &cleanup_done] {
      cleanup_entered.set_value();
      EXPECT_EQ(cleanup_done.wait_for(5s), std::future_status::ready);
    };
    std::jthread release {[after_probe, &gate, &on_idle] {
      if (after_probe) {
        auto probe = gate.acquire_probe();
        probe.release(true, on_idle);
      } else {
        gate.acquire_worker();
        gate.release_worker(on_idle);
      }
    }};
    ASSERT_EQ(cleanup_entered.get_future().wait_for(5s), std::future_status::ready);
    // A nonblocking attempt must be able to take the gate mutex during cleanup, but cannot enter.
    EXPECT_FALSE(gate.try_acquire_probe());

    std::promise<void> worker_finished;
    auto worker_future = worker_finished.get_future();
    std::jthread worker {[&contenders_started, &gate, &worker_finished] {
      contenders_started.count_down();
      gate.acquire_worker();
      gate.release_worker();
      worker_finished.set_value();
    }};
    std::promise<void> probe_finished;
    auto probe_future = probe_finished.get_future();
    std::jthread probe {[&contenders_started, &gate, &probe_finished] {
      contenders_started.count_down();
      auto guard = gate.acquire_probe();
      probe_finished.set_value();
    }};
    contenders_started.wait();
    EXPECT_EQ(worker_future.wait_for(25ms), std::future_status::timeout);
    EXPECT_EQ(probe_future.wait_for(25ms), std::future_status::timeout);

    finish_cleanup.set_value();
    release.join();
    worker.join();
    probe.join();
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
    throw cleanup_failure_t {};
  };

  gate.acquire_worker();
  EXPECT_THROW(gate.release_worker(on_idle), cleanup_failure_t);
  auto probe = gate.try_acquire_probe();
  ASSERT_TRUE(probe);
  EXPECT_THROW(probe->release(true, on_idle), cleanup_failure_t);
  EXPECT_TRUE(gate.try_acquire_probe());
}

/**
 * @brief Launch and resume probing must never block the HTTPS thread waiting for an active worker to stop.
 */
TEST(VideoCaptureResourceGateTest, HttpsProbeDoesNotWaitForActiveWorker) {
  using namespace std::chrono_literals;

  // Use the non-cacheable software encoder so the cached modern path still needs a fresh probe.
  ASSERT_FALSE(video::is_encoder_probe_cacheable(&video::software));
  video::encoder_t legacy_mpeg2 {};
  video::encoder_t legacy_h263p {};

  struct probe_case_t {
    const char *label;
    video::probe_cache_state_for_testing_t cache;
    int expected_result;
  };

  const std::array<probe_case_t, 4> cases {{
    {"modern_reprobe", {.chosen_encoder = &video::software}, 0},
    {"legacy_mpeg2", {.mpeg2_encoder = &legacy_mpeg2}, 0},
    {"legacy_h263p", {.h263p_encoder = &legacy_h263p}, 0},
    {"empty_cache", {}, -1},
  }};

  auto &gate = video::capture_resource_gate_for_testing();
  for (const auto &test_case : cases) {
    SCOPED_TRACE(test_case.label);
    const auto previous_cache = video::swap_probe_cache_for_testing(test_case.cache);
    auto restore_cache = util::fail_guard([previous_cache] {
      video::swap_probe_cache_for_testing(previous_cache);
    });

    std::promise<int> probe_result;
    auto result_future = probe_result.get_future();
    gate.acquire_worker();
    bool worker_held = true;
    auto unlock_worker = [&gate, &worker_held] {
      if (worker_held) {
        gate.release_worker();
        worker_held = false;
      }
    };
    std::jthread https_probe {[&probe_result] {
      const nvhttp::probe_wait_t wait {
        .now = [] {
          return std::chrono::steady_clock::now();
        },
        .sleep = [](std::chrono::milliseconds duration) {
          std::this_thread::sleep_for(duration);
        },
        .cancelled = [] {
          return false;
        },
      };
      const auto has_display = [] {
        return true;
      };
      probe_result.set_value(nvhttp::probe_for_stream(video::probe_encoders, has_display, 100ms, 10ms, wait));
    }};
    auto release_worker = util::fail_guard(unlock_worker);

    // Assert completion while the worker is still alive so an unbounded wait fails here.
    const auto status = result_future.wait_for(500ms);
    EXPECT_EQ(status, std::future_status::ready);
    if (status == std::future_status::ready) {
      EXPECT_EQ(result_future.get(), test_case.expected_result);
    }

    // Release the worker only after the assertion so a failed wait can still unwind cleanly.
    unlock_worker();
    https_probe.join();
  }
}
