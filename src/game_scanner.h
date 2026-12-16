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
}  // namespace game_scanner
