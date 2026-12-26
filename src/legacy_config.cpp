/**
 * @file src/legacy_config.cpp
 * @brief Import pre-SQLite Sunshine installations on first use.
 */

// standard includes
#include <charconv>
#include <format>
#include <fstream>
#include <iterator>
#include <locale>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

// lib includes
#include <boost/algorithm/string/predicate.hpp>

// local includes
#include "legacy_config.h"
#include "logging.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "settings.h"
#include "state_store.h"
#include "utility.h"

namespace config {
  namespace fs = std::filesystem;

  namespace {
    using document = nlohmann::ordered_json;

    /**
     * @brief Recognize case aliases of the default filename without combining distinct profiles.
     * @details When the legacy file is gone, check the database name for case equivalence.
     * @param file Configuration path supplied at startup.
     * @return Whether the filename selects the standard configuration in its directory.
     */
    bool standard_config_name(const fs::path &file) {
      const fs::path standard {"sunshine.conf"};
      const auto name = file.filename();
      if (name == standard) {
        return true;
      }
      if (!boost::iequals(name.native(), standard.native(), std::locale::classic())) {
        return false;
      }

      // Check the actual filesystem, including case-sensitive directories on Windows.
      const auto parent = file.parent_path();
      std::error_code ec;
      if (fs::exists(file, ec) || fs::exists(parent / standard, ec)) {
        return fs::equivalent(file, parent / standard, ec);
      }

      if (const auto database = parent / "sunshine.db"; fs::exists(database, ec)) {
        return fs::equivalent(database, parent / "SUNSHINE.DB", ec);
      }

      // With no profile yet, use the platform's usual filename convention.
#ifdef _WIN32
      return !ec;
#else
      return false;
#endif
    }

    /**
     * @brief Remove horizontal padding from one legacy key or value.
     * @param text Text between line separators.
     * @return View without surrounding spaces.
     */
    std::string_view trim(std::string_view text) {
      const auto start = text.find_first_not_of(" \t");
      return start == std::string_view::npos ? std::string_view {} : text.substr(start, text.find_last_not_of(" \t") - start + 1);
    }

    /**
     * @brief Consume one physical line, treating CRLF as a single line ending.
     * @param contents Remaining input, advanced past the line and its optional terminator.
     * @return Line without surrounding spaces or tabs.
     */
    std::string_view take_line(std::string_view &contents) {
      const auto end = contents.find_first_of("\r\n");
      const auto line = trim(contents.substr(0, end));
      if (end == std::string_view::npos) {
        contents = {};
      } else {
        contents.remove_prefix(end + (contents.substr(end).starts_with("\r\n") ? 2 : 1));
      }
      return line;
    }

    /**
     * @brief Track multiline arrays and objects, ignoring delimiters and hashes inside strings.
     * @param text One physical line.
     * @param delimiters Opening and closing characters of the outer container.
     * @param depth Nesting level that carries over between lines.
     * @return Text preceding an optional comment.
     */
    std::string_view strip_comment(std::string_view text, std::string_view delimiters, int &depth) {
      bool quoted = false;
      bool escaped = false;
      for (size_t index = 0; index < text.size(); ++index) {
        const char ch = text[index];
        if (escaped) {
          escaped = false;
        } else if (quoted && ch == '\\') {
          escaped = true;
        } else if (ch == '"') {
          quoted = !quoted;
        } else if (!quoted && ch == '#') {
          return trim(text.substr(0, index));
        } else if (!quoted && ch == delimiters.front()) {
          ++depth;
        } else if (!quoted && ch == delimiters.back()) {
          --depth;
        }
      }
      return trim(text);
    }

    /**
     * @brief Recognize a new assignment after an unterminated list or display mapping.
     * @param line Trimmed physical line of the old configuration.
     * @return Whether the line starts with a setting name followed by an equals sign.
     */
    bool starts_assignment(std::string_view line) {
      const auto equal = line.find('=');
      const auto name = trim(line.substr(0, equal));
      return equal != std::string_view::npos && !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string_view::npos;
    }

