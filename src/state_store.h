/**
 * @file src/state_store.h
 * @brief Persistent Sunshine identities shared by the application list and GameStream.
 */
#pragma once

// standard includes
#include <filesystem>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>

// lib includes
#include <nlohmann/json_fwd.hpp>

namespace state_store {
  /**
   * @brief A database operation or configuration import could not be completed safely.
   */
  class storage_error final: public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
  };

  /**
   * @brief Upgrade or downgrade a Sunshine database without changing the saved identities.
   * @param database SQLite file.
   * @param version Target schema version.
   */
  void migrate(const std::filesystem::path &database, int version);

  /**
   * @brief Reserve stable GameStream IDs, preserving the IDs of existing installations.
   * @param database SQLite file.
   * @param catalog Editable application configuration.
   * @param legacy_ids Original IDs in catalog order during import. Zero or an empty span requests new IDs.
   * @return True if the caller must save newly assigned IDs in the configuration.
   */
  bool assign_ids(const std::filesystem::path &database, nlohmann::ordered_json &catalog, std::span<const int> legacy_ids = {});

  /**
   * @brief Atomically replace an existing configuration after a successful write.
   * @param file Configuration path.
   * @param contents Complete replacement data.
   */
  void replace_file(const std::filesystem::path &file, const std::string &contents);

  /**
   * @brief Import legacy paired clients once and return the persisted GameStream state.
   * @param file Configured state file, which can also contain Web UI credentials.
   * @param validate Decode and verify the snapshot before committing an import.
   * @return JSON containing only the GameStream root.
   */
  std::string load_clients(const std::filesystem::path &file, const std::function<void(const std::string &)> &validate = {});

  /**
   * @brief Persist GameStream identity and paired certificates.
   * @param file Configured state file.
   * @param contents Serialized GameStream state.
   */
  void save_clients(const std::filesystem::path &file, const std::string &contents);
}  // namespace state_store
