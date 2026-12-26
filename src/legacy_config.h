/**
 * @file src/legacy_config.h
 * @brief One-time profile migration and startup settings.
 */
#pragma once

// standard includes
#include <filesystem>

// local includes
#include "config.h"

namespace config {
  /**
   * @brief Select one database for the standard configuration and a separate database per custom path.
   * @param file Configuration path supplied on the command line.
   * @param directory Sunshine's default configuration directory.
   * @return Preferred database path before checking for an existing profile.
   */
  std::filesystem::path database_for_config(const std::filesystem::path &file, const std::filesystem::path &directory);

  /**
   * @brief Reuse a preview profile in place when the current database name is absent.
   * @param database Preferred database path for the selected configuration.
   * @return Path to open without copying or renaming an active database.
   */
  std::filesystem::path profile_database(const std::filesystem::path &database);

  /**
   * @brief Read an old configuration for import, retaining the first nonempty value of each key.
   * @param contents Legacy file text.
   * @return Unvalidated preferences and legacy file locations.
   */
  config_map_t parse_legacy_config(std::string_view contents);

  /**
   * @brief Write skipped setting names to the configured log after logging starts.
   */
  void log_import_warnings();

  /**
   * @brief Read explicit preferences for startup and the Web UI without modifying the database.
   * @param database Active SQLite profile.
   * @return Saved settings with previously ignored packet limits represented as disabled.
   */
  config_map_t load_saved_settings(const std::filesystem::path &database);

  /**
   * @brief Import an uninitialized profile and load its preferences with transient command-line overrides.
   * @param database Active SQLite profile.
   * @param file Path to the old configuration, if present.
   * @param command Settings supplied on the command line.
   * @return Explicit preferences for this invocation.
   */
  config_map_t load_profile(const std::filesystem::path &database, const std::filesystem::path &file, const config_map_t &command);
}  // namespace config