    /** @brief Build initial applications without requiring installed JSON templates. */
    document initial_catalog() {
      document catalog = {
        {"env", document::object()},
        {"apps", document::array({{{"name", "Desktop"}, {"image-path", "desktop.png"}}})}
      };
#ifndef _WIN32
      catalog["env"]["PATH"] = "$(PATH):$(HOME)/.local/bin";
#endif
#if !defined(SUNSHINE_BUILD_FLATPAK) && !defined(__ANDROID__)
      auto &apps = catalog.at("apps");
      document steam = {{"name", "Steam Big Picture"}, {"image-path", "steam.png"}};
  #ifdef _WIN32
      steam["cmd"] = "steam://open/bigpicture";
      steam["auto-detach"] = true;
      steam["wait-all"] = true;
      const auto close = "steam://close/bigpicture";
  #elif defined(__APPLE__)
      steam["detached"] = {"open steam://open/bigpicture"};
      const auto close = "open steam://close/bigpicture";
  #else
      steam["detached"] = {"setsid steam steam://open/bigpicture"};
      const auto close = "setsid steam steam://close/bigpicture";
  #endif
      steam["prep-cmd"] = document::array({{{"do", ""}, {"undo", close}}});
      apps.push_back(std::move(steam));
#endif
      return catalog;
    }

    /** @brief Refuse to treat an unreadable or malformed existing file as a fresh installation. */
    document read_legacy(const fs::path &file) {
      std::ifstream source(file, std::ios::binary);
      if (!source) {
        throw state_store::storage_error("Cannot open " + file.string());
      }
      auto contents = document::parse(source, nullptr, false);
      if (!contents.is_object()) {
        throw state_store::storage_error("Invalid JSON in " + file.string());
      }
      return contents;
    }

    /** @brief Retain valid preferences and identify incompatible keys without printing their values. */
    config_map_t import_settings(const fs::path &file) {
      if (!fs::exists(file)) {
        return {};
      }
      std::ifstream source(file, std::ios::binary);
      if (!source) {
        throw state_store::storage_error("Cannot open " + file.string());
      }
      const std::string contents(std::istreambuf_iterator<char> {source}, {});
      return parse_legacy_config(contents);
    }

    /**
     * @brief Normalize legacy key pairs while keeping a lone comma invalid.
     * @param value Key codes from the legacy configuration.
     * @return Bracketed list for the usual key pair validation.
     */
    std::string import_keybindings(std::string_view value) {
      if (value.starts_with('[') && value.ends_with(']')) {
        value = value.substr(1, value.size() - 2);
      }
      if (const auto last = value.find_last_not_of(" \t\r\n"); last != std::string_view::npos && last > 0 && value[last] == ',') {
        value = value.substr(0, last);
      }
      return std::format("[{}]", value);
    }

    /**
     * @brief Convert the legacy command reader's text and integer flags before validating the list.
     * @param value Raw global preparation commands from the configuration file.
     * @return Commands with recognized elevation flags stored as JSON booleans.
     * @throws std::invalid_argument If the value is not a JSON array.
     */
    nlohmann::json import_commands(std::string_view value) {
      auto commands = nlohmann::json::parse(value, nullptr, false);
      if (!commands.is_array()) {
        throw std::invalid_argument("Expected a list of preparation commands");
      }
      for (auto &command : commands) {
        if (!command.contains("elevated")) {
          continue;
        }
        auto &flag = command.at("elevated");
        if (flag == "true" || flag == "1" || (flag.is_number_integer() && flag == 1)) {
          flag = true;
        } else if (flag == "false" || flag == "0" || (flag.is_number_integer() && flag == 0)) {
          flag = false;
        }
      }
      return commands;
    }

    /**
     * @brief Preserve the signed low 32 bits read by the legacy integer parser.
     * @param value A startup setting, optionally surrounded by double quotes.
     * @return The decoded integer, including zero, or no value for non-hexadecimal input.
     */
    std::optional<int> legacy_hex_integer(std::string_view value) {
      if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
      }
      if (!value.starts_with("0x") || value.size() == 2 || value.find_first_not_of("0123456789abcdefABCDEF", 2) != std::string_view::npos) {
        return std::nullopt;
      }
      return util::from_hex<int>(value.substr(2));
    }

