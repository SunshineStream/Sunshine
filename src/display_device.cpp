/**
 * @file src/display_device.cpp
 * @brief Definitions for display device handling.
 */
// header include
#include "display_device.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <format>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <display_device/audio_context_interface.h>
#include <display_device/file_settings_persistence.h>
#include <display_device/json.h>
#include <display_device/retry_scheduler.h>
#include <display_device/settings_manager_interface.h>
#include <virtual_display/driver/display_backend.h>

// local includes
#include "audio.h"
#include "platform/common.h"
#include "rtsp.h"

// platform-specific includes
#ifdef _WIN32
  #include <display_device/windows/settings_manager.h>
  #include <display_device/windows/win_api_layer.h>
  #include <display_device/windows/win_display_device.h>
#endif

#ifdef __APPLE__
  #include "platform/macos/virtual_display.h"

  #include <display_device/macos/display_power.h>
  #include <display_device/macos/mac_api_layer.h>
  #include <display_device/macos/mac_display_device.h>
  #include <display_device/macos/settings_manager.h>
#endif

namespace display_device {
  namespace {
    constexpr std::chrono::milliseconds DEFAULT_RETRY_INTERVAL {5000};

    /**
     * @brief Persistence wrapper that remembers whether a settings record is still stored.
     *
     * `revertSettings()` returns success both when the original layout is fully restored and when an
     * unplugged display's settings are intentionally kept. The kept record is the library's signal that
     * another revert is still required: a store leaves the record in place, and a clear removes it.
     */
    class watched_settings_persistence_t: public SettingsPersistenceInterface {
    public:
      /**
       * @brief Wrap a persistence implementation and adopt its current contents.
       * @param inner Persistence implementation that reads and writes the record.
       */
      explicit watched_settings_persistence_t(std::shared_ptr<SettingsPersistenceInterface> inner):
          inner {std::move(inner)} {
        if (const auto loaded {this->inner->load()}; loaded && !loaded->empty()) {
          pending_restores = true;
        }
      }

      /**
       * @copydoc SettingsPersistenceInterface::store
       */
      [[nodiscard]] bool store(const std::vector<std::uint8_t> &data) override {
        if (!inner->store(data)) {
          return false;
        }

        pending_restores = !data.empty();
        return true;
      }

      /**
       * @copydoc SettingsPersistenceInterface::load
       */
      [[nodiscard]] std::optional<std::vector<std::uint8_t>> load() const override {
        return inner->load();
      }

      /**
       * @copydoc SettingsPersistenceInterface::clear
       */
      [[nodiscard]] bool clear() override {
        if (!inner->clear()) {
          return false;
        }

        pending_restores = false;
        return true;
      }

      /**
       * @brief Report whether a settings record is still stored.
       * @return True when a previous store has not been cleared.
       */
      [[nodiscard]] bool has_pending_restores() const {
        return pending_restores;
      }

    private:
      std::shared_ptr<SettingsPersistenceInterface> inner;  ///< Persistence implementation that owns the stored bytes.
      bool pending_restores {false};  ///< True while a non-empty settings record is stored.
    };

    /**
     * @brief A global for the settings manager interface and other settings whose lifetime is managed by `display_device::init(...)`.
     */
    struct {
      std::mutex mutex {};
      std::chrono::milliseconds config_revert_delay {0};
      std::vector<std::string> capture_outputs;  ///< Last output names from a backend without a settings manager.
      std::unique_ptr<RetryScheduler<SettingsManagerInterface>> sm_instance {nullptr};
      std::shared_ptr<watched_settings_persistence_t> persistence_watch {};  ///< Observes whether revert left settings stored.
#ifdef SUNSHINE_TESTS
      std::optional<std::chrono::milliseconds> test_retry_interval {};  ///< Override for the revert retry delay.
#endif
    } DD_DATA;

    namespace vdd = virtual_display::driver;

    /**
     * @brief Stable identity for Sunshine's display, so the OS remembers its arrangement from one stream to the next.
     */
    constexpr std::uint64_t VIRTUAL_DISPLAY_ID {0x53554E31};

