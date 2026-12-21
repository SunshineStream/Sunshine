/**
 * @file tests/unit/test_updates.cpp
 * @brief Offline tests for release selection and the update worker's timer.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <future>
#include <string>
#include <thread>

#ifdef _WIN32
  // standard includes
  #include <array>
  #include <filesystem>
  #include <sstream>

  // lib includes
  #include <boost/make_shared.hpp>
  #include <boost/program_options/parsers.hpp>

  // local includes
  // Boost.Process must bring in Winsock2 before Windows.h.
  #include <src/compat/boost_process.h>
  #include <src/platform/windows/utf_utils.h>

  // platform includes
  #include <Windows.h>
#else
  // local includes
  #include <src/process.h>
#endif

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
 * @brief Use the exact available version for custom commands and reject unsafe or repeated results.
 */
TEST(UpdateCheck, PinsCommandToTheValidatedRelease) {
  constexpr auto installer = "upgrade --version {tag}";
  updates::monitor_t monitor;
  const auto result = monitor.evaluate("2026.101.9", stable);
  const updates::result_t malformed {status_e::available, "v2026.101.10 /extra"};
  EXPECT_TRUE(monitor.take_action(malformed, installer, false).empty());
  EXPECT_EQ(monitor.take_action(result, installer, false), "upgrade --version v2026.101.10");
  updates::monitor_t notifier;
  const auto notice = notifier.evaluate("2026.101.9", stable);
  EXPECT_TRUE(notifier.take_action(notice, "", false).empty());
  EXPECT_EQ(notifier.take_action(notice, "notify", false), "notify");
  EXPECT_TRUE(monitor.take_action(monitor.evaluate("2026.101.9", stable), installer, false).empty());
}

/**
 * @brief Keep notifying during a stream and run a deferred command once after a fresh idle check.
 */
TEST(UpdateCheck, DefersActionWhileStreamingWithoutRepeatingTheNotice) {
  constexpr auto installed = "2026.101.9";
  constexpr auto command = "upgrade {tag}";
  updates::monitor_t monitor;
  const auto first = monitor.evaluate(installed, stable);
  EXPECT_EQ(first.status, status_e::available);
  EXPECT_TRUE(monitor.take_action(first, command, true).empty());
  EXPECT_TRUE(monitor.take_action({status_e::failed, first.tag}, command, false).empty());
  const auto busy = monitor.evaluate(installed, stable);
  EXPECT_EQ(busy.status, status_e::reported);
  EXPECT_TRUE(monitor.take_action(busy, command, true).empty());
  EXPECT_TRUE(monitor.take_action(monitor.evaluate(installed, ""), command, false).empty());
  const auto idle = monitor.evaluate(installed, stable);
  EXPECT_EQ(idle.status, status_e::reported);
  EXPECT_EQ(monitor.take_action(idle, command, false), "upgrade v2026.101.10");
  EXPECT_TRUE(monitor.take_action(monitor.evaluate(installed, stable), command, false).empty());
}

/**
 * @brief A deferred command must not install a superseded version if the feed rolls back.
 */
TEST(UpdateCheck, OnlyRunsTheNewestDeferredUpdate) {
  constexpr auto newer = R"({"tag_name":"v2026.101.11"})";
  updates::monitor_t monitor;
  const auto action = [&monitor](std::string_view feed, bool streaming) {
    return monitor.take_action(monitor.evaluate("2026.101.9", feed), "upgrade {tag}", streaming);
  };
  EXPECT_TRUE(action(stable, true).empty());
  EXPECT_TRUE(action(newer, true).empty());
  EXPECT_TRUE(action(stable, false).empty());
  EXPECT_EQ(action(newer, false), "upgrade v2026.101.11");
  EXPECT_TRUE(action(newer, false).empty());
}

#ifdef _WIN32
/**
 * @brief The packaged Windows command uses the local script and avoids the shell search path.
 */