    /**
     * @brief Accept legacy syntax shared by configuration files and command-line overrides.
     * @param key Setting name.
     * @param value Text supplied at startup.
     * @return Validated setting in the same format as a Web UI save.
     */
    std::string startup_value(const std::string &key, const std::string &value) {
      if (key == "global_prep_cmd") {
        return setting_value(key, import_commands(value));
      }
      if (key == "keybindings") {
        return setting_value(key, import_keybindings(trim(value)));
      }
      const auto &definitions = setting_definitions();
      if (const auto rule = definitions.find(key); rule != definitions.end() && rule->at("type") == "integer") {
        if (const auto number = legacy_hex_integer(value); number.has_value()) {
          return setting_value(key, *number);
        }
      }
      return setting_value(key, value);
    }

    /**
     * @brief Load saved preferences without activating a packet limit the stream previously ignored.
     * @param key Stored setting name.
     * @param value Canonical text from the profile.
     * @return Effective setting for this invocation, leaving the stored value untouched.
     */
    std::string stored_value(const std::string &key, const std::string &value) {
      if (key == "packetsize") {
        int size = 0;
        const auto end = value.data() + value.size();
        if (const auto parsed = std::from_chars(value.data(), end, size); parsed.ec == std::errc {} && parsed.ptr == end && size > 0 && size < PACKETSIZE_MIN) {
          return "0";
        }
      }
      return setting_value(key, value);
    }

    /**
     * @brief Normalize imported values and report skipped keys without exposing their contents.
     * @param result Preferences accepted so far.
     * @param key Legacy option name.
     * @param value First nonempty value in the source.
     */
    void import_option(config_map_t &result, const std::string &key, std::string value) {
      if (key == "file_state" || key == "file_apps" || key == "credentials_file" || key == "flags") {
        result.try_emplace(key, std::move(value));
        return;
      }
      try {
        result.try_emplace(key, startup_value(key, value));
      } catch (const std::invalid_argument &) {
        sunshine.import_warnings.emplace_back(std::format("Cannot migrate setting '{}'. Original file retained.", key));
      }
    }

    /** @brief Resolve the three retired path options using the original app-data base directory. */
    fs::path import_path(config_map_t &settings, const config_map_t &command, const std::string &name, fs::path fallback) {
      auto old = settings.extract(name);
      if (const auto option = command.find(name); option != command.end()) {
        fallback = option->second;
      } else if (old && !old.mapped().empty()) {
        fallback = old.mapped();
      }
      return fallback.is_relative() ? platf::appdata() / fallback : fallback;
    }

    /**
     * @brief Require a complete account when the legacy file includes login data.
     * @param profile Profile to populate.
     * @param credentials Parsed state or separate credentials file.
     */
    void import_account(state_store::profile_t &profile, const document &credentials) {
      if (credentials.contains("username") || credentials.contains("salt") || credentials.contains("password")) {
        profile.account.emplace(credentials.at("username").get<std::string>(), credentials.at("salt").get<std::string>(), credentials.at("password").get<std::string>());
        if (profile.account->username.empty() || profile.account->salt.empty() || profile.account->hash.empty()) {
          throw state_store::storage_error("Incomplete Web UI credentials");
        }
      }
    }

