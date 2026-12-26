/**
 * @file src/settings.cpp
 * @brief Validate settings against the definitions used to construct the Web UI.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <sstream>

// lib includes
#include <nlohmann/json.hpp>

// local includes
#include "settings.h"
#include "sunshine/settings_schema.h"
#include "sunshine/update_defaults.h"

namespace config {
  using namespace std::literals;

  namespace {
    using json = nlohmann::json;

    /** @brief Reject invalid input without including its potentially sensitive value. */
    [[noreturn]] void invalid(const std::string &name) {
      throw std::invalid_argument("Invalid configuration option: " + name);
    }

    /** @brief Normalize decimal or hexadecimal integers without accepting trailing junk. */
    int integer(std::string_view text, const std::string &name) {
      if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
        text = text.substr(1, text.size() - 2);
      }
      const bool hex = text.starts_with("0x") || text.starts_with("0X");
      if (hex) {
        text.remove_prefix(2);
      }
      int result = 0;
      const auto end = text.data() + text.size();
      if (const auto parsed = std::from_chars(text.data(), end, result, hex ? 16 : 10); parsed.ec != std::errc {} || parsed.ptr != end) {
        invalid(name);
      }
      return result;
    }

    /** @brief Read one key code, ignoring padding and line breaks around the token. */
    int key_code(std::string_view part) {
      constexpr auto whitespace = " \t\r\n"sv;
      const auto first = part.find_first_not_of(whitespace);
      if (first == std::string_view::npos) {
        invalid("keybindings");
      }
      return integer(part.substr(first, part.find_last_not_of(whitespace) - first + 1), "keybindings");
    }

    /** @brief Check the types read by the launch-command parser. */
    bool valid_commands(const json &commands) {
      return commands.is_array() && std::ranges::all_of(commands, [](const json &entry) {
               return entry.is_object() &&
                      (!entry.contains("do") || entry.at("do").is_string()) &&
                      (!entry.contains("undo") || entry.at("undo").is_string()) &&
                      (!entry.contains("elevated") || entry.at("elevated").is_boolean());
             });
    }

    /** @brief Require all three lists consumed by the display remapping parser. */
    bool valid_remapping(const json &value) {
      for (const auto key : {"mixed", "resolution_only", "refresh_rate_only"}) {
        if (!value.contains(key) || !value.at(key).is_array() || !std::ranges::all_of(value.at(key), [](const json &entry) {
              return entry.is_object();
            })) {
          return false;
        }
      }
      return true;
    }

    /** @brief Accept the same literal boolean spellings as existing Web UI controls. */
    std::string boolean_value(std::string text, const std::string &name) {
      std::ranges::transform(text, text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
      });
      if (text == "enabled" || text == "true" || text == "yes" || text == "enable" || text == "on" || text == "1") {
        return "enabled";
      }
      if (text == "disabled" || text == "false" || text == "no" || text == "disable" || text == "off" || text == "0") {
        return "disabled";
      }
      invalid(name);
    }

    /** @brief Enforce numeric bounds, allowing zero to disable a limit only when specified. */
    std::string numeric(const json &rule, const std::string &name, std::string text) {
      double number = 0;
      if (rule.at("type") == "integer") {
        const auto value = integer(text, name);
        if (value == 0 && rule.value("allow_zero", false)) {
          return "0";
        }
        text = std::to_string(value);
        number = value;
      } else {
        char *end = nullptr;
        number = std::strtod(text.c_str(), &end);
        if (end == text.c_str() || *end != 0 || !std::isfinite(number)) {
          invalid(name);
        }
      }
      if (number < rule.value("min", std::numeric_limits<double>::lowest()) || number > rule.value("max", std::numeric_limits<double>::max())) {
        invalid(name);
      }
      return text;
    }

    /** @brief Validate the specialized string formats used by networking and input. */
    bool valid_text(std::string_view type, const std::string &text) {
      if (type == "mount") {
        return normalize_web_ui_base_path(text).has_value();
      }
      if (type == "resolution") {
        int width = 0;
        int height = 0;
        return parse_stream_resolution(text, width, height);
      }
      if (type == "pairs") {
        static_cast<void>(parse_keybindings(text));
      }
      if (type == "origins") {
        std::istringstream origins(text);
        std::string origin;
        while (std::getline(origins, origin, ',')) {
          origin.erase(0, origin.find_first_not_of(" \t"));
          if (!origin.starts_with("https://") || origin.size() <= 8) {
            return false;
          }
        }
      }
      return true;
    }

    /** @brief Convert aliases used by earlier Sunshine versions before checking choices. */
    void normalize_alias(std::string_view name, std::string &text) {
      if (name == "min_log_level") {
        constexpr std::array levels {"verbose"sv, "debug"sv, "info"sv, "warning"sv, "error"sv, "fatal"sv, "none"sv};
        const auto it = std::ranges::find(levels, text);
        if (it != levels.end()) {
          text = std::to_string(it - levels.begin());
        }
      } else if (name == "qsv_preset" && text == "slowest") {
        // Older Web UI versions saved the label instead of the native preset name.
        text = "veryslow";
      } else if (name.ends_with("_coder")) {
        if (text == "ac") {
          text = "cabac";
        } else if (text == "vlc") {
          text = "cavlc";
        }
      }
    }
  }  // namespace

  std::unordered_map<int, int> parse_keybindings(std::string_view text) {
    if (!text.starts_with('[') || !text.ends_with(']') || text.ends_with(",]")) {
      invalid("keybindings");
    }
    std::unordered_map<int, int> bindings;
    std::istringstream pairs {std::string(text.substr(1, text.size() - 2))};
    std::string source;
    std::string destination;
    while (std::getline(pairs, source, ',')) {
      if (!std::getline(pairs, destination, ',')) {
        invalid("keybindings");
      }
      bindings.emplace(key_code(source), key_code(destination));
    }
    return bindings;
  }

  std::optional<std::string> normalize_web_ui_base_path(const std::string_view value) {
    constexpr std::size_t max_length = 256;
    constexpr std::array server_prefixes {"api"sv, "assets"sv, "images"sv};

    if (value.empty() || value == "/"sv) {
      return std::string {};
    }
    if (value.size() > max_length || value.front() != '/') {
      return std::nullopt;
    }

    auto path = value.substr(1);
    if (path.ends_with('/')) {
      path.remove_suffix(1);
    }

    const auto is_allowed = [](const char ch) {
      return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_' || ch == '~';
    };

    std::string normalized;
    std::size_t start = 0;
    while (start <= path.size()) {
      const auto end = std::min(path.find('/', start), path.size());
      const auto segment = path.substr(start, end - start);
      if (segment.empty() || segment == "."sv || segment == ".."sv || !std::ranges::all_of(segment, is_allowed)) {
        return std::nullopt;
      }
      if (normalized.empty() && std::ranges::find(server_prefixes, segment) != server_prefixes.end()) {
        return std::nullopt;
      }

      normalized += '/';
      normalized += segment;
      start = end + 1;
    }

    // The direct Web UI's Logout action navigates to "/logout", which a mount at that exact path would take over
    if (normalized == "/logout"sv) {
      return std::nullopt;
    }
    return normalized;
  }

  bool parse_stream_resolution(const std::string_view &value, int &width, int &height) {
    const auto separator = value.find('x');
    if (separator == std::string::npos) {
      return false;
    }

    const auto *const begin = value.data();
    const auto *const end = begin + value.size();

    int parsed_width = 0;
    const auto [width_end, width_ec] = std::from_chars(begin, begin + separator, parsed_width);
    if (width_ec != std::errc {} || width_end != begin + separator || parsed_width < 2) {
      return false;
    }

    int parsed_height = 0;
    const auto [height_end, height_ec] = std::from_chars(begin + separator + 1, end, parsed_height);
    if (height_ec != std::errc {} || height_end != end || parsed_height < 2) {
      return false;
    }

    width = parsed_width;
    height = parsed_height;
    return true;
  }

  const nlohmann::json &setting_definitions() {
    static const auto definitions = [] {
      auto result = json::object();
      for (const auto &tab : json::parse(settings_schema)) {
        result.update(tab.at("options"));
      }
      result.at("update_source")["default"] = update_defaults::source;
      result.at("update_check_command")["default"] = update_defaults::check_command;
      return result;
    }();
    return definitions;
  }

  std::string setting_value(const std::string &name, const nlohmann::json &value) {
    const auto &definitions = setting_definitions();
    if (!definitions.contains(name)) {
      invalid(name);
    }
    const auto &rule = definitions.at(name);
    const auto &type = rule.at("type").get_ref<const std::string &>();
    if (value.is_null() || value == "") {
      return {};
    }
    if (type == "commands" || type == "remapping") {
      const auto parsed = value.is_string() ? json::parse(value.get_ref<const std::string &>(), nullptr, false) : value;
      if (type == "commands" ? !valid_commands(parsed) : !valid_remapping(parsed)) {
        invalid(name);
      }
      return parsed.dump();
    }
    auto text = value.is_string() ? value.get<std::string>() : value.dump();
    if (text.contains('\0')) {
      invalid(name);
    }
    normalize_alias(name, text);
    if (type == "boolean") {
      return boolean_value(text, name);
    }
    if (type == "integer" || type == "number") {
      text = numeric(rule, name, text);
    } else if (!value.is_string() || !valid_text(type, text)) {
      invalid(name);
    }
    if (rule.contains("choices") && std::ranges::find(rule.at("choices"), json(text)) == rule.at("choices").end()) {
      invalid(name);
    }
    return text;
  }

  config_map_t validated_settings(const nlohmann::json &preferences) {
    if (!preferences.is_object()) {
      throw std::invalid_argument("Expected a configuration object");
    }
    config_map_t result;
    for (const auto &[key, value] : preferences.items()) {
      auto text = setting_value(key, value);
      if (!text.empty()) {
        result.try_emplace(key, std::move(text));
      }
    }
    return result;
  }

  void supply_defaults(config_map_t &settings) {
    for (const auto &[key, rule] : setting_definitions().items()) {
      const auto &value = rule.at("default");
      if (!settings.contains(key) && value != "") {
        settings.try_emplace(key, setting_value(key, value));
      }
    }
  }
}  // namespace config