    /**
     * @brief How long a launch or resume waits for the virtual display to come up before it gives up. Creating it
     *        normally takes a few seconds.
     */
    constexpr std::chrono::milliseconds VIRTUAL_DISPLAY_SETUP_TIMEOUT {15'000};

    /**
     * @brief An acquire or change_mode running on its own thread, so a launch or resume can stop waiting for it.
     */
    struct virtual_display_setup_t {
      bool done {false};  ///< The call returned.
      bool abandoned {false};  ///< The launch or resume stopped waiting, so what the call made is given back.
      vdd::BackendStatus status {vdd::BackendStatus::Failed};  ///< What the call returned.
      vdd::UnavailableReason reason {vdd::UnavailableReason::None};  ///< Why, for TemporarilyUnavailable.
      std::string detail {};  ///< Why it failed, for the log.
      std::shared_ptr<vdd::DisplayLease> acquired {};  ///< The lease an acquire returned, for the waiting caller.
    };

    /**
     * @brief A global for the virtual display. Separate from DD_DATA, since a display can take seconds to create and
     *        the capture path checks for it.
     */
    struct {
      std::mutex mutex {};
      std::shared_ptr<vdd::DisplayBackend> backend {};  ///< The platform's backend; nullptr where there is none.
      bool made {false};  ///< Whether getting the backend was tried.
      std::shared_ptr<vdd::DisplayLease> lease {};  ///< Sunshine's display, while it holds one. Shared with a setup in progress.
      std::shared_ptr<virtual_display_setup_t> setup {};  ///< The acquire or change_mode in progress, if any.
      std::condition_variable setup_done {};  ///< Notified when a setup returns.
      std::chrono::milliseconds setup_timeout {VIRTUAL_DISPLAY_SETUP_TIMEOUT};  ///< How long a launch or resume waits for the display.
    } VD_DATA;

    /**
     * @brief Whether the backend's diagnostics may be logged. Its lines arrive on the backend's own thread, possibly
     *        after the display device deinit; the mutex keeps a line from being logged while logging shuts down.
     */
    struct {
      std::mutex mutex {};
      bool enabled {true};  ///< Cleared by the display device deinit.
    } VD_LOG;

    /**
     * @brief Get the platform's backend, on first use. Call with VD_DATA.mutex held.
     * @return The backend, or nullptr where libvirtualdisplay has none.
     */
    vdd::DisplayBackend *display_backend_unlocked() {
      if (!VD_DATA.made) {
        VD_DATA.backend = vdd::make_display_backend({.diagnostics = [](const std::string &line) {
          std::lock_guard lock {VD_LOG.mutex};
          if (VD_LOG.enabled) {
            BOOST_LOG(info) << "Virtual display: " << line;
          }
        }});
        VD_DATA.made = true;
      }
      return VD_DATA.backend.get();
    }

    /**
     * @brief Give the virtual display back, if Sunshine holds one. The backend removes it, later if removing it isn't
     *        safe yet. KWin's backend waits up to two seconds for the removal.
     */
    void release_virtual_display() {
      std::lock_guard lock {VD_DATA.mutex};
      VD_DATA.lease.reset();
    }

    /**
     * @brief Describe a virtual display failure for the client.
     * @param status What the backend returned.
     * @param reason Why, for TemporarilyUnavailable.
     * @param session Session information, for the mode.
     * @return The message.
     */
    std::string virtual_display_message(const vdd::BackendStatus status, const vdd::UnavailableReason reason, const rtsp_stream::launch_session_t &session) {
#ifdef __APPLE__
      constexpr std::string_view host {"the Mac"};
#else
      constexpr std::string_view host {"the host"};
#endif
      if (status == vdd::BackendStatus::InvalidRequest) {
        return "The client's mode " + std::to_string(session.width) + 'x' + std::to_string(session.height) + '@' + std::to_string(session.fps) + " isn't supported by the virtual display.";
      }
      if (status == vdd::BackendStatus::TemporarilyUnavailable) {
        switch (reason) {
          case vdd::UnavailableReason::SessionLocked:
#ifdef __linux__
            // KWin's backend gives this reason for each session that it cannot use.
            return "Can't start the stream: the host is locked, or Sunshine can't connect to its KDE Plasma session. Sign in or unlock it. If it is unlocked, restart Sunshine in that session.";
#else
            return "Can't start the stream: " + std::string {host} + " is locked. Unlock it, then start the stream again.";
#endif
          case vdd::UnavailableReason::DisplaysAsleep:
            return "Can't start the stream: " + std::string {host} + "'s displays are asleep. Wake it, then start the stream again.";
          case vdd::UnavailableReason::Settling:
          case vdd::UnavailableReason::RemovalPending:
            return "Can't start the stream: the previous virtual display is still being removed. Try again in a few seconds.";
          case vdd::UnavailableReason::BackendBusy:
            return "Can't start the stream: " + std::string {host} + "'s display system is not responding. Try again in a few seconds.";
          case vdd::UnavailableReason::None:
            break;
        }
      }
      return "Can't start the stream: the virtual display couldn't be created.";
    }

    /**
     * @brief Log the display a lease holds, with the mode the OS put it at.
     * @param lease The lease.
     */
    void log_virtual_display(const vdd::DisplayLease &lease) {
      const auto display {lease.display()};
      BOOST_LOG(info) << "Streaming virtual display " << display.target.name << " at " << vdd::describe(display.mode)
                      << (display.active_mode && *display.active_mode != display.mode ? " (running at " + vdd::describe(*display.active_mode) + ')' : std::string {});
    }

    /**
     * @brief Helper class for capturing audio context when the API demands it.
     *
     * The capture is needed to be done in case some of the displays are going
     * to be deactivated before the stream starts. In this case the audio context
     * will be captured for this display and can be restored once it is turned back.
     */
    class sunshine_audio_context_t: public AudioContextInterface {
    public:
      [[nodiscard]] bool capture() override {
        return context_scheduler.execute([](auto &audio_context) {
          // Explicitly releasing the context first in case it was not release yet so that it can be potentially cleaned up.
          audio_context = boost::none;
          audio_context = audio_context_t {};

          // Always say that we have captured it successfully as otherwise the settings change procedure will be aborted.
          return true;
        });
      }

      [[nodiscard]] bool isCaptured() const override {
        return context_scheduler.execute([](const auto &audio_context) {
          if (audio_context) {
            // In case we still have context we need to check whether it was released or not.
            // If it was released we can pretend that we no longer have it as it will be immediately cleaned up in `capture` method before we acquire new context.
            return !audio_context->released;
          }

          return false;
        });
      }

      void release() override {
        context_scheduler.schedule([](auto &audio_context, auto &stop_token) {
          if (audio_context) {
            audio_context->released = true;

            const auto *audio_ctx_ptr = audio_context->audio_ctx_ref.get();
            if (audio_ctx_ptr && !audio::is_audio_ctx_sink_available(*audio_ctx_ptr) && audio_context->retry_counter > 0) {
              // It is possible that the audio sink is not immediately available after the display is turned on.
              // Therefore, we will hold on to the audio context a little longer, until it is either available
              // or we time out.
              --audio_context->retry_counter;
              return;
            }
          }

          audio_context = boost::none;
          stop_token.requestStop();
        },
                                   SchedulerOptions {.m_sleep_durations = {2s}});
      }

    private:
      struct audio_context_t {
        /**
         * @brief A reference to the audio context that will automatically extend the audio session.
         * @note It is auto-initialized here for convenience.
         */
        decltype(audio::get_audio_ctx_ref()) audio_ctx_ref {audio::get_audio_ctx_ref()};

        /**
         * @brief Will be set to true if the capture was released, but we still have to keep the context around, because the device is not available.
         */
        bool released {false};

        /**
         * @brief How many times to check if the audio sink is available before giving up.
         */
        int retry_counter {15};
      };

      RetryScheduler<boost::optional<audio_context_t>> context_scheduler {std::make_unique<boost::optional<audio_context_t>>(boost::none)};
    };

    /**
     * @brief Convert string to unsigned int.
     * @note For random reason there is std::stoi, but not std::stou...
     * @param value String to be converted
     * @return Parsed unsigned integer.
     */
    unsigned int stou(const std::string &value) {
      unsigned long result {std::stoul(value)};
      if (result > std::numeric_limits<unsigned int>::max()) {
        throw std::out_of_range("stou");
      }
      return (int) result;
    }

#ifdef __APPLE__
    bool is_unsigned_integer(std::string_view value) {
      return !value.empty() && std::ranges::all_of(value, [](unsigned char character) {
        return std::isdigit(character);
      });
    }
#endif

    std::string_view apply_result_name(SettingsManagerInterface::ApplyResult result) {
      using enum SettingsManagerInterface::ApplyResult;

      switch (result) {
        case Ok:
          return "Ok";
        case ApiTemporarilyUnavailable:
          return "ApiTemporarilyUnavailable";
        case DevicePrepFailed:
          return "DevicePrepFailed";
        case PrimaryDevicePrepFailed:
          return "PrimaryDevicePrepFailed";
        case DisplayModePrepFailed:
          return "DisplayModePrepFailed";
        case HdrStatePrepFailed:
          return "HdrStatePrepFailed";
        case PersistenceSaveFailed:
          return "PersistenceSaveFailed";
      }

      return "Unknown";
    }

    /**
     * @brief Parse resolution value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<Resolution> resolution;
     * if (parse_resolution_string("1920x1080", resolution)) {
     *   if (resolution) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_resolution_string(const std::string &input, std::optional<Resolution> &output) {
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex resolution_regex {R"(^(\d+)x(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, resolution_regex)) {
        try {
          output = Resolution {
            stou(match[1].str()),
            stou(match[2].str())
          };
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << R"(. It must match a "1920x1080" pattern!)";
      }

      return false;
    }

    /**
     * @brief Parse refresh rate value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @param allow_decimal_point Specify whether the decimal point is allowed or not.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<FloatingPoint> refresh_rate;
     * if (parse_refresh_rate_string("59.95", refresh_rate)) {
     *   if (refresh_rate) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_refresh_rate_string(const std::string &input, std::optional<FloatingPoint> &output, const bool allow_decimal_point = true) {
      static const auto is_zero {[](const auto &character) {
        return character == '0';
      }};
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex refresh_rate_regex {allow_decimal_point ? R"(^(\d+)(?:\.(\d+))?$)" : R"(^(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, refresh_rate_regex)) {
        try {
          // Here we are trimming zeros from the string to possibly reduce out of bounds case
          std::string trimmed_match_1 {boost::algorithm::trim_left_copy_if(match[1].str(), is_zero)};
          if (trimmed_match_1.empty()) {
            trimmed_match_1 = "0"s;  // Just in case ALL the string is full of zeros, we want to leave one
          }

          std::string trimmed_match_2;
          if (allow_decimal_point && match[2].matched) {
            trimmed_match_2 = boost::algorithm::trim_right_copy_if(match[2].str(), is_zero);
          }

          if (!trimmed_match_2.empty()) {
            // We have a decimal point and will have to split it into numerator and denominator.
            // For example:
            //   59.995:
            //     numerator = 59995
            //     denominator = 1000

            // We are essentially removing the decimal point here: 59.995 -> 59995
            const std::string numerator_str {trimmed_match_1 + trimmed_match_2};
            const auto numerator {stou(numerator_str)};

            // Here we are counting decimal places and calculating denominator: 10^decimal_places
            const auto denominator {static_cast<unsigned int>(std::pow(10, trimmed_match_2.size()))};

            output = Rational {numerator, denominator};
          } else {
            // We do not have a decimal point, just a valid number.
            // For example:
            //   60:
            //     numerator = 60
            //     denominator = 1
            output = Rational {stou(trimmed_match_1), 1};
          }
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ". Must have a pattern of " << (allow_decimal_point ? R"("123" or "123.456")" : R"("123")") << "!";
      }

      return false;
    }

    /**
     * @brief Parse device preparation option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @returns Parsed device preparation value we need to use.
     *          Empty optional if no preparation nor configuration shall take place.
     *
     * @examples
     * const config::video_t &video_config { config::video };
     * const auto device_prep_option = parse_device_prep_option(video_config);
     * @examples_end
     */
    std::optional<SingleDisplayConfiguration::DevicePreparation> parse_device_prep_option(const config::video_t &video_config) {
      using enum config::video_t::dd_t::config_option_e;
      using enum SingleDisplayConfiguration::DevicePreparation;

      switch (video_config.dd.configuration_option) {
        case verify_only:
          return VerifyOnly;
        case ensure_active:
          return EnsureActive;
        case ensure_primary:
          return EnsurePrimary;
        case ensure_only_display:
          return EnsureOnlyDisplay;
        case disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Parse resolution option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a display config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_resolution_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_resolution_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using resolution_option_e = config::video_t::dd_t::resolution_option_e;

      switch (video_config.dd.resolution_option) {
        case resolution_option_e::automatic:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution automatically, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else if (session.width >= 0 && session.height >= 0) {
              config.m_resolution = Resolution {
                static_cast<unsigned int>(session.width),
                static_cast<unsigned int>(session.height)
              };
            } else {
              BOOST_LOG(error) << "Resolution provided by client session config is invalid: " << session.width << "x" << session.height;
              return false;
            }
            break;
          }
        case resolution_option_e::manual:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution manually, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else {
              if (!parse_resolution_string(video_config.dd.manual_resolution, config.m_resolution)) {
                BOOST_LOG(error) << "Failed to parse manual resolution string!";
                return false;
              }

              if (!config.m_resolution) {
                BOOST_LOG(error) << "Manual resolution must be specified!";
                return false;
              }
            }
            break;
          }
        case resolution_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse refresh rate option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_refresh_rate_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_refresh_rate_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using refresh_rate_option_e = config::video_t::dd_t::refresh_rate_option_e;

      switch (video_config.dd.refresh_rate_option) {
        case refresh_rate_option_e::automatic:
          {
            if (session.fps >= 0) {
              config.m_refresh_rate = Rational {static_cast<unsigned int>(session.fps), 1};
            } else {
              BOOST_LOG(error) << "FPS value provided by client session config is invalid: " << session.fps;
              return false;
            }
            break;
          }
        case refresh_rate_option_e::manual:
          {
            if (!parse_refresh_rate_string(video_config.dd.manual_refresh_rate, config.m_refresh_rate)) {
              BOOST_LOG(error) << "Failed to parse manual refresh rate string!";
              return false;
            }

            if (!config.m_refresh_rate) {
              BOOST_LOG(error) << "Manual refresh rate must be specified!";
              return false;
            }
            break;
          }
        case refresh_rate_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse HDR option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @returns Parsed HDR state value we need to switch to.
     *          Empty optional if no action is required.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     * const auto hdr_option = parse_hdr_option(video_config, *launch_session);
     * @examples_end
     */
    std::optional<HdrState> parse_hdr_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
      using hdr_option_e = config::video_t::dd_t::hdr_option_e;

      switch (video_config.dd.hdr_option) {
        case hdr_option_e::automatic:
          return session.enable_hdr ? HdrState::Enabled : HdrState::Disabled;
        case hdr_option_e::disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Indicates which remapping fields and config structure shall be used.
     */
    enum class remapping_type_e {
      mixed,  ///! Both reseolution and refresh rate may be remapped
      resolution_only,  ///! Only resolution will be remapped
      refresh_rate_only  ///! Only refresh rate will be remapped
    };

    /**
     * @brief Determine the ramapping type from the user config.
     * @param video_config User's video related configuration.
     * @returns Enum value if remapping can be performed, null optional if remapping shall be skipped.
     */
    std::optional<remapping_type_e> determine_remapping_type(const config::video_t &video_config) {
      using dd_t = config::video_t::dd_t;
      const bool auto_resolution {video_config.dd.resolution_option == dd_t::resolution_option_e::automatic};
      const bool auto_refresh_rate {video_config.dd.refresh_rate_option == dd_t::refresh_rate_option_e::automatic};

      if (auto_resolution && auto_refresh_rate) {
        return remapping_type_e::mixed;
      }

      if (auto_resolution) {
        return remapping_type_e::resolution_only;
      }

      if (auto_refresh_rate) {
        return remapping_type_e::refresh_rate_only;
      }

      return std::nullopt;
    }

    /**
     * @brief Enumerates supported contains remapping data parsed from the string options.
     */
    struct parsed_remapping_entry_t {
      std::optional<Resolution> requested_resolution;
      std::optional<FloatingPoint> requested_fps;
      std::optional<Resolution> final_resolution;
      std::optional<FloatingPoint> final_refresh_rate;
    };

    /**
     * @brief Check if resolution is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if resolution is to be mapped, false otherwise.
     */
    bool is_resolution_mapped(const remapping_type_e type) {
      return type == remapping_type_e::resolution_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Check if FPS is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if FPS is to be mapped, false otherwise.
     */
    bool is_fps_mapped(const remapping_type_e type) {
      return type == remapping_type_e::refresh_rate_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Parse the remapping entry from the config into an internal structure.
     * @param entry Entry to parse.
     * @param type Specify which entry fields should be parsed.
     * @returns Parsed structure or null optional if a necessary field could not be parsed.
     */
    std::optional<parsed_remapping_entry_t> parse_remapping_entry(const config::video_t::dd_t::mode_remapping_entry_t &entry, const remapping_type_e type) {
      parsed_remapping_entry_t result {};

      if (is_resolution_mapped(type) && (!parse_resolution_string(entry.requested_resolution, result.requested_resolution) || !parse_resolution_string(entry.final_resolution, result.final_resolution))) {
        return std::nullopt;
      }

      if (is_fps_mapped(type) && (!parse_refresh_rate_string(entry.requested_fps, result.requested_fps, false) || !parse_refresh_rate_string(entry.final_refresh_rate, result.final_refresh_rate))) {
        return std::nullopt;
      }

      return result;
    }

    /**
     * @brief Remap the the requested display mode based on the config.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True if the remapping was performed or skipped, false if remapping has failed due to invalid config.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = remap_display_mode_if_needed(video_config, *launch_session, config);
     * @examples_end
     */
    bool remap_display_mode_if_needed(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      const auto remapping_type {determine_remapping_type(video_config)};
      if (!remapping_type) {
        return true;
      }

      const auto &remapping_list {[&]() {
        using enum remapping_type_e;

        switch (*remapping_type) {
          case resolution_only:
            return video_config.dd.mode_remapping.resolution_only;
          case refresh_rate_only:
            return video_config.dd.mode_remapping.refresh_rate_only;
          case mixed:
          default:
            return video_config.dd.mode_remapping.mixed;
        }
      }()};

      if (remapping_list.empty()) {
        BOOST_LOG(debug) << "No values are available for display mode remapping.";
        return true;
      }
      BOOST_LOG(debug) << "Trying to remap display modes...";

      const auto entry_to_string {[type = *remapping_type](const config::video_t::dd_t::mode_remapping_entry_t &entry) {
        const bool mapping_resolution {is_resolution_mapped(type)};
        const bool mapping_fps {is_fps_mapped(type)};

        // clang-format off
        return (mapping_resolution ? "  - requested resolution: "s + entry.requested_resolution + "\n" : "") +
               (mapping_fps ?        "  - requested FPS: "s + entry.requested_fps + "\n" : "") +
               (mapping_resolution ? "  - final resolution: "s + entry.final_resolution + "\n" : "") +
               (mapping_fps ?        "  - final refresh rate: "s + entry.final_refresh_rate : "");
        // clang-format on
      }};

      for (const auto &entry : remapping_list) {
        const auto parsed_entry {parse_remapping_entry(entry, *remapping_type)};
        if (!parsed_entry) {
          BOOST_LOG(error) << "Failed to parse remapping entry from:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!parsed_entry->final_resolution && !parsed_entry->final_refresh_rate) {
          BOOST_LOG(error) << "At least one final value must be set for remapping display modes! Entry:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!session.enable_sops && (parsed_entry->requested_resolution || parsed_entry->final_resolution)) {
          BOOST_LOG(warning) << R"(Skipping remapping entry, because the "Optimize game settings" is not set in the client! Entry:\n)"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed resolution set.
        if (parsed_entry->requested_resolution && parsed_entry->requested_resolution != config.m_resolution) {
          BOOST_LOG(verbose) << "Skipping remapping because requested resolutions do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed refresh rate set.
        if (parsed_entry->requested_fps && parsed_entry->requested_fps != config.m_refresh_rate) {
          BOOST_LOG(verbose) << "Skipping remapping because requested FPS do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        BOOST_LOG(info) << "Remapping requested display mode. Entry:\n"
                        << entry_to_string(entry);
        if (parsed_entry->final_resolution) {
          config.m_resolution = parsed_entry->final_resolution;
        }
        if (parsed_entry->final_refresh_rate) {
          config.m_refresh_rate = parsed_entry->final_refresh_rate;
        }
        break;
      }

      return true;
    }

#if defined(_WIN32) || defined(__APPLE__)
    /**
     * @brief Create the persistence object shared by the settings manager and the revert loop.
     * @param persistence_filepath File location for saving persistent state.
     * @return Persistence wrapper that reports whether a settings record remains stored.
     */
    std::shared_ptr<watched_settings_persistence_t> make_persistence_watch(const std::filesystem::path &persistence_filepath) {
      auto watch {std::make_shared<watched_settings_persistence_t>(std::make_shared<FileSettingsPersistence>(persistence_filepath))};
      DD_DATA.persistence_watch = watch;
      return watch;
    }
#endif

    /**
     * @brief Construct a settings manager interface to manage display device settings.
     * @param persistence_filepath File location for saving persistent state.
     * @param video_config User's video related configuration.
     * @return An interface or nullptr if the OS does not support the interface.
     */
    std::unique_ptr<SettingsManagerInterface> make_settings_manager([[maybe_unused]] const std::filesystem::path &persistence_filepath, [[maybe_unused]] const config::video_t &video_config) {
      DD_DATA.persistence_watch.reset();
#ifdef _WIN32
      return std::make_unique<SettingsManager>(
        std::make_shared<WinDisplayDevice>(std::make_shared<WinApiLayer>(), false),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<PersistentState>(make_persistence_watch(persistence_filepath)),
        WinWorkarounds {
          .m_hdr_blank_delay = video_config.dd.wa.hdr_toggle_delay != std::chrono::milliseconds::zero() ? std::make_optional(video_config.dd.wa.hdr_toggle_delay) : std::nullopt
        }
      );
#elif defined(__APPLE__)
      return std::make_unique<MacSettingsManager>(
        std::make_shared<MacDisplayDevice>(std::make_shared<MacApiLayer>()),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<MacPersistentState>(make_persistence_watch(persistence_filepath)),
        MacWorkarounds {}
      );
#else
      return nullptr;
#endif
    }

    std::unique_ptr<DisplayPowerInterface> make_display_power() {
#ifdef __APPLE__
      return std::make_unique<MacDisplayPower>(std::make_shared<MacApiLayer>());
#else
      return nullptr;
#endif
    }

    /**
     * @brief Defines the "revert config" algorithms.
     */
    enum class revert_option_e {
      try_once,  ///< Try reverting once and then abort.
      try_indefinitely,  ///< Keep trying to revert indefinitely.
      try_indefinitely_with_delay  ///< Keep trying to revert indefinitely, but delay the first try by some amount of time.
    };

    /**
     * @brief Attempt one scheduled revert, stopping when the saved layout is fully restored.
     * @param try_once Stop after a single revert regardless of the result.
     * @param tried_out_devices Device snapshot from the previous attempt. Updated when another try must wait for a device change.
     * @param persistence_watch Observes whether a settings record is still stored.
     * @param settings_iface Settings manager that performs the revert.
     * @param stop_token Token used to stop the scheduler once the revert is complete.
     */
    void try_revert_settings(const bool try_once, StringSet &tried_out_devices, const std::shared_ptr<watched_settings_persistence_t> &persistence_watch, SettingsManagerInterface &settings_iface, SchedulerStopToken &stop_token) {
      if (try_once) {
        std::ignore = settings_iface.revertSettings();
        stop_token.requestStop();
        return;
      }

      auto available_devices {[&settings_iface]() {
        const auto devices {settings_iface.enumAvailableDevices()};
        StringSet parsed_devices;

        std::transform(
          std::begin(devices),
          std::end(devices),
          std::inserter(parsed_devices, std::end(parsed_devices)),
          [](const auto &device) {
            return device.m_device_id + " - " + device.m_friendly_name;
          }
        );

        return parsed_devices;
      }()};
      if (available_devices == tried_out_devices) {
        BOOST_LOG(debug) << "Skipping reverting configuration, because no newly added/removed devices were detected since last check. Currently available devices:\n"
                         << toJson(available_devices);
        return;
      }

      using enum SettingsManagerInterface::RevertResult;
      const auto result {settings_iface.revertSettings()};
      // A saved record after success means an unplugged display still has HDR, mode, or primary settings to restore.
      const bool restores_pending {persistence_watch && persistence_watch->has_pending_restores()};
      if (result == Ok && !restores_pending) {
        stop_token.requestStop();
        return;
      }
      if (result == ApiTemporarilyUnavailable) {
        // Do nothing and retry next time
        return;
      }

      // Try again only after a device is added or removed. That includes redocking a display whose settings are still saved.
      if (result == Ok) {
        BOOST_LOG(info) << "Recovered the available display layout, but settings for an unavailable display are still pending. Will retry once devices are added or removed. Currently available devices:\n"
                        << toJson(available_devices);
      } else {
        BOOST_LOG(warning) << "Failed to revert display device configuration (will retry once devices are added or removed). Enabling all of the available devices:\n"
                           << toJson(available_devices);
      }
      tried_out_devices.swap(available_devices);
    }

    /**
     * @brief Reverts the configuration based on the provided option.
     * @note This is function does not lock mutex.
     */
    void revert_configuration_unlocked(const revert_option_e option) {
      if (!DD_DATA.sm_instance) {
        // Platform is not supported, nothing to do.
        return;
      }

      // Note: by default the executor function is immediately executed in the calling thread. With delay, we want to avoid that.
#ifdef SUNSHINE_TESTS
      const auto retry_interval {DD_DATA.test_retry_interval.value_or(DEFAULT_RETRY_INTERVAL)};
#else
      const auto retry_interval {DEFAULT_RETRY_INTERVAL};
#endif
      SchedulerOptions scheduler_option {.m_sleep_durations = {retry_interval}};
      if (option == revert_option_e::try_indefinitely_with_delay && DD_DATA.config_revert_delay > std::chrono::milliseconds::zero()) {
        scheduler_option.m_sleep_durations = {DD_DATA.config_revert_delay, retry_interval};
        scheduler_option.m_execution = SchedulerOptions::Execution::ScheduledOnly;
      }

      const auto persistence_watch {DD_DATA.persistence_watch};
      DD_DATA.sm_instance->schedule([try_once = (option == revert_option_e::try_once), tried_out_devices = StringSet {}, persistence_watch](auto &settings_iface, auto &stop_token) mutable {
        try_revert_settings(try_once, tried_out_devices, persistence_watch, settings_iface, stop_token);
      },
                                    scheduler_option);
    }
  }  // namespace

  std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config) {
    std::lock_guard lock {DD_DATA.mutex};
    // We can support re-init without any issues, however we should make sure to clean up first!
    revert_configuration_unlocked(revert_option_e::try_once);
    DD_DATA.config_revert_delay = video_config.dd.config_revert_delay;
    DD_DATA.sm_instance = nullptr;

    // If we fail to create settings manager, this means platform is not supported, and
    // we will need to provided error-free pass-trough in other methods
    if (auto settings_manager {make_settings_manager(persistence_filepath, video_config)}) {
      DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(settings_manager));

      const auto available_devices {DD_DATA.sm_instance->execute([](auto &settings_iface) {
        return settings_iface.enumAvailableDevices();
      })};
      BOOST_LOG(info) << "Currently available display devices:\n"
                      << toJson(available_devices);

      // In case we have failed to revert configuration before shutting down, we should
      // do it now.
      revert_configuration_unlocked(revert_option_e::try_indefinitely);
    }

    class deinit_t: public platf::deinit_t {
    public:
      ~deinit_t() override {
        std::lock_guard lock {DD_DATA.mutex};
        try {
          // This may throw if used incorrectly. At the moment this will not happen, however
          // in case some unforeseen changes are made that could raise an exception,
          // we definitely don't want this to happen in destructor. Especially in the
          // deinit_t where the outcome does not really matter.
          revert_configuration_unlocked(revert_option_e::try_once);
        } catch (std::exception &err) {
          BOOST_LOG(fatal) << err.what();
        }

        DD_DATA.sm_instance = nullptr;

        // Gives the display back. The backend outlives this, removing the display later if it isn't safe yet.
        release_virtual_display();
        std::lock_guard log_lock {VD_LOG.mutex};
        VD_LOG.enabled = false;
      }
    };

    return std::make_unique<deinit_t>();
  }

  bool wake_display(const std::string &display_name, std::chrono::milliseconds timeout) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return false;
    }

    return display_power->wakeDisplay(display_name, timeout);
  }

  std::unique_ptr<DisplayPowerGuardInterface> keep_display_awake(const std::string &reason) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return nullptr;
    }

    return display_power->keepDisplayAwake(reason);
  }

  std::string map_output_name(const std::string &output_name) {
    if (auto name {virtual_display_name()}) {
      return std::move(*name);
    }
#ifdef __linux__
    if (config::video.virtual_display) {
      // The encoder probe at startup can use any output. The configured one is ignored, and can be gone.
      return {};
    }
#endif

    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Fallback to giving back the output name if the platform is not supported.
      return output_name;
    }

    const auto mapped_name {DD_DATA.sm_instance->execute([&output_name](auto &settings_iface) {
      return settings_iface.getDisplayName(output_name);
    })};

#ifdef __APPLE__
    if (mapped_name.empty() && is_unsigned_integer(output_name)) {
      return output_name;
    }
#endif

    return mapped_name;
  }

  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    if (virtual_display_name()) {
      // It was made at the client's mode; there is nothing to verify or change.
      BOOST_LOG(info) << "Streaming the virtual display; skipping display device configuration.";
      return;
    }

    const auto result {parse_configuration(video_config, session)};
    if (const auto *parsed_config {std::get_if<SingleDisplayConfiguration>(&result)}; parsed_config) {
      configure_display(*parsed_config);
      return;
    }

    if (const auto *disabled {std::get_if<configuration_disabled_tag_t>(&result)}; disabled) {
      BOOST_LOG(info) << "Display device configuration is disabled. Reverting any active display device configuration.";
      revert_configuration();
      return;
    }

    BOOST_LOG(error) << "Failed to parse display device configuration. Display settings will not be changed.";
    // Error details should already be logged for failed_to_parse_tag_t case, and we also don't
    // want to revert active configuration in case we have any
  }

