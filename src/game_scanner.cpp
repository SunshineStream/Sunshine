/**
 * @file src/game_scanner.cpp
 * @brief Read launcher metadata without running games or changing the application list.
 */

// standard includes
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iomanip>
#include <istream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// lib includes
#include <lizardbyte/common/env.h>
#include <nlohmann/json.hpp>

// local includes
#include "game_scanner.h"

namespace game_scanner {
  namespace {
    namespace fs = std::filesystem;

    /**
     * @brief Launcher metadata offered for review in the application editor.
     */
    struct game_t {
      std::string uri;  ///< Launch URI constructed from validated identifiers.
      std::string name;  ///< Display title from the launcher.
    };

    /**
     * @brief Parse a decimal Steam manifest field without accepting a partial number.
     * @param value Decimal digits.
     * @return Parsed value or zero for missing, invalid or out-of-range input.
     */
    std::uint32_t steam_number(std::string_view value) {
      std::uint32_t number {};
      const auto end = value.data() + value.size();
      const auto result = std::from_chars(value.data(), end, number);
      return result.ec == std::errc {} && result.ptr == end ? number : 0;
    }

    /**
     * @brief Collect top-level AppState values without treating nested depot metadata as game details.
     * @param input Steam KeyValues stream positioned after the opening brace.
     * @return Fields keyed by name, or an empty map for incomplete or malformed input.
     */
    std::map<std::string, std::string, std::less<>> steam_fields(std::istream &input) {
      std::map<std::string, std::string, std::less<>> fields;
      int depth = 1;
      while (depth > 0) {
        input >> std::ws;
        if (input.peek() == '}') {
          input.get();
          --depth;
          continue;
        }
        std::string key;
        if (input.peek() != '"' || !(input >> std::quoted(key) >> std::ws)) {
          return {};
        }
        if (input.peek() == '{') {
          input.get();
          ++depth;
          continue;
        }
        std::string value;
        if (input.peek() != '"' || !(input >> std::quoted(value))) {
          return {};
        }
        if (depth == 1) {
          fields.try_emplace(std::move(key), std::move(value));
        }
      }
      return fields;
    }

    /**
     * @brief Match a Steam manifest to its filename and installed state.
     * @param path Path to an appmanifest file.
     * @param data Contents of the manifest.
     * @return The installed game, if present.
     */
    std::optional<game_t> steam_game(const fs::path &path, std::string data) {
      std::istringstream input(std::move(data));
      std::string key;
      if (char brace; !(input >> std::quoted(key) >> brace) || key != "AppState" || brace != '{') {
        return std::nullopt;
      }

      auto fields = steam_fields(input);
      constexpr unsigned fully_installed = 4;
      const auto app_id = steam_number(fields["appid"]);
      if (!app_id || !(steam_number(fields["StateFlags"]) & fully_installed) || path.filename() != std::format("appmanifest_{}.acf", app_id)) {
        return std::nullopt;
      }
      return game_t {std::format("steam://rungameid/{}", app_id), fields["name"]};
    }

    /**
     * @brief Restrict Epic URI components to unreserved identifier characters.
     * @param id Value supplied by the manifest.
     * @return True for a nonempty identifier that cannot add arguments or change the URI structure.
     */
    bool valid_epic_id(std::string_view id) {
      return !id.empty() && id.size() <= 256 &&
             id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string_view::npos;
    }

    /**
     * @brief Build a launch URI from an Epic launcher or per-game manifest.
     * @param path Path to the item or mancpn file.
     * @param data JSON contents of the manifest.
     * @return Game details if the required identifiers are present and valid.
     */
    std::optional<game_t> epic_game(const fs::path &path, const std::string &data) {
      const auto item = nlohmann::json::parse(data, nullptr, false);
      if (!item.is_object() || item.value("bIsIncompleteInstall", false)) {
        return std::nullopt;
      }

      const auto catalog = item.value("CatalogNamespace", "");
      const auto product = item.value("CatalogItemId", "");
      const auto app = item.value("AppName", "");
      if (!valid_epic_id(catalog) || !valid_epic_id(product) || !valid_epic_id(app)) {
        return std::nullopt;
      }

      auto name = item.value("DisplayName", "");
      if (name.empty() && path.extension() == ".mancpn") {
        name = path.parent_path().parent_path().filename().string();
      }
      return game_t {std::format("com.epicgames.launcher://apps/{}%3A{}%3A{}?action=launch&silent=true", catalog, product, app), name};
    }