TEST(UpdateCheck, RunsBundledUpdaterForValidatedTagOnly) {
  constexpr auto updater = "scripts/sunshine-update.ps1 {tag}";
  updates::monitor_t monitor;
  const auto result = monitor.evaluate("2026.101.9", stable);
  const updates::result_t malformed {status_e::available, "v2026.101.10 -extra"};
  EXPECT_TRUE(monitor.take_action(malformed, updater, false).empty());
  const auto args = boost::program_options::split_winmain(utf_utils::from_utf8(monitor.take_action(result, updater, false)));
  ASSERT_EQ(args.size(), 9U);
  std::array<wchar_t, MAX_PATH> system_dir;
  ASSERT_NE(GetSystemDirectoryW(system_dir.data(), system_dir.size()), 0U);
  EXPECT_EQ(std::filesystem::path {args[0]}, std::filesystem::path {system_dir.data()} / L"WindowsPowerShell/v1.0/powershell.exe");
  EXPECT_EQ(args[1], L"-NoProfile");
  EXPECT_EQ(args[2], L"-NonInteractive");
  EXPECT_EQ(args[3], L"-ExecutionPolicy");
  EXPECT_EQ(args[4], L"RemoteSigned");
  EXPECT_EQ(args[5], L"-File");
  EXPECT_EQ(std::filesystem::path {args[6]}, platf::appdata().parent_path() / L"scripts/sunshine-update.ps1");
  EXPECT_EQ(args[7], L"-Tag");
  EXPECT_EQ(args[8], L"v2026.101.10");
  EXPECT_TRUE(monitor.take_action(monitor.evaluate("2026.101.9", stable), updater, false).empty());
}
#endif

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
 * @brief A delayed upload and the eventual package each get a single, different notification.
 */
TEST(UpdateCheck, ReportsUpstreamBeforePackageWithoutConsumingTheUpdate) {
  updates::monitor_t monitor;
  constexpr auto installed = "2026.101.9";
  const auto waiting = monitor.evaluate(installed, stable, std::nullopt, installed);
  EXPECT_EQ(waiting.status, status_e::current);
  EXPECT_TRUE(waiting.tag.empty());
  EXPECT_EQ(waiting.upstream, "v2026.101.10");
  const auto again = monitor.evaluate(installed, stable, std::nullopt, installed);
  EXPECT_EQ(again.status, status_e::reported);
  EXPECT_TRUE(again.upstream.empty());
  const auto ready = monitor.evaluate(installed, stable, std::nullopt, "2026.101.10");
  EXPECT_EQ(ready.status, status_e::available);
  EXPECT_EQ(ready.tag, waiting.upstream);
  EXPECT_TRUE(ready.upstream.empty());
  EXPECT_EQ(monitor.evaluate(installed, stable, std::nullopt, ready.tag).status, status_e::reported);
}

/**
 * @brief Never pass untrusted or failed checker output through to the notification command.
 */
TEST(UpdateCheck, DistinguishesMissingMetadataFromAPackageDelay) {
  updates::monitor_t monitor;
  for (const auto *invalid : {"", "v2.1.0;extra", "2.1.0\n3.0.0", "failed", "2026.101.10-beta"}) {
    EXPECT_EQ(monitor.evaluate("1.0.0", stable, std::nullopt, invalid).status, status_e::failed);
  }
  updates::monitor_t offline;
  const auto unknown = offline.evaluate("1.0.0", stable, std::nullopt, "");
  EXPECT_EQ(unknown.status, status_e::failed);
  EXPECT_EQ(unknown.upstream, "v2026.101.10");
  EXPECT_TRUE(offline.evaluate("1.0.0", stable, std::nullopt, "").upstream.empty());
  const auto independent = offline.evaluate("1.0.0", "", std::nullopt, "v2.1.0");
  EXPECT_EQ(independent.status, status_e::available);
  EXPECT_EQ(independent.tag, "v2.1.0");
}

/**
 * @brief A newer GitHub preview must not replace the version actually published by the provider.
 */
TEST(UpdateCheck, KeepsTheAvailablePackageWhenGitHubIsAhead) {
  updates::monitor_t monitor;
  const auto result = monitor.evaluate("2026.101.9", stable, R"([{"tag_name":"v2026.101.12","prerelease":true}])", "2026.101.10");
  EXPECT_EQ(result.status, status_e::available);
  EXPECT_EQ(result.tag, "v2026.101.10");
  EXPECT_EQ(result.upstream, "v2026.101.12");
}

/**
 * @brief Select numeric versions from the requested package, ignoring unrelated or malformed records.
 */