  void configure_display(const SingleDisplayConfiguration &config) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, nothing to do.
      return;
    }

    BOOST_LOG(info) << "Scheduling display device configuration:\n"
                    << toJson(config);

    DD_DATA.sm_instance->schedule([config](auto &settings_iface, auto &stop_token) {
      using enum SettingsManagerInterface::ApplyResult;

      // We only want to keep retrying in case of a transient errors.
      // In other cases, when we either fail or succeed we just want to stop...
      const auto result {settings_iface.applySettings(config)};
      if (result == Ok) {
        BOOST_LOG(info) << "Display device configuration applied successfully.";
      } else if (result == ApiTemporarilyUnavailable) {
        BOOST_LOG(warning) << "Display device configuration API is temporarily unavailable. Will retry.";
      } else {
        BOOST_LOG(error) << "Display device configuration failed with result: " << apply_result_name(result);
      }

      if (result != ApiTemporarilyUnavailable) {
        stop_token.requestStop();
      }
    },
                                  {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}});
  }

  std::optional<std::string> prepare_virtual_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    if (!video_config.virtual_display) {
      // Turned off since the last stream: don't leave one behind.
      release_virtual_display();
      return std::nullopt;
    }

#ifdef __linux__
    if (!video_config.capture.empty() && video_config.capture != "kwin") {
      BOOST_LOG(error) << "The virtual display needs KWin capture, but the capture method is " << video_config.capture;
      return "Can't start the stream: the virtual display works only with KWin capture. Set Force a Specific Capture Method to Autodetect or KWin in Sunshine's settings.";
    }