    /** @brief Snapshot legacy settings, apps, account and pairings without writing to the originals. */
    state_store::profile_t import_profile(const fs::path &database, const fs::path &file, const config_map_t &command) {
      state_store::profile_t profile;
      profile.settings = import_settings(file);
      const auto state = import_path(profile.settings, command, "file_state", "sunshine_state.json");
      const auto account = import_path(profile.settings, command, "credentials_file", state);
      const auto apps = import_path(profile.settings, command, "file_apps", "apps.json");

      const auto legacy = fs::exists(state) ? read_legacy(state) : document::object();
      if (legacy.contains("root")) {
        profile.clients = document {{"root", legacy.at("root")}}.dump();
      }
      if (const fs::path preview(state.string() + ".sqlite3"); fs::exists(preview) && preview != database) {
        state_store::import_preview(preview, profile, true);
      }
      if (const fs::path previous_apps(apps.string() + ".sqlite3"); apps.parent_path() != state.parent_path() && previous_apps != database && fs::exists(previous_apps)) {
        state_store::import_preview(previous_apps, profile, false);
      }
      nvhttp::validate_clients(profile.clients);
      if (fs::exists(account)) {
        import_account(profile, account == state ? legacy : read_legacy(account));
      }

      if (fs::exists(apps)) {
        profile.catalog = read_legacy(apps);
        if (profile.catalog.value("sunshine-catalog", 1) != 1 || !profile.catalog.at("env").is_object()) {
          throw state_store::storage_error("Invalid application catalog");
        }
        profile.legacy_ids = proc::legacy_app_ids(profile.catalog);
        if (profile.catalog.contains("sunshine-catalog")) {
          profile.legacy_ids.clear();
        }
      } else {
        profile.catalog = initial_catalog();
      }
      return profile;
    }
  }  // namespace

  config_map_t parse_legacy_config(std::string_view contents) {
    config_map_t result;
    std::string key;
    std::string value;
    int depth = 0;
    size_t number = 0;
    while (!contents.empty()) {
      ++number;
      auto line = take_line(contents);
      if (line.empty() || line.front() == '#') {
        continue;
      }
      if (!key.empty() && starts_assignment(line)) {
        sunshine.import_warnings.emplace_back(std::format("Incomplete value in legacy setting '{}'", key));
        key.clear();
        value.clear();
        depth = 0;
      }
      if (key.empty()) {
        const auto equal = line.find('=');
        if (equal == std::string_view::npos || trim(line.substr(0, equal)).empty()) {
          sunshine.import_warnings.emplace_back(std::format("Cannot migrate configuration line {}", number));
          continue;
        }
        key = trim(line.substr(0, equal));
        line = trim(line.substr(equal + 1));
      }
      const std::string_view delimiters = key == "dd_mode_remapping" ? "{}" : "[]";
      value += strip_comment(line, delimiters, depth);
      if (value.starts_with(delimiters.front()) && depth > 0) {
        value += '\n';
        continue;
      }
      if (!value.empty()) {
        import_option(result, key, std::move(value));
      }
      key.clear();
      value.clear();
      depth = 0;
    }
    if (!key.empty()) {
      sunshine.import_warnings.emplace_back(std::format("Incomplete value in legacy setting '{}'", key));
    }
    return result;
  }

  std::filesystem::path database_for_config(const std::filesystem::path &file, const std::filesystem::path &directory) {
    if (standard_config_name(file)) {
      // Compare directories because the legacy file may be absent after migration.
      const auto parent = file.has_parent_path() ? file.parent_path() : fs::path {"."};
      std::error_code ec;
      if (parent == directory || fs::equivalent(parent, directory, ec)) {
        return directory / "sunshine.db";
      }
      if (ec == std::errc::no_such_file_or_directory) {
        // The configuration directory is created only after parsing the command line.
        const auto absolute = fs::absolute(file, ec);
        if (!ec && absolute.lexically_normal().parent_path() == directory) {
          return directory / "sunshine.db";
        }
      }
    }
    auto database = file;
    database += ".db";
    return database;
  }

  std::filesystem::path profile_database(const std::filesystem::path &database) {
    if (database.extension() != ".db" || fs::exists(database)) {
      return database;
    }

    auto preview = database;
    preview.replace_extension(".sqlite3");
    return fs::exists(preview) ? preview : database;
  }

  void log_import_warnings() {
    for (const auto &message : sunshine.import_warnings) {
      BOOST_LOG(warning) << message;
    }
    sunshine.import_warnings.clear();
  }

  config_map_t load_profile(const std::filesystem::path &database, const std::filesystem::path &file, const config_map_t &command) {
    state_store::initialize(database, [&database, &file, &command] {
      return import_profile(database, file, command);
    });
    auto settings = state_store::load_settings(database);
    for (const auto &[key, value] : command) {
      if (key != "file_state" && key != "file_apps" && key != "credentials_file") {
        settings.insert_or_assign(key, value);
      }
    }
    for (auto &[key, value] : settings) {
      if (key != "flags") {
        value = command.contains(key) ? startup_value(key, value) : stored_value(key, value);
      }
    }
    return settings;
  }
}  // namespace config
