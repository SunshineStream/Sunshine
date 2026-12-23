/**
 * @file src/state_store.cpp
 * @brief Transactional storage for the active Sunshine profile.
 */

// standard includes
#include <limits>
#include <memory>
#include <set>

// lib includes
#include <sqlite3.h>

// local includes
#include "state_store.h"

namespace state_store {
  namespace fs = std::filesystem;

  namespace {
    constexpr int current_version = 3;  ///< Latest supported database schema.

    /**
     * @brief Report a database error without logging bound values.
     * @param db Open database.
     * @param result SQLite return code.
     */
    void check(sqlite3 *db, int result) {
      if (result != SQLITE_OK) {
        throw storage_error(sqlite3_errmsg(db));
      }
    }

    /**
     * @brief Own a prepared statement for the duration of one operation.
     */
    class statement_t {
    public:
      /**
       * @brief Compile a fixed SQL statement.
       * @param db Open database.
       * @param sql Statement text.
       */
      statement_t(sqlite3 *db, const char *sql) {
        sqlite3_stmt *stmt = nullptr;
        check(db, sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr));
        handle.reset(stmt);
      }

      /**
       * @brief Bind an integer parameter.
       * @param index One-based parameter number.
       * @param value Integer value.
       */
      void bind(int value, int index = 1) const {
        check(sqlite3_db_handle(handle.get()), sqlite3_bind_int(handle.get(), index, value));
      }