    /**
     * @brief Read a bounded manifest from a regular file, skipping symbolic links.
     * @param entry Directory entry selected for inspection.
     * @return Parsed game or no value if this entry cannot be used.
     */
    std::optional<game_t> read_manifest(const fs::directory_entry &entry) {
      const auto &path = entry.path();
      const auto ext = path.extension();
      const bool steam = ext == ".acf" && path.filename().string().starts_with("appmanifest_");
      if (const bool epic = ext == ".item" || (ext == ".mancpn" && path.parent_path().filename() == ".egstore"); !steam && !epic) {
        return std::nullopt;
      }

      std::error_code ec;
      if (!fs::is_regular_file(entry.symlink_status(ec))) {
        return std::nullopt;
      }
      constexpr std::uintmax_t max_bytes = 1024 * 1024;
      const auto size = entry.file_size(ec);
      if (ec || size == 0 || size > max_bytes) {
        return std::nullopt;
      }
      std::ifstream file(path, std::ios::binary);
      std::string data(size, '\0');
      if (!file.read(data.data(), static_cast<std::streamsize>(size))) {
        return std::nullopt;
      }
      return steam ? steam_game(path, std::move(data)) : epic_game(path, data);
    }

    /**
     * @brief Isolate malformed manifests and validate titles with the response serializer.
     * @param entry Candidate manifest in the selected directory.
     * @return Game with a nonblank UTF-8 title, or no value for an unusable entry.
     */
    std::optional<game_t> validated_game(const fs::directory_entry &entry) {
      try {
        auto game = read_manifest(entry);
        if (!game || game->name.size() > 512 || game->name.find_first_not_of(' ') == std::string::npos || std::ranges::any_of(game->name, [](unsigned char c) {
              return c < 32 || c == 127;
            })) {
          return std::nullopt;
        }
        // Steam and directory names can contain bytes that JSON cannot encode.
        static_cast<void>(nlohmann::json(game->name).dump());
        return game;
      } catch (const nlohmann::json::type_error &) {
        return std::nullopt;
      } catch (const std::filesystem::filesystem_error &) {
        return std::nullopt;
      }
    }
  }  // namespace

  games_t scan(const std::filesystem::path &directory) {
    games_t games;
    for (const auto &entry : fs::directory_iterator(directory)) {
      if (auto game = validated_game(entry)) {
        games.try_emplace(std::move(game->uri), std::move(game->name));
      }
    }
    return games;
  }

  std::vector<std::filesystem::path> default_directories() {
    using lizardbyte::common::get_env;
#ifdef _WIN32
    return {
      fs::path(get_env("ProgramFiles(x86)")) / "Steam/steamapps",
      fs::path(get_env("ProgramFiles")) / "Steam/steamapps",
      fs::path(get_env("ProgramData")) / "Epic/EpicGamesLauncher/Data/Manifests",
    };
#else
    const fs::path home = get_env("HOME");
  #ifdef __APPLE__
    const auto support = home / "Library/Application Support";
    return {
      support / "Steam/steamapps",
      support / "Epic/EpicGamesLauncher/Data/Manifests",
    };
  #else
    const fs::path data = get_env("XDG_DATA_HOME");
    return {
      (data.is_absolute() ? data : home / ".local/share") / "Steam/steamapps",
      home / ".steam/steam/steamapps",
      home / ".var/app/com.valvesoftware.Steam/data/Steam/steamapps",
      home / "snap/steam/common/.local/share/Steam/steamapps",
    };
  #endif
#endif
  }

  games_t scan_libraries(const std::vector<std::filesystem::path> &directories) {
    games_t games;
    for (const auto &directory : directories) {
      if (!directory.is_absolute() || directory.native().contains(fs::path::value_type {})) {
        continue;
      }
      try {
        games.merge(scan(directory));
      } catch (const fs::filesystem_error &) {
        // A launcher may be absent or an external library may be disconnected.
        continue;
      }
    }
    return games;
  }
}  // namespace game_scanner
