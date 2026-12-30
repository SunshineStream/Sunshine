/**
 * @file src/system_tray.h
 * @brief Declarations for the system tray icon and notification system.
 */
#pragma once

// standard includes
#include <memory>
#include <string>
#include <string_view>

namespace updates {
  struct result_t;
}

namespace safe {
  template<class T>
  class event_t;
}

#if defined(_WIN32) || defined(__APPLE__)
namespace lvh {
  struct LicenseStatus;
}
#endif

/**
 * @brief Handles the system tray icon and notification system.
 */
namespace system_tray {
  /**
   * @brief Display a release check result, deferring the latest notice until tray initialization.
   * @param result Result from the update worker.
   */
  void show_update_result(const updates::result_t &result);

  /**
   * @brief Callback for opening the UI from the system tray.
   * @param item The tray menu item.
   */
  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for opening GitHub Sponsors from the system tray.
   * @param item The tray menu item.
   */
  void tray_donate_github_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for opening Patreon from the system tray.
   * @param item The tray menu item.
   */
  void tray_donate_patreon_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for opening PayPal donation from the system tray.
   * @param item The tray menu item.
   */
  void tray_donate_paypal_cb([[maybe_unused]] struct tray_menu *item);

#if defined(_WIN32) || defined(__APPLE__)
  /**
   * @brief Callback for opening Virtual HID Broker license settings in the Web UI.
   * @param item The tray menu item.
   */
  void tray_virtualhid_license_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for opening the latest Virtual HID Broker release.
   * @param item The tray menu item.
   */
  void tray_virtualhid_download_cb([[maybe_unused]] struct tray_menu *item);
#endif

  /**
   * @brief Callback for resetting display device configuration.
   * @param item The tray menu item.
   */
  void tray_reset_display_device_config_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for restarting Sunshine from the system tray.
   * @param item The tray menu item.
   */
  void tray_restart_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Callback for exiting Sunshine from the system tray.
   * @param item The tray menu item.
   */
  void tray_quit_cb([[maybe_unused]] struct tray_menu *item);

  /**
   * @brief Initializes the system tray without starting a loop.
   * @return 0 if initialization was successful, non-zero otherwise.
   */
  int init_tray();

  /**
   * @brief Processes a single tray event iteration.
   * @return 0 if processing was successful, non-zero otherwise.
   */
  int process_tray_events();

  /**
   * @brief Process tray events until exit and notify the application's workers.
   *
   * If tray initialization failed, wait for the application's shutdown event instead
   * of stopping its workers. An initialized tray still requests shutdown when its loop exits.
   *
   * @param shutdown_event Event used to stop Sunshine's server threads.
   */
  void run_tray_until_exit(const std::shared_ptr<safe::event_t<bool>> &shutdown_event);

  /**
   * @brief Exit the system tray.
   * @return 0 after exiting the system tray.
   */
  int end_tray();

  /**
   * @brief Set the playing tray icon and name the current app in the notification and tooltip.
   *
   * @param app_name Name of the app whose stream started.
   */
  void update_tray_playing(std::string app_name);

  /**
   * @brief Set the paused tray icon and name the current app in the notification and tooltip.
   *
   * @param app_name Name of the app that remains running after streaming pauses.
   */
  void update_tray_pausing(std::string app_name);

  /**
   * @brief Restore the default tray icon and notify that the current app stopped.
   *
   * @param app_name Name of the app that stopped.
   */
  void update_tray_stopped(std::string app_name);

  /**
   * @brief Spawns a notification for PIN Pairing. Clicking it opens the PIN Web UI Page
   */
  void update_tray_require_pin();

#if defined(_WIN32) || defined(__APPLE__)
  /**
   * @brief Update the Virtual HID Broker license submenu and optional notification.
   *
   * @param license Latest machine license details.
   * @param notify_if_unlicensed Whether to notify the user when the broker needs a license.
   */
  void update_tray_virtualhid_license(const lvh::LicenseStatus &license, bool notify_if_unlicensed);

  /**
   * @brief Query the Virtual HID Broker license and prepare the startup tray state.
   */
  void prepare_tray_virtualhid_license();

  /**
   * @brief Show an update notification for an unsupported Virtual HID Broker.
   *
   * Preserve existing notifications when the controller switch is off, the selected backend does not
   * use the broker, or the broker is absent or supported.
   *
   * @param installed Whether the broker is installed.
   * @param version Installed broker version.
   * @param version_compatible Whether Sunshine supports the installed version.
   * @param supported_versions User-visible supported version range.
   */
  void update_tray_virtualhid_driver(
    bool installed,
    std::string_view version,
    bool version_compatible,
    std::string_view supported_versions
  );

  /**
   * @brief Query the Virtual HID Broker version and prepare its startup notification.
   */
  void prepare_tray_virtualhid_driver();
#endif

  /**
   * @brief Initializes and runs the system tray in a separate thread.
   * @return 0 if initialization was successful, non-zero otherwise.
   */
  int init_tray_threaded();

#ifdef SUNSHINE_TESTS
  /**
   * @brief Get the tray data used by the system tray implementation.
   *
   * @return Read-only tray data for unit-test assertions.
   */
  const struct tray &tray_data_for_testing();

  /**
   * @brief Check whether the system tray is initialized.
   *
   * @return true if the system tray is initialized; otherwise, false.
   */
  bool tray_initialized_for_testing();

  /**
   * @brief Restore the persistent tray data to its initial state between tests.
   */
  void reset_tray_data_for_testing();

  /**
   * @brief Resolve a tray resource path using the production platform logic.
   *
   * @param relative_path Resource path relative to the executable or application bundle.
   * @return Stable resource path used by the tray backend.
   */
  const char *resource_path_for_testing(const char *relative_path);

  /**
   * @brief Resolve all tray icon paths using the production platform logic.
   */
  void resolve_tray_icon_paths_for_testing();
#endif
}  // namespace system_tray
