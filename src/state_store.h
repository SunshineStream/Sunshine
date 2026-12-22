/**
 * @file src/state_store.h
 * @brief Persistent settings, applications, credentials and paired clients.
 */
#pragma once

// standard includes
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <boost/compat/function_ref.hpp>
#include <nlohmann/json.hpp>

// local includes
#include "config.h"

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

  /** @brief A Web UI account. Only the password hash is stored. */
  struct account_t {
    std::string username;  ///< Login name.
    std::string salt;  ///< Random password salt.
    std::string hash;  ///< Salted password hash.
  };

  /** @brief Inputs collected exactly once while the new database is locked. */
  struct profile_t {
    /** @brief Start a profile with no imported preferences or identities. */
    profile_t() = default;

    /**
     * @brief Copy a profile for an independent import attempt.
     * @param other Source profile.
     */
    profile_t(const profile_t &other) = default;

    /**
     * @brief Transfer all imported state into the transaction.
     * @param other Source profile.
     */
    profile_t(profile_t &&other) noexcept = default;

    /**
     * @brief Replace this profile with a copy of another.
     * @param other Source profile.
     * @return This profile.
     */
    profile_t &operator=(const profile_t &other) = default;

    /**
     * @brief Replace this profile by taking ownership of another's state.
     * @param other Source profile.
     * @return This profile.
     */
    profile_t &operator=(profile_t &&other) noexcept = default;

    ~profile_t() = default;

    config::config_map_t settings;  ///< Explicit settings only.
    nlohmann::ordered_json catalog;  ///< Ordered application definitions and environment.
    std::vector<int> legacy_ids;  ///< Client shortcuts before migration.
    std::vector<int> reserved_ids;  ///< Previously assigned shortcuts, including removed applications.
    std::optional<account_t> account;  ///< Existing Web UI account, if any.
    std::string clients = "{}";  ///< Host identity and GameStream pairings.
  };

  /**
   * @brief Commit all imported state together or leave the database ready for a retry.
   * @param database SQLite file.
   * @param importer Called only when no profile has been committed.
   */
  void initialize(const std::filesystem::path &database, boost::compat::function_ref<profile_t()> importer);

  /**
   * @brief Load explicitly saved configuration values.
   * @param database SQLite file.
   * @return User preferences without runtime defaults or command-line overrides.
   */
  config::config_map_t load_settings(const std::filesystem::path &database);

  /**
   * @brief Replace preferences in one transaction.
   * @param database SQLite file.
   * @param settings Validated non-default preferences.
   */
  void save_settings(const std::filesystem::path &database, const config::config_map_t &settings);

  /**
   * @brief Save an automatic selection unless a preference already exists.
   * @param database SQLite file.
   * @param key Setting name.
   * @param value Setting value.
   * @return True if inserted.
   */
  bool set_if_missing(const std::filesystem::path &database, std::string_view key, std::string_view value);

  /**
   * @brief Load the application catalog in display order.
   * @param database SQLite file.
   * @return Environment and applications including stable IDs.
   */
  nlohmann::ordered_json load_catalog(const std::filesystem::path &database);

  /**
   * @brief Edit the catalog and reserve new shortcuts within the same transaction.
   * @param database SQLite file.
   * @param edit Mutation of an isolated catalog copy.
   */
  void edit_catalog(const std::filesystem::path &database, boost::compat::function_ref<void(nlohmann::ordered_json &)> edit);

  /**
   * @brief Retrieve Web UI authentication data.
   * @param database SQLite file.
   * @return No value for an unconfigured host.
   */
  std::optional<account_t> load_account(const std::filesystem::path &database);

  /**
   * @brief Replace only the Web UI account.
   * @param database SQLite file.
   * @param account Login and salted password hash.
   */
  void save_account(const std::filesystem::path &database, const account_t &account);

  /**
   * @brief Read host identity and client certificates.
   * @param database SQLite file.
   * @return Serialized GameStream state.
   */
  std::string load_clients(const std::filesystem::path &database);

  /**
   * @brief Read a pairing database created by a previous test build without modifying it.
   * @param database Existing SQLite file.
   * @param profile Receives previously reserved IDs and pairing data.
   * @param read_pairing Whether this database holds the host identity.
   */
  void import_preview(const std::filesystem::path &database, profile_t &profile, bool read_pairing);

  /**
   * @brief Persist GameStream identity and paired certificates.
   * @param database SQLite file.
   * @param contents Serialized GameStream state.
   */
  void save_clients(const std::filesystem::path &database, const std::string &contents);
}  // namespace state_store