      /**
       * @brief Bind text with an explicit byte length.
       * @param index One-based parameter number.
       * @param value Document contents.
       */
      void bind(const std::string_view value, int index = 1) const {
        check(sqlite3_db_handle(handle.get()), sqlite3_bind_text64(handle.get(), index, value.data(), value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
      }

      /**
       * @brief Advance to the next row, throwing on errors.
       * @return True when a row is available.
       */
      bool step() const {
        const int result = sqlite3_step(handle.get());
        if (result == SQLITE_DONE) {
          return false;
        }
        if (result != SQLITE_ROW) {
          throw storage_error(sqlite3_errmsg(sqlite3_db_handle(handle.get())));
        }
        return true;
      }

      /**
       * @brief Read the integer in the first column.
       * @return Integer result.
       */
      int number() const {
        return sqlite3_column_int(handle.get(), 0);
      }

      /**
       * @brief Read a text column.
       * @param column Zero-based column index.
       * @return Document text.
       */
      std::string text(int column = 0) const {
        const auto *value = sqlite3_column_text(handle.get(), column);
        if (!value) {
          throw storage_error("Missing Sunshine state");
        }
        return {reinterpret_cast<const char *>(value), static_cast<size_t>(sqlite3_column_bytes(handle.get(), column))};
      }

    private:
      std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> handle {nullptr, &sqlite3_finalize};  ///< Prepared operation.
    };

    /**
     * @brief Run a fixed schema or transaction command.
     * @param db Open database.
     * @param sql SQL commands.
     */
    void execute(sqlite3 *db, const char *sql) {
      check(db, sqlite3_exec(db, sql, nullptr, nullptr, nullptr));
    }

    /**
     * @brief Initialize a database or migrate within the active transaction.
     * @details Preview databases use version 1 for shortcut IDs and pairing, and version 2
     * for the unique ID index. Version 3 stores the complete profile. Keep these steps
     * separate so existing databases can upgrade and downgrade without losing data.
     * @param db Open database.
     * @param target Requested version.
     */
    void apply_migrations(sqlite3 *db, int target) {
      execute(db, "CREATE TABLE IF NOT EXISTS migrations(version INTEGER PRIMARY KEY)");
      int version = 0;
      {
        statement_t query(db, "SELECT COALESCE(MAX(version), 0) FROM migrations");
        query.step();
        version = query.number();
      }
      if (version > current_version || target < 1 || target > current_version) {
        throw storage_error("Unsupported Sunshine database version");
      }
      if (version == 0) {
        execute(db,
                "CREATE TABLE applications(id INTEGER PRIMARY KEY AUTOINCREMENT, client_id INTEGER CHECK(client_id BETWEEN 1 AND 2147483647));"
                "CREATE TABLE pairing(id INTEGER PRIMARY KEY CHECK(id=1), document TEXT NOT NULL);"
                "INSERT INTO migrations VALUES (1)");
      }
      if (version < 2 && target >= 2) {
        // Never silently remap ambiguous shortcuts when upgrading.
        execute(db,
                "CREATE UNIQUE INDEX application_client_id ON applications(client_id);"
                "INSERT INTO migrations VALUES (2)");
      }
      if (version < 3 && target >= 3) {
        execute(db,
                "CREATE TABLE IF NOT EXISTS settings(name TEXT PRIMARY KEY NOT NULL,value TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS account(id INTEGER PRIMARY KEY CHECK(id=1),username TEXT NOT NULL,salt TEXT NOT NULL,hash TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS profile(id INTEGER PRIMARY KEY CHECK(id=1),environment TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS catalog(client_id INTEGER PRIMARY KEY,position INTEGER UNIQUE NOT NULL,definition TEXT NOT NULL);"
                "INSERT INTO migrations VALUES (3)");
      }
      if (version >= 3 && target < 3) {
        // Version 2 ignores the extra tables. Leave them intact for a lossless re-upgrade.
        execute(db, "DELETE FROM migrations WHERE version=3");
      }
      if (version >= 2 && target < 2) {
        execute(db,
                "DROP INDEX application_client_id;"
                "DELETE FROM migrations WHERE version=2");
      }
    }

    /**
     * @brief Begin an isolated write. Closing an uncommitted connection rolls back both schema and data.
     * @param path SQLite path.
     * @param version Target version.
     * @return Owning database handle.
     */
    auto transaction(const fs::path &path, int version = current_version) {
      sqlite3 *raw = nullptr;
      const auto utf8 = path.u8string();
      const std::string filename(utf8.begin(), utf8.end());
      const auto result = sqlite3_open_v2(filename.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
      std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
      if (!raw) {
        throw storage_error("Cannot allocate SQLite connection");
      }
      check(raw, result);
#ifndef _WIN32
      fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write);
#endif
      check(raw, sqlite3_busy_timeout(raw, 5000));
      execute(raw, "BEGIN IMMEDIATE");
      apply_migrations(raw, version);
      return db;
    }

    /**
     * @brief Reserve an existing protocol ID without advancing the sequence to the legacy hash.
     * @param db Active transaction.
     * @param id Positive client ID.
     */
    void reserve(sqlite3 *db, int id) {
      statement_t insert(db, "INSERT INTO applications(client_id) SELECT ?1 WHERE NOT EXISTS(SELECT 1 FROM applications WHERE client_id=?1)");
      insert.bind(id);
      insert.step();
    }

    /**
     * @brief Allocate a new protocol ID without recycling any shortcut, including deleted applications.
     * @param db Active transaction.
     * @return Positive 32-bit ID for GameStream.
     */
    int allocate(sqlite3 *db) {
      // Old hashes can occupy small numbers too. Never let a new app inherit one of them.
      do {
        execute(db, "INSERT INTO applications DEFAULT VALUES");
        const auto id = sqlite3_last_insert_rowid(db);
        if (id > std::numeric_limits<int>::max()) {
          throw std::overflow_error("No application IDs remaining");
        }
        execute(db, "UPDATE OR IGNORE applications SET client_id=id WHERE id=last_insert_rowid()");
        if (sqlite3_changes(db) != 0) {
          return static_cast<int>(id);
        }
      } while (true);
    }

    /**
     * @brief Replace the paired client snapshot inside a transaction.
     * @param db Open transaction.
     * @param contents Serialized snapshot.
     */
    void write_clients(sqlite3 *db, const std::string &contents) {
      statement_t write(db, "INSERT OR REPLACE INTO pairing(id,document) VALUES(1,?1)");
      write.bind(contents);
      write.step();
    }

    /**
     * @brief Reserve IDs before persisting a catalog.
     * @param db Current transaction.
     * @param catalog Ordered application definitions.
     * @param legacy_ids Shortcuts from the old catalog.
     * @return Whether any IDs were allocated.
     */
    bool reserve_ids(sqlite3 *db, nlohmann::ordered_json &catalog, std::span<const int> legacy_ids) {
      auto &apps = catalog.at("apps");
      if (!apps.is_array()) {
        throw std::invalid_argument("Expected an application list");
      }
      if (!legacy_ids.empty() && legacy_ids.size() != apps.size()) {
        throw std::invalid_argument("Expected one legacy ID per application");
      }
      std::set<int> used;
      bool changed = false;
      for (const auto &app : apps) {
        if (app.contains("sunshine-id")) {
          const auto &value = app.at("sunshine-id");
          if (!value.is_number_integer() || value < 1 || value > std::numeric_limits<int>::max() || !used.insert(value.get<int>()).second) {
            throw std::invalid_argument("Invalid or duplicate Sunshine application ID");
          }
          reserve(db, value.get<int>());
        }
      }
      // Reserve every imported ID before allocating any new ones. An early
      // collision must not claim a later entry's original client shortcut.
      for (size_t i = 0; i < apps.size(); ++i) {
        auto &app = apps.at(i);
        if (app.contains("sunshine-id")) {
          continue;
        }
        changed = true;
        const int id = legacy_ids.empty() ? 0 : legacy_ids[i];
        if (id > 0 && used.insert(id).second) {
          reserve(db, id);
          app["sunshine-id"] = id;
        }
      }
      for (auto &app : apps) {
        if (!app.contains("sunshine-id")) {
          app["sunshine-id"] = allocate(db);
        }
      }
      return changed;
    }

    /** @brief Insert validated preferences into a new or emptied settings table. */
    void write_settings(sqlite3 *db, const config::config_map_t &settings) {
      for (const auto &[key, value] : settings) {
        statement_t insert(db, "INSERT INTO settings(name,value) VALUES(?1,?2)");
        insert.bind(key);
        insert.bind(value, 2);
        insert.step();
      }
    }

    /** @brief Replace the account without modifying the paired clients. */
    void write_account(sqlite3 *db, const account_t &account) {
      statement_t write(db, "INSERT OR REPLACE INTO account VALUES(1,?1,?2,?3)");
      write.bind(account.username);
      write.bind(account.salt, 2);
      write.bind(account.hash, 3);
      write.step();
    }

    /** @brief Keep the ordering of environment definitions and applications. */
    void write_catalog(sqlite3 *db, const nlohmann::ordered_json &catalog) {
      statement_t profile(db, "INSERT OR REPLACE INTO profile VALUES(1,?1)");
      profile.bind(catalog.at("env").dump());
      profile.step();
      execute(db, "DELETE FROM catalog");
      int index = 0;
      for (auto app : catalog.at("apps")) {
        statement_t insert(db, "INSERT INTO catalog(client_id,position,definition) VALUES(?1,?2,?3)");
        insert.bind(app.at("sunshine-id").get<int>());
        insert.bind(index++, 2);
        app.erase("sunshine-id");
        insert.bind(app.dump(), 3);
        insert.step();
      }
    }

    /** @brief Reassemble the wire representation without exposing private profile data. */
    nlohmann::ordered_json read_catalog(sqlite3 *db) {
      using json = nlohmann::ordered_json;
      statement_t profile(db, "SELECT environment FROM profile WHERE id=1");
      if (!profile.step()) {
        throw storage_error("Sunshine profile has not been initialized");
      }
      json result {{"env", json::parse(profile.text())}, {"apps", json::array()}};
      statement_t query(db, "SELECT client_id, definition FROM catalog ORDER BY position");
      while (query.step()) {
        auto app = json::parse(query.text(1));
        app["sunshine-id"] = query.number();
        result["apps"].push_back(std::move(app));
      }
      return result;
    }
  }  // namespace

