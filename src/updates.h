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
    std::string tag;  ///< Validated GitHub release tag, if newer.
  };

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
     * @return Decision for this check. Only the worker calls this method.
     */
    result_t evaluate(std::string_view installed, std::string_view stable, std::optional<std::string_view> releases = std::nullopt);

  private:
    std::mutex mutex;  ///< Guards the pending request.
    std::condition_variable wake;  ///< Interruptible timer for manual requests and shutdown.
    bool pending = false;  ///< Coalesce repeated clicks before a check starts.
    std::array<unsigned, 3> announced {};  ///< Highest version announced during this session.
  };

  /**
   * @brief Request an immediate check from the tray.
   */
  void request_check();

  using notification_cb_t = std::function<void(const result_t &)>;  ///< Deliver a check result to the tray.

  /**
   * @brief Start the session worker if it has a notification destination.
   * @param notify Tray callback or nullptr when the tray is unavailable.
   * @return Worker owned by the main thread until shutdown.
   */
  std::jthread start(notification_cb_t notify);
}  // namespace updates