TEST(UpdateCheck, ReadsPublishedPackageMetadata) {
  const auto feed = [](std::string_view url) -> std::string {
    if (url.ends_with("/LizardByte/Sunshine")) {
      return R"([{"name":"2.10.0","type":"dir"},{"name":"2.9.1","type":"dir"},{"name":"3.0.0","type":"file"}])";
    }
    if (url.starts_with("https://aur.archlinux.org/")) {
      return R"({"results":[{"Name":"sunshine-git","Version":"3.0.0-1"},{"Name":"sunshine","Version":"2.1.0-5"}]})";
    }
    if (url.ends_with("dev.lizardbyte.app.Sunshine")) {
      return R"({"releases":[{"type":"stable","version":"2.1.0"},{"type":"development","version":"3.0.0"}]})";
    }
    return {};
  };
  EXPECT_EQ(updates::package_version("winget", false, feed), "2.10.0");
  EXPECT_EQ(updates::package_version("aur", false, feed), "2.1.0");
  EXPECT_EQ(updates::package_version("flathub", true, feed), "2.1.0");
}

/**
 * @brief Use the separate beta formula, archives and successful RPM builds only when requested.
 */
TEST(UpdateCheck, SelectsLizardBytePackageChannels) {
  const auto formula = [](std::string_view url) -> std::string {
    if (url.ends_with("sunshine.rb")) {
      return R"(tag:      "v1.0.0",)";
    }
    if (url.ends_with("sunshine-beta.rb")) {
      return R"(tag: "v2.0.0",)";
    }
    return {};
  };
  EXPECT_EQ(updates::package_version("homebrew", false, formula), "v1.0.0");
  EXPECT_EQ(updates::package_version("homebrew", true, formula), "v2.0.0");

  const auto feed = [](std::string_view url) -> std::string {
    if (url.ends_with("/stable")) {
      return R"({"assets":[{"state":"uploaded","name":"sunshine-1.0.0-1-x86_64.pkg.tar.zst"},{"state":"uploaded","name":"sunshine-1.0.0-1-aarch64.pkg.tar.zst"}]})";
    }
    if (url.ends_with("/beta")) {
      return R"({"assets":[{"state":"uploaded","name":"sunshine-git-2.0.0-1-x86_64.pkg.tar.zst"},{"state":"uploaded","name":"sunshine-git-2.0.0-1-aarch64.pkg.tar.zst"}]})";
    }
    if (url.contains("projectname=stable")) {
      return R"({"items":[{"state":"failed","source_package":{"name":"Sunshine","version":"3.0.0-1"}},{"state":"succeeded","source_package":{"name":"Sunshine","version":"1.0.0-1"}}]})";
    }
    if (url.contains("projectname=beta")) {
      return R"({"items":[{"state":"succeeded","source_package":{"name":"Sunshine","version":"2.0.0-1"}}]})";
    }
    return {};
  };
  for (const auto *source : {"pacman", "copr"}) {
    EXPECT_EQ(updates::package_version(source, false, feed), "1.0.0");
    EXPECT_EQ(updates::package_version(source, true, feed), "2.0.0");
  }
}

/**
 * @brief Keep the selected Cloudsmith channel, distribution release and CPU architecture together.
 */