  void migrate(const std::filesystem::path &database, int version) {
    auto db = transaction(database, version);
    execute(db.get(), "COMMIT");
  }

  bool assign_ids(const std::filesystem::path &database, nlohmann::ordered_json &catalog, std::span<const int> legacy_ids) {
    auto db = transaction(database);
    const bool changed = reserve_ids(db.get(), catalog, legacy_ids);
    execute(db.get(), "COMMIT");
    return changed;
  }

  void initialize(const std::filesystem::path &database, boost::compat::function_ref<profile_t()> importer) {
    auto db = transaction(database);
    if (statement_t existing(db.get(), "SELECT 1 FROM profile WHERE id=1"); !existing.step()) {
      auto profile = importer();
      write_settings(db.get(), profile.settings);
      write_clients(db.get(), profile.clients);
      if (profile.account) {
        write_account(db.get(), *profile.account);
      }
      for (const auto id : profile.reserved_ids) {
        reserve(db.get(), id);
      }
      reserve_ids(db.get(), profile.catalog, profile.legacy_ids);
      write_catalog(db.get(), profile.catalog);
    }
    execute(db.get(), "COMMIT");
  }

  config::config_map_t load_settings(const std::filesystem::path &database) {
    auto db = transaction(database);
    config::config_map_t settings;
    statement_t query(db.get(), "SELECT name,value FROM settings");
    while (query.step()) {
      settings.try_emplace(query.text(), query.text(1));
    }
    execute(db.get(), "COMMIT");
    return settings;
  }

