/**
 * @file src/updates.h
 * @brief Background and tray-initiated Sunshine release checks.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace updates {
  /**
   * @brief A release check outcome for this Sunshine process.
   */
  enum class status_e {
    failed,  ///< Release information or the local version could not be read.
    current,  ///< No eligible update exists.
    available,  ///< First observation of a newer release.
    reported,  ///< The update has already been announced.
  };

  /**
   * @brief Keep the release tag alongside the decision to notify.
   */
  struct result_t {
    status_e status;  ///< Outcome of the check.
    std::string tag;  ///< Validated release tag available from the selected source.
    std::string upstream {};  ///< Newly observed GitHub release ahead of the selected package.
  };

  /**
   * @brief Fixed metadata endpoint and optional JSON array for a package source.
   */
  struct package_feed_t {
    std::string url;  ///< HTTPS endpoint, or empty for an unavailable preset.
    const char *list;  ///< JSON array key, or nullptr for a top-level response.
  };

  /**
   * @brief Select a package feed without making any requests.
   * @param source Package preset.
   * @param preview Whether to prefer a separate beta feed.
   * @param target Cloudsmith distro/release/architecture from the package build.
   * @return Endpoint and response layout for the selected channel.
   */
  package_feed_t package_feed(std::string_view source, bool preview, std::string_view target);

  /**
   * @brief Extract the newest eligible release from a package feed.
   * @param source Package preset.
   * @param preview Whether to include beta releases.
   * @param list Optional JSON array key.
   * @param body Raw package metadata.
   * @param target Expected Cloudsmith distro/release/architecture.
   * @return Version text, or an empty string when metadata is unavailable or invalid.
   */
  std::string parse_package_version(std::string_view source, bool preview, const char *list, std::string_view body, std::string_view target);

  /**
   * @brief Find the newest version published by a package source.
   * @param source Package preset from update_source.
   * @param preview Select the beta feed when available.
   * @param fetch Fetch a response body, or return an empty string on failure.
   * @param target Cloudsmith distro/release/architecture, empty on other packages.
   * @return Version text or an empty string if the feed cannot be read.
   */
  std::string package_version(std::string_view source, bool preview, const auto &fetch, std::string_view target = {}) {
    const auto feed = package_feed(source, preview, target);
    if (feed.url.empty()) {
      return {};
    }
    return parse_package_version(source, preview, feed.list, fetch(feed.url.c_str()), target);
  }

  /**
   * @brief Run a trusted version probe with a bounded wait and read its output for validation.
   * @param command Configured executable and arguments.
   * @param preview Request the beta channel instead of stable.
   * @param stop Cancellation token to interrupt the probe on shutdown.
   * @return Candidate version text or an empty string on failure.
   */
  std::string custom_version(const std::string &command, bool preview, std::stop_token stop);

  /**
   * @brief Serialize tray requests and scheduled checks within one session.
   */
  class monitor_t {
  public:
    /**
     * @brief Wake the worker without blocking the tray on network I/O.
     */
    void request();

    /**
     * @brief Wait for a request, a timer or shutdown.
     * @param stop Worker cancellation token.
     * @param delay Time to wait, or zero to wait for manual requests only.
     * @return True for a manual request, false for a timeout or shutdown.
     */
    bool wait(std::stop_token stop, std::chrono::milliseconds delay);

    /**
     * @brief Select a release and remember the newest version announced by the worker.
     * @param installed Running Sunshine version.
     * @param stable GitHub latest stable release response.
     * @param releases Optional releases response when pre-release notifications are enabled.
     * @param package Published version, empty on lookup failure or absent for direct GitHub checks.
     * @return Decision for this check. Only the worker calls this method.
     */
    result_t evaluate(std::string_view installed, std::string_view stable, std::optional<std::string_view> releases = std::nullopt, std::optional<std::string_view> package = std::nullopt);

    /**
     * @brief Claim a command once per release, independently of tray notifications.
     * @param result Latest check from this worker.
     * @param command Enabled command with an optional {tag} placeholder.
     * @param streaming Whether a streaming session is active at launch time.
     * @return Command for the latest available release, or empty if no action should run now.
     */
    [[nodiscard]] std::string take_action(const result_t &result, std::string command, bool streaming);

  private:
    std::mutex mutex;  ///< Guards the pending request.
    std::condition_variable wake;  ///< Interruptible timer for manual requests and shutdown.
    bool pending = false;  ///< Coalesce repeated clicks before a check starts.
    std::array<unsigned, 3> announced_upstream {};  ///< Newest upstream release reported before package publication.
    std::array<unsigned, 3> attempted {};  ///< Highest release claimed for an update command.
    std::array<unsigned, 3> announced {};  ///< Highest version announced during this session.
  };

  /**
   * @brief Request an immediate check from the tray.
   */
  void request_check();

  using notification_cb_t = std::function<void(const result_t &)>;  ///< Deliver a check result to the tray.

  /**
   * @brief Start the session worker for the tray or an enabled background action.
   * @param notify Tray callback or nullptr when the tray is unavailable.
   * @return Worker owned by the main thread until shutdown.
   */
  std::jthread start(notification_cb_t notify);
}  // namespace updates