#endif

    std::unique_lock lock {VD_DATA.mutex};
    // Streaming the configured display instead would show the client a desktop it didn't ask for.
    auto *const backend {display_backend_unlocked()};
    if (!backend) {
      BOOST_LOG(error) << "Virtual displays aren't supported on this platform";
      return "Can't start the stream: virtual displays aren't supported on this host. Turn off Virtual Display in Sunshine's settings to stream a physical display.";
    }
    if (const auto capabilities {backend->capabilities()}; !capabilities.available()) {
      BOOST_LOG(error) << "Virtual displays aren't available: " << capabilities.detail;
      return "Can't start the stream: virtual displays aren't available on this host (" + capabilities.detail + "). Turn off Virtual Display in Sunshine's settings to stream a physical display.";
    }

    if (VD_DATA.setup) {
      // An earlier launch or resume stopped waiting for its display, which is still on its way.
      BOOST_LOG(warning) << "The previous virtual display setup is still running";
      return "Can't start the stream: the virtual display is still being set up. Try again in a few seconds.";
    }

    const vdd::DisplayMode mode {
      static_cast<std::uint32_t>(std::max(session.width, 0)),
      static_cast<std::uint32_t>(std::max(session.height, 0)),
      static_cast<std::uint32_t>(std::max(session.fps, 0)) * 1000,
    };

    // The call runs on its own thread, so this one can stop waiting at the deadline. Neither is the main thread,
    // whose event loop the macOS backend needs while it creates the display.
    auto setup {std::make_shared<virtual_display_setup_t>()};
    VD_DATA.setup = setup;
    std::thread([setup, backend = VD_DATA.backend, lease = VD_DATA.lease, mode]() mutable {
      vdd::OperationResult result;
      std::shared_ptr<vdd::DisplayLease> acquired;
      if (lease) {
        // The same mode keeps the display; another changes or replaces it. A display a failed change lost is created again.
        result = lease->change_mode(mode);
      } else {
        auto acquire_result {backend->acquire({.display_id = VIRTUAL_DISPLAY_ID, .mode = mode, .display_name = "Sunshine", .physical_size = {}, .hdr_max_luminance_nits = 0})};
        result = {.status = acquire_result.status, .reason = acquire_result.reason, .detail = std::move(acquire_result.detail)};
        acquired = std::move(acquire_result.lease);
      }
      // Not the same after the call: it changed or replaced the display, or a failed change lost it.
      const bool changed {result.ok() || (lease && lease->display().target.name.empty())};

      std::shared_ptr<vdd::DisplayLease> late;
      {
        std::lock_guard lock {VD_DATA.mutex};
        setup->done = true;
        if (!setup->abandoned) {
          std::tie(setup->status, setup->reason, setup->detail) = std::tie(result.status, result.reason, result.detail);
          setup->acquired = std::move(acquired);
          VD_DATA.setup.reset();
          VD_DATA.setup_done.notify_all();
          return;
        }
        // Nobody is waiting for it any more, so give back what it made instead of leaving it up.
        late = std::move(acquired);
        if (lease && changed && VD_DATA.lease == lease) {
          late = std::exchange(VD_DATA.lease, nullptr);
        }
      }

      // Dropping the last references outside the lock releases a display that came up late. Until then, later
      // launches and resumes are told to try again, since the display still holds its id.
      if (late) {
        BOOST_LOG(info) << "Releasing a virtual display that came up after its launch or resume gave up";
      }
      late.reset();
      lease.reset();
      std::lock_guard lock {VD_DATA.mutex};
      VD_DATA.setup.reset();
      VD_DATA.setup_done.notify_all();
    }).detach();

    if (!VD_DATA.setup_done.wait_for(lock, VD_DATA.setup_timeout, [&setup]() {
          return setup->done;
        })) {
      setup->abandoned = true;
      BOOST_LOG(error) << "The virtual display didn't come up at " << vdd::describe(mode) << " within " << VD_DATA.setup_timeout.count() << " ms";
      return "Can't start the stream: the virtual display took too long to come up. Try again.";
    }

    if (setup->acquired) {
      VD_DATA.lease = std::move(setup->acquired);
    }
    if (setup->status == vdd::BackendStatus::Success) {
      log_virtual_display(*VD_DATA.lease);
      return std::nullopt;
    }
    BOOST_LOG(warning) << "Virtual display not ready at " << vdd::describe(mode) << ": " << setup->detail;
    return virtual_display_message(setup->status, setup->reason, session);
  }

  namespace {
    /**
     * @brief The virtual display Sunshine holds, as a name and mode, to tell whether a call changed it.
     * @return The held display, or nothing when there is no lease or the lease lost its display.
     */
    std::optional<std::pair<std::string, vdd::DisplayMode>> held_virtual_display() {
      std::lock_guard lock {VD_DATA.mutex};
      if (!VD_DATA.lease) {
        return std::nullopt;
      }
      auto display {VD_DATA.lease->display()};
      if (display.target.name.empty()) {
        return std::nullopt;
      }
      return std::pair {std::move(display.target.name), display.mode};
    }
  }  // namespace

  stream_display_t prepare_stream_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, const std::function<int()> &probe_encoders) {
    const auto before {held_virtual_display()};
    stream_display_t result {.error = prepare_virtual_display(video_config, session), .changed_virtual_display = false};
    result.changed_virtual_display = held_virtual_display() != before;

    if (!result.error) {
      // This should be done before probing encoders as it could change the active displays.
      configure_display(video_config, session);

      // Probe encoders again before streaming to ensure our chosen encoder matches the active GPU (which could have
      // changed due to hotplugging, driver crash, primary monitor change, or any number of other factors).
      if (probe_encoders()) {
        result.error = "Failed to initialize video capture/encoding. Is a display connected and turned on?";
      }
    }

    if (result.error && result.changed_virtual_display) {
      BOOST_LOG(info) << "Undoing the virtual display change of the failed launch or resume";
      revert_configuration();
    }
    return result;
  }

  std::optional<std::string> virtual_display_name() {
    std::lock_guard lock {VD_DATA.mutex};
    if (!VD_DATA.lease) {
      return std::nullopt;
    }
    auto name {VD_DATA.lease->display().target.name};
    return name.empty() ? std::nullopt : std::optional {std::move(name)};
  }

  bool virtual_display_lost() {
    std::lock_guard lock {VD_DATA.mutex};
    return VD_DATA.lease && VD_DATA.lease->display().target.name.empty();
  }

  bool virtual_display_removal_pending() {
    std::lock_guard lock {VD_DATA.mutex};
    return VD_DATA.backend && VD_DATA.backend->is_removal_pending();
  }

  std::vector<std::pair<std::string, std::string>> virtual_display_environment() {
    std::vector<std::pair<std::string, std::string>> environment;
    const auto name {virtual_display_name()};
    if (!name) {
      return environment;
    }

    environment.emplace_back("SUNSHINE_VIRTUAL_DISPLAY_ID", *name);
#ifdef __APPLE__
    if (is_unsigned_integer(*name)) {
      if (const auto index {platf::virtual_display::display_index(static_cast<CGDirectDisplayID>(std::stoul(*name)))}) {
        environment.emplace_back("SUNSHINE_VIRTUAL_DISPLAY_INDEX", std::to_string(*index));
      }
    }
#endif
    return environment;
  }

  void revert_configuration() {
    release_virtual_display();
    std::lock_guard lock {DD_DATA.mutex};
    revert_configuration_unlocked(revert_option_e::try_indefinitely_with_delay);
  }

  bool reset_persistence() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, assume success.
      return true;
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface, auto &stop_token) {
      // Whatever the outcome is we want to stop interfering with the user,
      // so any schedulers need to be stopped.
      stop_token.requestStop();
      return settings_iface.resetPersistence();
    });
  }

  void set_capture_outputs(const std::vector<std::string> &names) {
    std::lock_guard lock {DD_DATA.mutex};
    DD_DATA.capture_outputs = names;
  }

  /**
   * @brief Distinguish identical monitor models by including the active display name.
   * @param device Enumerated display, which may be inactive or unnamed.
   * @return A readable label, falling back to the device ID.
   */
  static std::string output_label(const EnumeratedDevice &device) {
    if (device.m_friendly_name.empty()) {
      return device.m_display_name.empty() ? device.m_device_id : device.m_display_name;
    }
    if (device.m_display_name.empty() || device.m_display_name == device.m_friendly_name) {
      return device.m_friendly_name;
    }
    return std::format("{} ({})", device.m_friendly_name, device.m_display_name);
  }

  std::map<std::string, std::string, std::less<>> output_options() {
    std::map<std::string, std::string, std::less<>> options;
    const auto devices {enumerate_devices()};
    if (devices.empty()) {
      std::lock_guard lock {DD_DATA.mutex};
      for (const auto &name : DD_DATA.capture_outputs) {
        if (!name.empty()) {
          options.emplace(name, name);
        }
      }
      return options;
    }

    for (const auto &device : devices) {
      if (!device.m_device_id.empty()) {
        options.emplace(device.m_device_id, output_label(device));
      }
    }
    return options;
  }

  EnumeratedDeviceList enumerate_devices() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported.
      return {};
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface) {
      return settings_iface.enumAvailableDevices();
    });
  }

  std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto device_prep {parse_device_prep_option(video_config)};
    if (!device_prep) {
      return configuration_disabled_tag_t {};
    }

    SingleDisplayConfiguration config;
    config.m_device_id = video_config.output_name;
    config.m_device_prep = *device_prep;

    const auto hdr_state {parse_hdr_option(video_config, session)};
