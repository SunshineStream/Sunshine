/**
 * @file src/display_device.h
 * @brief Declarations for display device handling.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// lib includes
#include <display_device/display_power_interface.h>
#include <display_device/types.h>

// forward declarations
namespace platf {
  class deinit_t;
}

namespace config {
  struct video_t;
}

namespace rtsp_stream {
  struct launch_session_t;
}

namespace virtual_display::driver {
  class DisplayBackend;
}

namespace display_device {
  /**
   * @brief Initialize the implementation and perform the initial state recovery (if needed).
   * @param persistence_filepath File location for reading/saving persistent state.
   * @param video_config User's video related configuration.
   * @returns A deinit_t instance that performs cleanup when destroyed.
   *
   * @examples
   * const config::video_t &video_config { config::video };
   * const auto init_guard { init("/my/persistence/file.state", video_config) };
   * @examples_end
   */
  [[nodiscard]] std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config);

  /**
   * @brief Map the output name to a specific display.
   * @param output_name The user-configurable output name.
   * @returns Mapped display name or empty string if the output name could not be mapped.
   *
   * @examples
   * const auto mapped_name_config { map_output_name(config::video.output_name) };
   * const auto mapped_name_custom { map_output_name("{some-device-id}") };
   * @examples_end
   */
  [[nodiscard]] std::string map_output_name(const std::string &output_name);

  /**
   * @brief Ask the platform to wake displays before detection or capture.
   * @param display_name Platform capture selector.
   * @param timeout Maximum time to wait for platform-specific wake detection.
   * @returns True if the display was already available or the wake request succeeded.
   */
  [[nodiscard]] bool wake_display(const std::string &display_name, std::chrono::milliseconds timeout);

  /**
   * @brief Keep displays awake until the returned guard is destroyed.
   * @param reason Short human-readable reason for the power assertion.
   * @returns A guard owning the platform assertion, or nullptr if unsupported or unavailable.
   */
  [[nodiscard]] std::unique_ptr<DisplayPowerGuardInterface> keep_display_awake(const std::string &reason);

  /**
   * @brief Configure the display device based on the user configuration and the session information.
   * @note This is a convenience method for calling similar method of a different signature.
   *
   * @param video_config User's video related configuration.
   * @param session Session information.
   *
   * @examples
   * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
   * const config::video_t &video_config { config::video };
   *
   * configure_display(video_config, *launch_session);
   * @examples_end
   */
  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session);

  /**
   * @brief Create the virtual display for a stream, or keep the one already up, if the configuration asks for one.
   *
   * Call before configure_display() and before probing encoders: while the virtual display is up, it is the
   * display Sunshine captures (map_output_name() returns it), and display device configuration is skipped.
   * revert_configuration() removes it. When the configuration asks for a virtual display and the platform has no
   * backend, or the backend isn't available, this fails rather than let the stream show a physical display.
   *
   * Waits for the display for at most 15 seconds. After that it fails, and a display that comes up later is
   * released; until then, later calls fail with a message to try again.
   *
   * Sunshine holds one DisplayLease. A launch or resume at the mode already up keeps the display; at another mode,
   * the lease's change_mode changes or replaces it. A failed mode change can leave the lease without a display; the next launch or resume creates it again.
   *
   * @param video_config User's video related configuration.
   * @param session Session information; the display is created at its width, height and frame rate.
   * @return An empty optional on success or when no virtual display is wanted, else a message for the client.
   */
  [[nodiscard]] std::optional<std::string> prepare_virtual_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session);

  /**
   * @brief What prepare_stream_display() did.
   */
  struct stream_display_t {
    std::optional<std::string> error;  ///< Why the stream can't start, for the client; empty when the displays are ready.
    bool changed_virtual_display;  ///< Whether the call created, changed, replaced or lost the virtual display.
  };

  /**
   * @brief Get the displays ready for a launch or resume that no stream is using yet.
   *
   * Prepares the virtual display, configures the display and probes the encoders, in that order. If a step fails
   * after the virtual display was created, changed, replaced or lost, the display configuration is reverted, which releases
   * the virtual display; a display left as it was stays up for the next attempt.
   *
   * @param video_config User's video related configuration.
   * @param session Session information.
   * @param probe_encoders Probes the encoders on the prepared display; returns nonzero on failure.
   * @return The error, if any, and whether the virtual display changed, so a caller can undo it if the attempt is
   *         abandoned later.
   */
  [[nodiscard]] stream_display_t prepare_stream_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, const std::function<int()> &probe_encoders);

  /**
   * @brief Get the virtual display's capture selector, if one is up.
   * @return The selector, or an empty optional.
   */
  [[nodiscard]] std::optional<std::string> virtual_display_name();

  /**
   * @brief Check whether the stream's virtual display is gone while Sunshine still holds it, e.g. because macOS
   *        or another app disabled it. Capture must stop instead of falling back to another display.
   * @return True if a virtual display is held but no longer up.
   */
  [[nodiscard]] bool virtual_display_lost();

  /**
   * @brief Check whether a virtual display is waiting until it's safe to remove it (the session is locked or
   *        the displays are asleep). Nothing may wake the displays meanwhile.
   * @return True while its removal is pending.
   */
  [[nodiscard]] bool virtual_display_removal_pending();

  /**
   * @brief Environment for app commands describing the virtual display, if one is up.
   *
   * SUNSHINE_VIRTUAL_DISPLAY_ID is its display id on macOS, its output name on Linux. On macOS,
   * SUNSHINE_VIRTUAL_DISPLAY_INDEX is its index with the main display first and the other displays in CoreGraphics'
   * order, which is how Wine numbers monitors.
   *
   * @return Variable names and values; empty without a virtual display.
   */
  [[nodiscard]] std::vector<std::pair<std::string, std::string>> virtual_display_environment();

  /**
   * @brief Configure the display device using the provided configuration.
   *
   * In some cases configuring display can fail due to transient issues and
   * we will keep trying every 5 seconds, even if the stream has already started as there was
   * no possibility to apply settings before the stream start.
   *
   * Therefore, there is no return value as we still want to continue with the stream, so that
   * the users can do something about it once they are connected. Otherwise, we might
   * prevent users from logging in at all if we keep failing to apply configuration.
   *
   * @param config Configuration for the display.
   *
   * @examples
   * const SingleDisplayConfiguration valid_config { };
   * configure_display(valid_config);
   * @examples_end
   */
  void configure_display(const SingleDisplayConfiguration &config);

  /**
   * @brief Revert the display configuration and restore the previous state.
   *
   * In case the state could not be restored, by default it will be retried again in 5 seconds
   * (repeating indefinitely until success or until persistence is reset).
   * A recovery that still has settings saved for an unavailable display also keeps retrying
   * until that display returns and those settings are restored.
   *
   * @examples
   * revert_configuration();
   * @examples_end
   */
  void revert_configuration();

  /**
   * @brief Reset persisted display state and the captured initial state.
   *
   * This is normally used to get out of the "broken" state where the algorithm wants
   * to restore the initial display state, but it is no longer possible.
   *
   * This could happen if the display is no longer available or the hardware was changed
   * and the device ids no longer match.
   *
   * The user then accepts that Sunshine is not able to restore the state and "agrees" to
   * do it manually.
   *
   * @return True if persistence was reset, false otherwise.
   * @note Whether the function succeeds or fails, any of the scheduled "retries" from
   *       other methods will be stopped to not interfere with the user actions.
   *
   * @examples
   * const auto result = reset_persistence();
   * @examples_end
   */
  [[nodiscard]] bool reset_persistence();

  /**
   * @brief Enumerate the available devices.
   * @return A list of devices.
   *
   * @examples
   * const auto devices = enumerate_devices();
   * @examples_end
   */
  [[nodiscard]] EnumeratedDeviceList enumerate_devices();

  /**
   * @brief Remember the output names found by a capture backend without a display settings manager.
   * @param names Output selectors from the latest capture probe.
   */
  void set_capture_outputs(const std::vector<std::string> &names);

  /**
   * @brief List output_name suggestions without starting capture or changing display settings.
   * @return Configuration values mapped to labels for the Web UI.
   */
  [[nodiscard]] std::map<std::string, std::string, std::less<>> output_options();

  /**
   * @brief A tag structure indicating that configuration parsing has failed.
   */
  struct failed_to_parse_tag_t {};

  /**
   * @brief A tag structure indicating that configuration is disabled.
   */
  struct configuration_disabled_tag_t {};

  /**
   * @brief Parse the user configuration and the session information.
   * @param video_config User's video related configuration.
   * @param session Session information.
   * @return Parsed single display configuration or
   *         a tag indicating that the parsing has failed or
   *         a tag indicating that the user does not want to perform any configuration.
   *
   * @examples
   * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
   * const config::video_t &video_config { config::video };
   *
   * const auto config { parse_configuration(video_config, *launch_session) };
   * if (const auto *parsed_config { std::get_if<SingleDisplayConfiguration>(&result) }; parsed_config) {
   *    configure_display(*config);
   * }
   * @examples_end
   */
  [[nodiscard]] std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session);

