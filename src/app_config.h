/**
 * @file src/app_config.h
 * @brief Settings that can vary between application launches.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <span>

// local includes
#include "config.h"

namespace app_config {
  /**
   * @brief Effective settings for one application, inherited from the host by default.
   */
  struct settings_t {
    std::string gamepad = config::input.gamepad;  ///< Emulated controller profile or automatic selection.
    bool motion_as_ds4 = config::input.motion_as_ds4;  ///< Prefer PlayStation emulation for motion sensors.
    bool touchpad_as_ds4 = config::input.touchpad_as_ds4;  ///< Prefer PlayStation emulation for touchpads.
    bool ds4_back_as_touchpad_click = config::input.ds4_back_as_touchpad_click;  ///< Map Back to touchpad click.
    bool high_resolution_scrolling = config::input.high_resolution_scrolling;  ///< Forward partial scroll ticks.
    bool stream_audio = config::audio.stream;  ///< Capture audio for this application.
  };

  /**
   * @brief A supported switch shared by the app file reader, API and editor.
   */
  struct switch_t {
    std::string_view name;  ///< Host configuration key.
    bool settings_t::*member;  ///< Field to override.
  };

  inline constexpr std::array switches {
    switch_t {"motion_as_ds4", &settings_t::motion_as_ds4},
    switch_t {"touchpad_as_ds4", &settings_t::touchpad_as_ds4},
    switch_t {"ds4_back_as_touchpad_click", &settings_t::ds4_back_as_touchpad_click},
    switch_t {"high_resolution_scrolling", &settings_t::high_resolution_scrolling},
    switch_t {"stream_audio", &settings_t::stream_audio},
  };  ///< Only settings applied at launch or while streaming are eligible.

  /**
   * @brief Get profiles allowed by the driver policy.
   * @return Supported names in display order.
   */
  inline std::span<const std::string_view> gamepads() {
#ifdef _WIN32
    if (config::input.gamepad_driver == config::GAMEPAD_DRIVER_VIGEMBUS) {
      static constexpr std::array<std::string_view, 3> profiles {"auto", "x360", "ds4"};
      return profiles;
    }
#endif
    return config::get_supported_gamepad_options();
  }

  /**
   * @brief Apply a scalar override without changing host configuration.
   * @param settings Application settings to update.
   * @param key Configuration name.
   * @param value Profile name or JSON Boolean represented as text by property_tree.
   * @return False for unknown options or unsupported values.
   */
  inline bool apply(settings_t &settings, std::string_view key, std::string_view value) {
    if (key == "gamepad") {
      const auto profiles = gamepads();
      if (std::ranges::find(profiles, value) == profiles.end()) {
        return false;
      }
      settings.gamepad = value;
      return true;
    }

    const auto option = std::ranges::find(switches, key, &switch_t::name);
    if (option == switches.end() || (value != "true" && value != "false")) {
      return false;
    }
    settings.*(option->member) = value == "true";
    return true;
  }

  /**
   * @brief Read a consistent copy of the active application's settings.
   * @return Launch settings, or host defaults outside a configured app.
   */
  settings_t current();
}  // namespace app_config
