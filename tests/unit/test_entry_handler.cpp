/**
 * @file tests/unit/test_entry_handler.cpp
 * @brief Test src/entry_handler.*.
 */

// test includes
#include "../tests_common.h"
#include "../tests_log_checker.h"

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

// lib includes
#include <boost/filesystem/operations.hpp>

// local includes
#include <src/entry_handler.h>
#include <src/thread_pool.h>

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
 * @brief Test fixture that redirects the credentials file to a temporary path.
 */
class CredsCommandTest: public BaseTest {
private:
  std::string original_credentials_file;
  std::filesystem::path credentials_path_;

protected:
  /**
   * @brief Redirect credential writes to a directory owned by this test.
   */
  void SetUp() override {
    BaseTest::SetUp();
    original_credentials_file = config::sunshine.credentials_file;
    const auto directory = std::filesystem::temp_directory_path() / boost::filesystem::unique_path("sunshine-test-creds-%%%%%%%%%%%%%%%%").string();  // NOSONAR(cpp:S5443): The directory is reserved before use.
    ASSERT_TRUE(std::filesystem::create_directory(directory));
    credentials_path_ = directory / "credentials.json";
    config::sunshine.credentials_file = credentials_path_.string();
  }

  /**
   * @brief Restore the original path and clean up the fixture's directory.
   */
  void TearDown() override {
    config::sunshine.credentials_file = original_credentials_file;
    if (!credentials_path_.empty()) {
      EXPECT_NO_THROW(std::filesystem::remove_all(credentials_path_.parent_path()));
    }
    BaseTest::TearDown();
  }

  const std::filesystem::path &credentials_path() const {
    return credentials_path_;
  }
};

/**
 * @brief Test that `--creds` without arguments prints help instead of reading past the argument list.
 */
TEST_F(CredsCommandTest, MissingArgumentsPrintHelpWithoutSavingCredentials) {
  std::array<char *, 1> no_args {nullptr};
  EXPECT_EQ(args::creds("sunshine", 0, no_args.data()), 0);
  EXPECT_TRUE(coutBuffer().str().contains("Usage: sunshine"));
  EXPECT_FALSE(std::filesystem::exists(credentials_path()));
  coutBuffer().str({});

  // Only the username was supplied. The password slot is the argv terminator.
  std::string username {"user"};
  std::array<char *, 2> one_arg {username.data(), nullptr};
  EXPECT_EQ(args::creds("sunshine", 1, one_arg.data()), 0);
  EXPECT_TRUE(coutBuffer().str().contains("Usage: sunshine"));
  EXPECT_FALSE(std::filesystem::exists(credentials_path()));
}

/**
 * @brief Test that a `help` argument prints usage without saving credentials.
 */
TEST_F(CredsCommandTest, HelpArgumentDoesNotSaveCredentials) {
  std::string help {"help"};
  std::string secret {"secret"};
  std::array<char *, 3> help_username {help.data(), secret.data(), nullptr};
  EXPECT_EQ(args::creds("sunshine", 2, help_username.data()), 0);
  EXPECT_TRUE(coutBuffer().str().contains("Usage: sunshine"));
  EXPECT_FALSE(std::filesystem::exists(credentials_path()));
  coutBuffer().str({});

  std::string username {"user"};
  std::array<char *, 3> help_password {username.data(), help.data(), nullptr};
  EXPECT_EQ(args::creds("sunshine", 2, help_password.data()), 0);
  EXPECT_TRUE(coutBuffer().str().contains("Usage: sunshine"));
  EXPECT_FALSE(std::filesystem::exists(credentials_path()));
}

/**
 * @brief Test that a username and password are still saved.
 */
TEST_F(CredsCommandTest, SavesProvidedCredentials) {
  std::string username {"user"};
  std::string secret {"secret"};
  std::array<char *, 3> argv {username.data(), secret.data(), nullptr};
  EXPECT_EQ(args::creds("sunshine", 2, argv.data()), 0);
  EXPECT_TRUE(std::filesystem::exists(credentials_path()));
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

/**
 * @brief Test that a watchdog that has already started still finds the cleanup, which is cleared only after it ends.
 */
TEST_F(ForcedShutdownCleanupTest, RetiringWaitsForRunningWatchdog) {
  std::atomic_int calls = 0;
  std::promise<void> watchdog_started;
  auto started = watchdog_started.get_future();
  lifetime::set_forced_shutdown_cleanup([&calls]() {
    ++calls;
  });

  thread_pool_util::ThreadPool pool {1};
  pool.push([&watchdog_started]() {
    watchdog_started.set_value();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    lifetime::run_forced_shutdown_cleanup();
  });
  ASSERT_EQ(started.wait_for(std::chrono::seconds(5)), std::future_status::ready);

  lifetime::retire_forced_shutdown_cleanup(pool);
  EXPECT_FALSE(pool.running());
  EXPECT_EQ(calls, 1);

  // The cleanup is cleared, and retiring again after the pool was joined is harmless.
  lifetime::retire_forced_shutdown_cleanup(pool);
  EXPECT_TRUE(lifetime::run_forced_shutdown_cleanup());
  EXPECT_EQ(calls, 1);
}

/**
 * @brief Test that a graceful shutdown restores the display only after capture has stopped.
 */
TEST(GracefulShutdownTest, RestoresDisplayAfterCaptureStops) {
  std::promise<void> join_entered;
  std::promise<void> release_join;
  std::promise<void> shutdown_finished;
  auto entered = join_entered.get_future();
  auto released = release_join.get_future();
  auto finished = shutdown_finished.get_future();
  std::atomic_int restores = 0;

  std::jthread shutdown {[&join_entered, &released, &restores, &shutdown_finished]() {
    lifetime::finish_shutdown(
      [&join_entered, &released]() {
        join_entered.set_value();
        released.wait_for(std::chrono::seconds(10));
      },
      [&restores]() {
        ++restores;
      }
    );
    shutdown_finished.set_value();
  }};

  EXPECT_EQ(entered.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_EQ(restores, 0);

  release_join.set_value();
  EXPECT_EQ(finished.wait_for(std::chrono::seconds(5)), std::future_status::ready);
  EXPECT_EQ(restores, 1);
}