#ifdef SUNSHINE_TESTS
  class SettingsManagerInterface;
  class SettingsPersistenceInterface;
  /**
   * @brief Replace the virtual display backend, dropping any display it holds.
   * @param backend Used by later virtual display calls, e.g. a virtual_display::driver::FakeDisplayBackend;
   *        nullptr acts as a platform without a backend.
   */
  void test_install_display_backend(std::shared_ptr<virtual_display::driver::DisplayBackend> backend);

  /**
   * @brief Change how long a launch or resume waits for the virtual display. test_install_display_backend() resets it.
   * @param timeout The deadline.
   */
  void test_set_virtual_display_setup_timeout(std::chrono::milliseconds timeout);

  /**
   * @brief Wait until no acquire or change_mode is running for a launch or resume that gave up on it.
   */
  void test_wait_for_virtual_display_setup();

  /**
   * @brief Create in-memory persistence that records whether settings are still stored.
   * @return Persistence object observed by the revert retry loop.
   */
  [[nodiscard]] std::shared_ptr<SettingsPersistenceInterface> test_make_watched_persistence();

  /**
   * @brief Install a settings manager and the persistence object the revert loop watches.
   * @param manager Settings manager used by later revert calls.
   * @param persistence Persistence object returned by `test_make_watched_persistence()`.
   */
  void test_install_settings_manager(std::unique_ptr<SettingsManagerInterface> manager, const std::shared_ptr<SettingsPersistenceInterface> &persistence);

  /**
   * @brief Override how long the revert loop waits between device checks.
   * @param interval Delay between attempts. Must be greater than zero.
   */
  void test_set_retry_interval(std::chrono::milliseconds interval);

  /**
   * @brief Report whether another revert attempt is still scheduled.
   * @return True when the revert scheduler will run again.
   */
  [[nodiscard]] bool test_revert_retry_is_scheduled();

  /**
   * @brief Stop the revert scheduler and drop the test settings manager.
   */
  void test_reset_display_device();
#endif
}  // namespace display_device