TEST(UpdateCheck, SelectsPublishedCloudsmithPackagesForTheBuild) {
  const auto packages = [](std::string_view url) {
    EXPECT_TRUE(url.starts_with("https://api.cloudsmith.io/v1/packages/lizardbyte/"));
    EXPECT_TRUE(url.contains("distribution%3Aubuntu/noble%20architecture%3Aamd64"));
    if (url.contains("/stable/")) {
      return R"([
        {"name":"sunshine","is_sync_completed":true,"is_downloadable":true,"distro":{"slug":"ubuntu"},"distro_version":{"slug":"noble"},"architectures":[{"name":"amd64"}],"version":"1.10.0-1+ubuntu24.04"},
        {"name":"sunshine","is_sync_completed":true,"is_downloadable":true,"distro":{"slug":"ubuntu"},"distro_version":{"slug":"noble"},"architectures":[{"name":"amd64"}],"version":"1.9.0-1+ubuntu24.04"}
      ])";
    }
    EXPECT_TRUE(url.contains("/beta/"));
    return R"([{"name":"sunshine","is_sync_completed":true,"is_downloadable":true,"distro":{"slug":"ubuntu"},"distro_version":{"slug":"noble"},"architectures":[{"name":"amd64"}],"version":"2.0.0-1+ubuntu24.04"}])";
  };
  constexpr auto target = "ubuntu/noble/amd64";
  EXPECT_EQ(updates::package_version("cloudsmith", false, packages, target), "1.10.0");
  EXPECT_EQ(updates::package_version("cloudsmith", true, packages, target), "2.0.0");
  const auto feed = [](const char *) {
    return R"([
      null, {}, {"name":"other"},
      {"name":"sunshine","is_sync_completed":false,"is_downloadable":true,"distro":{"slug":"alpine"},"distro_version":{"slug":"v3.24"},"architectures":[{"name":"aarch64"}],"version":"9.0.0-r0"},
      {"name":"sunshine","is_sync_completed":true,"is_downloadable":false,"distro":{"slug":"alpine"},"distro_version":{"slug":"v3.24"},"architectures":[{"name":"aarch64"}],"version":"8.0.0-r0"},
      {"name":"sunshine","is_sync_completed":true,"is_downloadable":true,"architectures":null},
      {"name":"sunshine","is_sync_completed":true,"is_downloadable":true,"distro":{"slug":"alpine"},"distro_version":{"slug":"v3.24"},"architectures":[{"name":"aarch64"}],"version":"3.1.2-r0"},
      {"name":"Sunshine","is_sync_completed":true,"is_downloadable":true,"distro":{"slug":"fedora"},"distro_version":{"slug":"44"},"architectures":[{"name":"x86_64"}],"version":"4.1.2-1.fc44"}
    ])";
  };
  EXPECT_EQ(updates::package_version("cloudsmith", false, feed, "alpine/v3.24/aarch64"), "3.1.2");
  EXPECT_EQ(updates::package_version("cloudsmith", false, feed, "fedora/44/x86_64"), "4.1.2");
  EXPECT_TRUE(updates::package_version("cloudsmith", false, feed, "fedora/43/x86_64").empty());
  EXPECT_TRUE(updates::package_version("cloudsmith", false, feed, "fedora/44/aarch64").empty());
  EXPECT_TRUE(updates::package_version("cloudsmith", false, feed, "opensuse/44/x86_64").empty());
}

/**
 * @brief Do not accept invalid package responses or turn an unknown preset into an arbitrary request.
 */
TEST(UpdateCheck, RejectsInvalidPackageFeeds) {
  for (const auto *source : {"homebrew", "winget", "pacman", "flathub", "aur", "copr"}) {
    for (const auto *response : {"", "tag: \"not a release\"", "null", "[null,{}]", R"({"assets":{},"items":true,"results":[{"Name":"sunshine","Version":42}],"releases":0})"}) {
      EXPECT_TRUE(updates::package_version(source, false, [response](const char *) {
                    return response;
                  }).empty());
    }
  }
  const auto unexpected = [](const char *) {
    ADD_FAILURE() << "Unknown presets must not trigger a request";
    return std::string {};
  };
  EXPECT_TRUE(updates::package_version("unknown", false, unexpected).empty());
  EXPECT_TRUE(updates::package_version("cloudsmith", false, unexpected).empty());
}

/**
 * @brief A custom checker must exit successfully and provide a short result.
 */
TEST(UpdateCheck, ReadsCustomCheckerOutputAndHonorsCancellation) {
#ifdef _WIN32
  const std::string echo = "cmd.exe /d /c echo ";
  constexpr auto fail = "cmd.exe /d /c exit 2";
#else
  const std::string echo = "/bin/echo ";
  constexpr auto fail = "/bin/false";
#endif
  EXPECT_TRUE(updates::custom_version("", false, {}).empty());
  EXPECT_EQ(updates::custom_version(echo + "v2026.101.10", false, {}), "v2026.101.10");
  EXPECT_EQ(updates::custom_version(echo + "2026.101.11", true, {}), "2026.101.11");
  EXPECT_TRUE(updates::custom_version(echo + std::string(80, '9'), false, {}).empty());
  EXPECT_TRUE(updates::custom_version(fail, false, {}).empty());
  std::stop_source shutdown;
  shutdown.request_stop();
  EXPECT_TRUE(updates::custom_version(echo + "2026.101.12", false, shutdown.get_token()).empty());
}

