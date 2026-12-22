/**
 * @file src/game_scanner.h
 * @brief Discover installed games from launcher manifests.
 */
#pragma once

// standard includes
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace game_scanner {
  using games_t = std::map<std::string, std::string, std::less<>>;  ///< Titles indexed by launch URI.

  /**
   * @brief Read Steam and Epic Games manifests directly inside a selected host directory.
   *
   * @param directory Folder containing the manifests.
   * @return Game titles keyed by launch URI. Invalid and incomplete manifests are skipped.
   * @throws std::filesystem::filesystem_error If the directory cannot be enumerated.
   */
  games_t scan(const std::filesystem::path &directory);

  /**
   * @brief Return conventional Steam and Epic manifest folders for the host account.
   * @return Candidate folders, including locations where a launcher may not be installed.
   */
  std::vector<std::filesystem::path> default_directories();

  /**
   * @brief Combine installed titles from available library folders without recursing.
   * @param directories Absolute manifest directory paths in preference order.
   * @return One title per launch URI, skipping inaccessible or missing libraries.
   */
  games_t scan_libraries(const std::vector<std::filesystem::path> &directories);
}  // namespace game_scanner
