/**
 * @file src/state_store_migrations.h
 * @brief Ordered SQLite schema changes for Sunshine profiles.
 */
#pragma once

// standard includes
#include <array>
#include <filesystem>
#include <span>

namespace state_store {
  /**
   * @brief SQL for one schema version, applied inside the profile transaction.
   */
  struct migration_t {
    const char *upgrade;  ///< Create this version from its predecessor.
    const char *downgrade;  ///< Restore the previous schema. The initial schema has no predecessor.
  };

  /**
   * @brief Append migrations in release order. The first entry is version 1.
   */
  inline constexpr std::array migrations {
    migration_t {
      "CREATE TABLE applications(id INTEGER PRIMARY KEY AUTOINCREMENT, client_id INTEGER CHECK(client_id BETWEEN 1 AND 2147483647));"
      "CREATE UNIQUE INDEX application_client_id ON applications(client_id);"
      "CREATE TABLE pairing(id INTEGER PRIMARY KEY CHECK(id=1), document TEXT NOT NULL);"
      "CREATE TABLE settings(name TEXT PRIMARY KEY NOT NULL,value TEXT NOT NULL);"
      "CREATE TABLE account(id INTEGER PRIMARY KEY CHECK(id=1),username TEXT NOT NULL,salt TEXT NOT NULL,hash TEXT NOT NULL);"
      "CREATE TABLE profile(id INTEGER PRIMARY KEY CHECK(id=1),environment TEXT NOT NULL);"
      "CREATE TABLE catalog(client_id INTEGER PRIMARY KEY,position INTEGER UNIQUE NOT NULL,definition TEXT NOT NULL);",
      nullptr
    }
  };

  /**
   * @brief Upgrade or downgrade a profile atomically.
   * @param database SQLite file.
   * @param version Target schema version, starting at 1.
   * @param steps Ordered schema changes available to this build.
   */
  void migrate(const std::filesystem::path &database, int version, std::span<const migration_t> steps = migrations);
}  // namespace state_store