#ifdef _WIN32
/**
 * @brief The probe receives private arguments while launch logs retain only the process ID.
 */
TEST(UpdateCheck, RedactsWindowsProbeArguments) {
  using sink_t = boost::log::sinks::synchronous_sink<boost::log::sinks::text_ostream_backend>;
  const auto sink = boost::make_shared<sink_t>();
  const auto output = boost::make_shared<std::ostringstream>();
  sink->locked_backend()->add_stream(output);
  boost::log::core::get()->add_sink(sink);
  const auto cleanup = util::fail_guard([&sink]() {
    boost::log::core::get()->remove_sink(sink);
  });

  EXPECT_EQ(updates::custom_version("cmd.exe /d /c echo private-probe-marker", false, {}), "private-probe-marker");
  EXPECT_TRUE(output->str().contains("[redacted] running with PID"));
  EXPECT_FALSE(output->str().contains("private-probe-marker"));
}

/**
 * @brief Concurrent probes and application launches must restore Sunshine's process search path.
 */
TEST(UpdateCheck, PreservesPathAcrossConcurrentLaunches) {
  const auto search_path = []() {
    std::wstring path(GetEnvironmentVariableW(L"PATH", nullptr, 0), L'\0');
    path.resize(GetEnvironmentVariableW(L"PATH", path.data(), static_cast<DWORD>(path.size())));
    return path;
  };
  const auto original = search_path();
  ASSERT_FALSE(original.empty());
  const boost::process::v1::environment env = boost::this_process::environment();
  std::string version;
  std::jthread probe([&version]() {
    version = updates::custom_version("cmd.exe /d /c echo 1.2.3", false, {});
  });
  std::error_code ec;
  auto app = platf::run_command("cmd.exe /d /c exit 0", ".", env, nullptr, ec, {.inherit_job = true});
  ASSERT_FALSE(ec) << ec.message();
  app.wait();
  EXPECT_EQ(app.exit_code(), 0);
  probe.join();
  EXPECT_EQ(version, "1.2.3");
  EXPECT_TRUE(search_path() == original);
}

/**
 * @brief A probe must inherit the selected channel and complete even when no bytes are written.
 */
TEST(UpdateCheck, CapturesTheWindowsProbeChannelAndEmptyOutput) {
  constexpr auto channel = "cmd.exe /d /c echo %SUNSHINE_UPDATE_CHANNEL%";
  EXPECT_EQ(updates::custom_version(channel, false, {}), "stable");
  EXPECT_EQ(updates::custom_version(channel, true, {}), "beta");
  EXPECT_TRUE(updates::custom_version("cmd.exe /d /c exit 0", false, {}).empty());
}
#else
/**
 * @brief Stream polling must not turn a failed probe with plausible output into an upgrade.
 */
TEST(UpdateCheck, RetainsProbeExitStatusWhileReapingChildren) {
  proc::proc_t process {};
  auto probe = std::async(std::launch::async, []() {
    return updates::custom_version(R"(/bin/sh -c "echo v2026.101.10; exit 2")", false, {});
  });
  while (probe.wait_for(1ms) != std::future_status::ready) {
    process.running();
  }

  updates::monitor_t monitor;
  const auto result = monitor.evaluate("2026.101.9", stable, std::nullopt, probe.get());
  EXPECT_EQ(result.status, status_e::failed);
  EXPECT_TRUE(monitor.take_action(result, "upgrade", false).empty());
}
#endif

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
  const auto restore = util::fail_guard([original = config::sunshine.updates]() {
    config::sunshine.updates = original;
  });
  config::sunshine.updates = {};
  config::sunshine.updates.source = config::sunshine.updates.source == "github" ? "homebrew" : "github";
  config::sunshine.updates.command = "notify";
  EXPECT_FALSE(updates::start(nullptr).joinable());
  EXPECT_TRUE(updates::start([](const updates::result_t &) {
              }).joinable());
  config::sunshine.updates.interval = 24;
  EXPECT_FALSE(updates::start(nullptr).joinable());
  config::sunshine.updates.command_enabled = true;
  EXPECT_TRUE(updates::start(nullptr).joinable());
  config::sunshine.updates.command.clear();
  EXPECT_FALSE(updates::start(nullptr).joinable());
}
