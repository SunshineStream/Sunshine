/**
 * @file tests/unit/test_entry_handler.cpp
 * @brief Test src/entry_handler.*.
 */

// test includes
#include "../tests_common.h"
#include "../tests_log_checker.h"

// standard includes
#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <type_traits>

// lib includes
#include <boost/filesystem/operations.hpp>

// local includes
#include <src/entry_handler.h>

#ifdef _WIN32
  // lib includes
  #include <Windows.h>

  // local includes
  #include "src/platform/windows/service_control.h"

namespace {
  /**
   * @brief Simulate a running service without touching Windows or waiting between polls.
   * @return Service operations that an individual test can override.
   */
  service_ctrl::service_api_t running_service() {
    static std::remove_pointer_t<SC_HANDLE> manager {};
    static std::remove_pointer_t<SC_HANDLE> service {};
    return {
      .open_manager = [](LPCSTR, LPCSTR, DWORD access) {
        EXPECT_EQ(access, SC_MANAGER_CONNECT);
        return &manager;
      },
      .open_service = [](SC_HANDLE handle, LPCSTR name, DWORD access) {
        EXPECT_EQ(handle, &manager);
        EXPECT_STREQ(name, "SunshineService");
        EXPECT_NE(access & SERVICE_QUERY_STATUS, 0U);
        return &service;
      },
      .close_handle = [](SC_HANDLE handle) {
        EXPECT_TRUE(std::ranges::contains(std::array {&service, &manager}, handle));
        return TRUE;
      },
      .query = [](SC_HANDLE handle, LPSERVICE_STATUS status) {
        EXPECT_EQ(handle, &service);
        status->dwCurrentState = SERVICE_RUNNING;
        return TRUE;
      },
      .start = [](SC_HANDLE handle, DWORD, LPCSTR *) {
        EXPECT_EQ(handle, &service);
        return TRUE;
      },
      .wait = [](DWORD milliseconds) {
        EXPECT_EQ(milliseconds, 1000UL);
      },
    };
  }
}  // namespace

/**
 * @brief Preserve error 1060 through logging and closing the service manager.
 */
TEST(EntryHandlerTests, DetectsMissingServiceWhenOpeningRegistrationFails) {
  auto api = running_service();
  api.open_service = [](SC_HANDLE, LPCSTR, DWORD) -> SC_HANDLE {
    SetLastError(ERROR_SERVICE_DOES_NOT_EXIST);
    return nullptr;
  };
  api.close_handle = [](SC_HANDLE) {
    SetLastError(ERROR_SUCCESS);
    return TRUE;
  };
  EXPECT_EQ(api.get_shortcut_action(), service_ctrl::shortcut_action_e::report_missing);
  EXPECT_FALSE(api.start_service());
}

/**
 * @brief A manager permission failure leaves the administrator launch available.
 */
TEST(EntryHandlerTests, AllowsElevationWhenServiceManagerIsInaccessible) {
  auto api = running_service();
  api.open_manager = [](LPCSTR, LPCSTR, DWORD) -> SC_HANDLE {
    SetLastError(ERROR_ACCESS_DENIED);
    return nullptr;
  };
  EXPECT_EQ(api.get_shortcut_action(), service_ctrl::shortcut_action_e::start);
}

/**
 * @brief Ignore any status written by a failed query, including during startup.
 */
TEST(EntryHandlerTests, RejectsRunningStateFromFailedQuery) {
  auto api = running_service();
  api.query = [](SC_HANDLE, LPSERVICE_STATUS status) {
    status->dwCurrentState = SERVICE_RUNNING;
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  };
  EXPECT_EQ(api.get_shortcut_action(), service_ctrl::shortcut_action_e::start);
  EXPECT_FALSE(api.start_service());
}

/**
 * @brief The elevated shortcut succeeds only when the service reaches the running state.
 */
TEST(EntryHandlerTests, ChecksFinalStateAfterServiceStart) {
  auto api = running_service();
  EXPECT_EQ(api.get_shortcut_action(), service_ctrl::shortcut_action_e::done);
  EXPECT_TRUE(api.start_service());
  api.query = [](SC_HANDLE, LPSERVICE_STATUS status) {
    status->dwCurrentState = SERVICE_STOPPED;
    return TRUE;
  };
  EXPECT_EQ(api.get_shortcut_action(), service_ctrl::shortcut_action_e::start);
  EXPECT_FALSE(api.start_service());
}

/**
 * @brief Poll again after a pending state and tolerate a concurrent service start.
 */
TEST(EntryHandlerTests, PollsPendingServiceAfterConcurrentStart) {
  auto api = running_service();
  api.start = [](SC_HANDLE, DWORD, LPCSTR *) {
    SetLastError(ERROR_SERVICE_ALREADY_RUNNING);
    return FALSE;
  };
  static int queries;
  queries = 0;
  api.query = [](SC_HANDLE, LPSERVICE_STATUS status) {
    status->dwCurrentState = ++queries == 1 ? SERVICE_START_PENDING : SERVICE_RUNNING;
    return TRUE;
  };
  EXPECT_TRUE(api.start_service());
  EXPECT_EQ(queries, 2);
  api.start = [](SC_HANDLE, DWORD, LPCSTR *) {
    SetLastError(ERROR_SERVICE_DISABLED);
    return FALSE;
  };
  EXPECT_FALSE(api.start_service());
  EXPECT_EQ(queries, 2);
}

/**
 * @brief A missing service cannot be started, even by the elevated shortcut.
 */
TEST(EntryHandlerTests, ReportsMissingServiceWithoutRequestingElevation) {
  EXPECT_EQ(service_ctrl::shortcut_action_for_status(ERROR_SERVICE_DOES_NOT_EXIST, 0), service_ctrl::shortcut_action_e::report_missing);
}

/**
 * @brief A failed status query must leave the elevated start path available.
 */
TEST(EntryHandlerTests, StillTriesElevationWhenServiceQueryIsDenied) {
  EXPECT_EQ(service_ctrl::shortcut_action_for_status(ERROR_ACCESS_DENIED, SERVICE_RUNNING), service_ctrl::shortcut_action_e::start);
}

/**
 * @brief Only a successful running status skips startup for an installed service.
 */
TEST(EntryHandlerTests, StartsStoppedServiceAndLeavesRunningServiceAlone) {
  EXPECT_EQ(service_ctrl::shortcut_action_for_status(ERROR_SUCCESS, SERVICE_STOPPED), service_ctrl::shortcut_action_e::start);
  EXPECT_EQ(service_ctrl::shortcut_action_for_status(ERROR_SUCCESS, SERVICE_RUNNING), service_ctrl::shortcut_action_e::done);
}
#endif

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