#ifdef __APPLE__
    if (hdr_state) {
      BOOST_LOG(info) << "Ignoring HDR display device request on macOS because macOS HDR changes are not supported by libdisplaydevice.";
    }
#else
    config.m_hdr_state = hdr_state;
#endif

#ifdef __APPLE__
    if (config.m_device_prep != SingleDisplayConfiguration::DevicePreparation::VerifyOnly) {
      BOOST_LOG(warning) << "macOS libdisplaydevice currently supports only VerifyOnly display preparation. The requested preparation mode will fail.";
    }
#endif

    if (!parse_resolution_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!parse_refresh_rate_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!remap_display_mode_if_needed(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    return config;
  }

#ifdef SUNSHINE_TESTS
  namespace {
    /**
     * @brief In-memory persistence used by revert tests.
     */
    class memory_settings_persistence_t: public SettingsPersistenceInterface {
    public:
      /**
       * @copydoc SettingsPersistenceInterface::store
       */
      [[nodiscard]] bool store(const std::vector<std::uint8_t> &data) override {
        stored = data;
        return true;
      }

      /**
       * @copydoc SettingsPersistenceInterface::load
       */
      [[nodiscard]] std::optional<std::vector<std::uint8_t>> load() const override {
        return stored;
      }

      /**
       * @copydoc SettingsPersistenceInterface::clear
       */
      [[nodiscard]] bool clear() override {
        stored.clear();
        return true;
      }

    private:
      std::vector<std::uint8_t> stored;  ///< Last stored record, or empty after a clear.
    };
  }  // namespace

  std::shared_ptr<SettingsPersistenceInterface> test_make_watched_persistence() {
    return std::make_shared<watched_settings_persistence_t>(std::make_shared<memory_settings_persistence_t>());
  }

  void test_install_display_backend(std::shared_ptr<vdd::DisplayBackend> backend) {
    std::lock_guard lock {VD_DATA.mutex};
    VD_DATA.lease.reset();
    VD_DATA.backend = std::move(backend);
    VD_DATA.made = true;
    VD_DATA.setup_timeout = VIRTUAL_DISPLAY_SETUP_TIMEOUT;
  }

  void test_set_virtual_display_setup_timeout(const std::chrono::milliseconds timeout) {
    std::lock_guard lock {VD_DATA.mutex};
    VD_DATA.setup_timeout = timeout;
  }

  void test_wait_for_virtual_display_setup() {
    std::unique_lock lock {VD_DATA.mutex};
    VD_DATA.setup_done.wait(lock, []() {
      return !VD_DATA.setup;
    });
  }

  void test_install_settings_manager(std::unique_ptr<SettingsManagerInterface> manager, const std::shared_ptr<SettingsPersistenceInterface> &persistence) {
    std::lock_guard lock {DD_DATA.mutex};
    DD_DATA.sm_instance.reset();
    DD_DATA.persistence_watch = std::dynamic_pointer_cast<watched_settings_persistence_t>(persistence);
    if (!manager || !DD_DATA.persistence_watch) {
      return;
    }

    DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(manager));
  }

  void test_set_retry_interval(const std::chrono::milliseconds interval) {
    std::lock_guard lock {DD_DATA.mutex};
    DD_DATA.test_retry_interval = interval;
  }

  bool test_revert_retry_is_scheduled() {
    std::lock_guard lock {DD_DATA.mutex};
    return DD_DATA.sm_instance && DD_DATA.sm_instance->isScheduled();
  }

  void test_reset_display_device() {
    std::lock_guard lock {DD_DATA.mutex};
    if (DD_DATA.sm_instance) {
      DD_DATA.sm_instance->stop();
    }
    DD_DATA.sm_instance.reset();
    DD_DATA.persistence_watch.reset();
    DD_DATA.test_retry_interval.reset();
    DD_DATA.capture_outputs.clear();
  }
#endif
}  // namespace display_device
