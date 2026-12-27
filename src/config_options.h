/**
 * @file src/config_options.h
 * @brief Option definitions for the configuration editor.
 */
#pragma once

// standard includes
#include <string_view>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>

namespace confighttp {
  /**
   * @brief Describe simple encoder controls in display order, independent of saved values.
   *
   * Select labels default to `config.<key>_<value>`. Only exceptions need an explicit
   * translation key. Switches use the enabled/disabled pair understood by Checkbox.
   *
   * @return Tab IDs mapped to ordered lists of fields for the Web UI.
   */
  inline nlohmann::json encoder_options() {
    using json = nlohmann::json;
    const auto dropdown = [](std::string_view key, json initial, json values, bool description, json labels = json::object()) {
      return json {
        {"key", key},
        {"default", std::move(initial)},
        {"values", std::move(values)},
        {"description", description},
        {"labels", std::move(labels)},
      };
    };
    const auto checkbox = [](std::string_view key, std::string_view initial, bool description) {
      return json {{"key", key}, {"default", initial}, {"type", "checkbox"}, {"description", description}};
    };
    const auto coder = [&dropdown](std::string_view key, std::string_view auto_label) {
      json labels = {
        {"auto", auto_label},
        {"cabac", "config.coder_cabac"},
        {"cavlc", "config.coder_cavlc"},
      };
      return dropdown(key, "auto", {"auto", "cabac", "cavlc"}, false, std::move(labels));
    };

    constexpr auto automatic = "_common.auto";
    json options;
    options["qsv"] = json::array({
      dropdown("qsv_preset", "medium", {"veryfast", "faster", "fast", "medium", "slow", "slower", "slowest"}, false),
      coder("qsv_coder", "config.ffmpeg_auto"),
      checkbox("qsv_slow_hevc", "disabled", true),
    });
    options["vt"] = json::array({
      coder("vt_coder", automatic),
      checkbox("vt_realtime", "enabled", false),
    });

    json tune_labels = {
      {"0", automatic},
      {"1", "config.vk_tune_hq"},
      {"2", "config.vk_tune_ll"},
      {"3", "config.vk_tune_ull"},
    };
    json rate_labels = {
      {"0", automatic},
      {"1", "config.vk_rc_cqp"},
      {"2", "config.vk_rc_cbr"},
      {"4", "config.vk_rc_vbr"},
    };
    options["vulkan"] = json::array({
      dropdown("vk_tune", 2, {0, 1, 2, 3}, true, std::move(tune_labels)),
      dropdown("vk_rc_mode", 2, {0, 1, 2, 4}, true, std::move(rate_labels)),
      dropdown("vk_quality", "balanced", {"speed", "balanced", "quality"}, true),
    });

    options["sw"] = json::array({
      dropdown("sw_preset", "superfast", {"ultrafast", "superfast", "veryfast", "faster", "fast", "medium", "slow", "slower", "veryslow"}, true),
      dropdown("sw_tune", "zerolatency", {"film", "animation", "grain", "stillimage", "fastdecode", "zerolatency"}, true),
    });
    return options;
  }

  /**
   * @brief Keep metadata outside the editable settings and preserve the original flat response by default.
   *
   * @param settings Existing configuration response, including platform and version information.
   * @param include Optional query value selecting additional response data.
   * @return Settings alone or the editor response with separate settings and options.
   */
  inline nlohmann::json config_response(nlohmann::json settings, std::string_view include) {
    if (include == "options") {
      return {{"settings", std::move(settings)}, {"options", encoder_options()}};
    }
    return settings;
  }
}  // namespace confighttp
