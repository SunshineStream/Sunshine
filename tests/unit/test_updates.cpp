/**
 * @file tests/unit/test_updates.cpp
 * @brief Offline tests for release selection and the update worker's timer.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <future>
#include <thread>

// local includes
#include <src/config.h>
#include <src/updates.h>
#include <src/utility.h>

using namespace std::chrono_literals;

namespace {
  using updates::status_e;
  constexpr auto stable = R"({"tag_name":"v2026.101.10","prerelease":false,"draft":false})";  ///< Stable release response.
}  // namespace

/**
 * @brief Compare numeric versions and never announce the same or an older release twice.
 */
TEST(UpdateCheck, AnnouncesEachNewVersionOncePerSession) {
  updates::monitor_t monitor;
  EXPECT_EQ(monitor.evaluate("2026.101.10", stable).status, status_e::current);
  EXPECT_EQ(monitor.evaluate("v2026.102.1", stable).status, status_e::current);
  const auto result = monitor.evaluate("2026.101.9", stable);
  EXPECT_EQ(result.status, status_e::available);
  EXPECT_EQ(result.tag, "v2026.101.10");
  EXPECT_EQ(monitor.evaluate("2026.101.9", stable).status, status_e::reported);
  EXPECT_EQ(monitor.evaluate("2026.101.9", R"({"tag_name":"v2027.101.1"})").status, status_e::available);
  EXPECT_EQ(monitor.evaluate("2026.101.9", stable).status, status_e::reported);
  updates::monitor_t restarted;
  EXPECT_EQ(restarted.evaluate("2026.101.9", stable).status, status_e::available);
}

/**
 * @brief Only published pre-releases newer than both the stable and installed versions qualify.
 */
TEST(UpdateCheck, SelectsNewestEligiblePreRelease) {
  updates::monitor_t monitor;
  constexpr auto releases = R"([
    null, {}, {"prerelease":true,"tag_name":42},
    {"prerelease":true,"tag_name":"v2027.101.3","draft":true},
    {"prerelease":true,"tag_name":"v2026.101.12"},
    {"prerelease":true,"tag_name":"v2026.101.11"},
    {"prerelease":false,"tag_name":"v2027.101.1"}
  ])";
  EXPECT_EQ(monitor.evaluate("2026.101.10", stable).status, status_e::current);
  const auto result = monitor.evaluate("2026.101.10", stable, releases);
  EXPECT_EQ(result.status, status_e::available);
  EXPECT_EQ(result.tag, "v2026.101.12");
  EXPECT_EQ(monitor.evaluate("2026.101.13", stable, releases).status, status_e::current);
  updates::monitor_t other;
  EXPECT_EQ(other.evaluate("2025.101.1", stable, R"([{"prerelease":true,"tag_name":"v2025.101.2"}])").tag, "v2026.101.10");
}

/**
 * @brief Failed requests and malformed metadata never consume the next legitimate notification.
 */
TEST(UpdateCheck, RejectsInvalidVersionsAndResponses) {
  updates::monitor_t monitor;
  for (const auto *invalid : {"", "{}", "null", "[]", "bad json", R"({"tag_name":1})", R"({"tag_name":"v2.1"})", R"({"tag_name":"v2.1.0-extra"})", R"({"tag_name":"v2.1.0","prerelease":true})", R"({"tag_name":"v2.1.0","draft":true})", R"({"tag_name":"v2.1.0;extra"})", R"({"tag_name":"v99999999999999.1.0"})"}) {
    EXPECT_EQ(monitor.evaluate("1.0.0", invalid).status, status_e::failed) << invalid;
  }
  EXPECT_EQ(monitor.evaluate("0.0.0-dirty", stable).status, status_e::failed);
  EXPECT_EQ(monitor.evaluate("1.0.0", stable, "{}").status, status_e::failed);
  EXPECT_EQ(monitor.evaluate("1.0.0", stable, "[]").status, status_e::available);
}

/**
 * @brief Manual checks interrupt disabled timers and coalesce before the next check.
 */
TEST(UpdateCheck, SupportsManualRequestsAndTimedWakeups) {
  updates::monitor_t monitor;
  monitor.request();
  monitor.request();
  EXPECT_TRUE(monitor.wait({}, 0ms));
  EXPECT_FALSE(monitor.wait({}, 1ms));
  std::promise<bool> observed;
  auto result = observed.get_future();
  std::jthread worker([&monitor, &observed](std::stop_token stop) {
    observed.set_value(monitor.wait(stop, 0ms));
  });
  monitor.request();
  ASSERT_EQ(result.wait_for(2s), std::future_status::ready);
  EXPECT_TRUE(result.get());
}

/**
 * @brief Shutdown interrupts a manual-only or long periodic wait.
 */
TEST(UpdateCheck, ShutdownDoesNotWaitForTheNextCheck) {
  updates::monitor_t monitor;
  std::stop_source shutdown;
  shutdown.request_stop();
  monitor.request();
  EXPECT_FALSE(monitor.wait(shutdown.get_token(), 0ms));
  EXPECT_FALSE(monitor.wait(shutdown.get_token(), 24h));
}

/**
 * @brief A stop request wakes an active worker without simulating a tray click.
 */
TEST(UpdateCheck, CancelsManualAndScheduledWaits) {
  for (const auto delay : {0min, 1min}) {
    updates::monitor_t monitor;
    std::promise<void> started;
    std::promise<bool> observed;
    auto result = observed.get_future();
    std::jthread worker([&monitor, &started, &observed, delay](std::stop_token stop) {
      started.set_value();
      observed.set_value(monitor.wait(stop, delay));
    });
    started.get_future().wait();
    worker.request_stop();
    if (result.wait_for(2s) != std::future_status::ready) {
      monitor.request();
      FAIL() << "Cancellation did not wake the update worker";
    }
    EXPECT_FALSE(result.get());
    EXPECT_FALSE(monitor.wait({}, 1ms));
  }
}

/**
 * @brief A headless server should not contact GitHub without a configured destination and interval.
 */
TEST(UpdateCheck, StartsOnlyWithAnActiveDestination) {
  const auto interval = config::sunshine.update_check_interval;
  const auto command = config::sunshine.update_command;
  const auto restore = util::fail_guard([interval, command]() {
    config::sunshine.update_check_interval = interval;
    config::sunshine.update_command = command;
  });
  config::sunshine.update_check_interval = 0;
  config::sunshine.update_command = "notify";
  EXPECT_FALSE(updates::start(nullptr).joinable());
  EXPECT_TRUE(updates::start([](const updates::result_t &) {
              }).joinable());
  config::sunshine.update_check_interval = 24;
  EXPECT_TRUE(updates::start(nullptr).joinable());
  config::sunshine.update_command.clear();
  EXPECT_FALSE(updates::start(nullptr).joinable());
}