  void save_settings(const std::filesystem::path &database, const config::config_map_t &settings) {
    auto db = transaction(database);
    execute(db.get(), "DELETE FROM settings WHERE name <> 'flags'");
    write_settings(db.get(), settings);
    execute(db.get(), "COMMIT");
  }

  bool set_if_missing(const std::filesystem::path &database, std::string_view key, std::string_view value) {
    auto db = transaction(database);
    statement_t insert(db.get(), "INSERT INTO settings(name,value) VALUES(?1,?2) ON CONFLICT(name) DO NOTHING");
    insert.bind(key);
    insert.bind(value, 2);
    insert.step();
    const bool changed = sqlite3_changes(db.get()) != 0;
    execute(db.get(), "COMMIT");
    return changed;
  }

  nlohmann::ordered_json load_catalog(const std::filesystem::path &database) {
    auto db = transaction(database);
    auto result = read_catalog(db.get());
    execute(db.get(), "COMMIT");
    return result;
  }

  void edit_catalog(const std::filesystem::path &database, boost::compat::function_ref<void(nlohmann::ordered_json &)> edit) {
    auto db = transaction(database);
    auto catalog = read_catalog(db.get());
    edit(catalog);
    reserve_ids(db.get(), catalog, {});
    write_catalog(db.get(), catalog);
    execute(db.get(), "COMMIT");
  }

  std::optional<account_t> load_account(const std::filesystem::path &database) {
    auto db = transaction(database);
    std::optional<account_t> account;
    if (statement_t query(db.get(), "SELECT username,salt,hash FROM account WHERE id=1"); query.step()) {
      account.emplace(query.text(), query.text(1), query.text(2));
    }
    execute(db.get(), "COMMIT");
    return account;
  }

  void save_account(const std::filesystem::path &database, const account_t &account) {
    auto db = transaction(database);
    write_account(db.get(), account);
    execute(db.get(), "COMMIT");
  }

  std::string load_clients(const std::filesystem::path &database) {
    auto db = transaction(database);
    statement_t query(db.get(), "SELECT document FROM pairing WHERE id=1");
    const auto result = query.step() ? query.text() : "{}";
    execute(db.get(), "COMMIT");
    return result;
  }

  void import_preview(const std::filesystem::path &database, profile_t &profile, bool read_pairing) {
    sqlite3 *raw = nullptr;
    const auto utf8 = database.u8string();
    const std::string filename(utf8.begin(), utf8.end());
    const auto result = sqlite3_open_v2(filename.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
    if (!raw || result != SQLITE_OK) {
      throw storage_error("Cannot open previous pairing database");
    }
    statement_t ids(db.get(), "SELECT client_id FROM applications WHERE client_id IS NOT NULL ORDER BY id");
    while (ids.step()) {
      profile.reserved_ids.push_back(ids.number());
    }
    if (read_pairing) {
      statement_t query(db.get(), "SELECT document FROM pairing WHERE id=1");
      if (query.step()) {
        const auto clients = query.text();
        if (profile.clients != "{}" && nlohmann::json::parse(clients) != nlohmann::json::parse(profile.clients)) {
          throw storage_error("Conflicting pairing backups. Restore a matching set before importing.");
        }
        profile.clients = clients;
      }
    }
  }

  void save_clients(const std::filesystem::path &database, const std::string &contents) {
    auto db = transaction(database);
    write_clients(db.get(), contents);
    execute(db.get(), "COMMIT");
  }
}  // namespace state_store
