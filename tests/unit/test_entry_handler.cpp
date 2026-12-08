/**
 * @file tests/unit/test_entry_handler.cpp
 * @brief Test src/entry_handler.*.
 */

// test includes
#include "../tests_common.h"
#include "../tests_log_checker.h"

// standard includes
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>

// local includes
#include <src/entry_handler.h>

/**
 * @brief Test fixture that restores Web UI URL configuration after each test.
 */
class LaunchUiUrlTest: public BaseTest {
private:
  std::string original_bind_address;
  std::uint16_t original_port;

protected:
  void SetUp() override {
    BaseTest::SetUp();
    original_bind_address = config::sunshine.bind_address;
    original_port = config::sunshine.port;
    config::sunshine.port = 47989;
  }

  void TearDown() override {
    config::sunshine.bind_address = original_bind_address;
    config::sunshine.port = original_port;
    BaseTest::TearDown();
  }
};

/**
 * @brief Test that Web UI URLs use localhost when no bind address is configured.
 */
TEST_F(LaunchUiUrlTest, UsesLocalhostWithoutBindAddress) {
  config::sunshine.bind_address = "";

  EXPECT_EQ(get_launch_ui_url(), "https://localhost:47990");
  EXPECT_EQ(get_launch_ui_url("/pin"), "https://localhost:47990/pin");
}

/**
 * @brief Test that Web UI URLs use the configured IPv4 bind address.
 */
TEST_F(LaunchUiUrlTest, UsesConfiguredIPv4Address) {
  config::sunshine.bind_address = "198.51.100.56";

  EXPECT_EQ(get_launch_ui_url(), "https://198.51.100.56:47990");
}

/**
 * @brief Test that Web UI URLs enclose configured IPv6 bind addresses in brackets.
 */
TEST_F(LaunchUiUrlTest, EscapesConfiguredIPv6Address) {
  config::sunshine.bind_address = "2001:db8::1";

  EXPECT_EQ(get_launch_ui_url("/config"), "https://[2001:db8::1]:47990/config");
}

TEST(EntryHandlerTests, LogPublisherDataTest) {
  // call log_publisher_data
  log_publisher_data();

  // check if specific log messages exist
  ASSERT_TRUE(log_checker::line_starts_with("test_sunshine.log", "Info: Package Publisher: "));
  ASSERT_TRUE(log_checker::line_starts_with("test_sunshine.log", "Info: Publisher Website: "));
  ASSERT_TRUE(log_checker::line_starts_with("test_sunshine.log", "Info: Get support: "));
}

/**
 * @brief Test fixture that clears the forced-shutdown cleanup after each test.
 */
class ForcedShutdownCleanupTest: public BaseTest {
protected:
  void TearDown() override {
    lifetime::set_forced_shutdown_cleanup({});
    BaseTest::TearDown();
  }
};

/**
 * @brief Test that the forced-shutdown cleanup succeeds when no cleanup is set.
 */
TEST_F(ForcedShutdownCleanupTest, SucceedsWithoutCleanup) {
  EXPECT_TRUE(lifetime::run_forced_shutdown_cleanup());
}

/**
 * @brief Test that the forced-shutdown cleanup runs the cleanup that was set.
 */
TEST_F(ForcedShutdownCleanupTest, RunsCleanup) {
  auto calls = std::make_shared<std::atomic_int>(0);
  lifetime::set_forced_shutdown_cleanup([calls]() {
    ++*calls;
  });

  EXPECT_TRUE(lifetime::run_forced_shutdown_cleanup());
  EXPECT_EQ(calls->load(), 1);
}

/**
 * @brief Test that clearing the forced-shutdown cleanup stops it from running.
 */
TEST_F(ForcedShutdownCleanupTest, ClearedCleanupDoesNotRun) {
  auto calls = std::make_shared<std::atomic_int>(0);
  lifetime::set_forced_shutdown_cleanup([calls]() {
    ++*calls;
  });
  lifetime::set_forced_shutdown_cleanup({});

  EXPECT_TRUE(lifetime::run_forced_shutdown_cleanup());
  EXPECT_EQ(calls->load(), 0);
}

/**
 * @brief Test that a cleanup that hangs does not hold the forced shutdown up past its timeout.
 */
TEST_F(ForcedShutdownCleanupTest, GivesUpOnCleanupThatHangs) {
  auto release = std::make_shared<std::promise<void>>();
  auto released = release->get_future().share();
  auto finished = std::make_shared<std::promise<void>>();
  auto finished_future = finished->get_future();
  lifetime::set_forced_shutdown_cleanup([released, finished]() {
    released.wait();
    finished->set_value();
  });

  const auto start = std::chrono::steady_clock::now();
  EXPECT_FALSE(lifetime::run_forced_shutdown_cleanup(std::chrono::milliseconds(50)));
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(5));
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "Forced-shutdown cleanup didn't finish in 50 ms"));

  // Let the detached cleanup thread finish before the test ends.
  release->set_value();
  EXPECT_EQ(finished_future.wait_for(std::chrono::seconds(5)), std::future_status::ready);
}

/**
 * @brief Error thrown by a forced-shutdown cleanup under test.
 */
class cleanup_error: public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

/**
 * @brief Test that a cleanup that throws a standard exception is reported as a failure.
 */
TEST_F(ForcedShutdownCleanupTest, ReportsCleanupThatThrows) {
  lifetime::set_forced_shutdown_cleanup([]() {
    throw cleanup_error("restore failed");
  });

  EXPECT_FALSE(lifetime::run_forced_shutdown_cleanup());
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "Forced-shutdown cleanup failed: restore failed"));
}

/**
 * @brief Test that a cleanup that throws something other than a standard exception is reported as a failure.
 */
TEST_F(ForcedShutdownCleanupTest, ReportsCleanupThatThrowsUnknown) {
  lifetime::set_forced_shutdown_cleanup([]() {
    throw 42;  // NOSONAR(cpp:S1035): tests the handler for exceptions not derived from std::exception
  });

  EXPECT_FALSE(lifetime::run_forced_shutdown_cleanup());
  EXPECT_TRUE(log_checker::line_contains("test_sunshine.log", "Forced-shutdown cleanup failed with an unknown error"));
}
