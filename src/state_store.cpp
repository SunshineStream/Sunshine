/**
 * @file src/state_store.cpp
 * @brief Transactional SQLite storage for application IDs and paired clients.
 */

// standard includes
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>

// lib includes
#include <boost/filesystem/operations.hpp>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#ifdef _WIN32
  // lib includes
  #include <Windows.h>
#endif

// local includes
#include "state_store.h"

namespace state_store {
  namespace fs = std::filesystem;

  namespace {
    constexpr int current_version = 2;  ///< Latest supported database schema.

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
       * @param value Integer value.
       */
      void bind(int value) const {
        check(sqlite3_db_handle(handle.get()), sqlite3_bind_int(handle.get(), 1, value));
      }

      /**
       * @brief Bind a serialized document.
       * @param value Document contents.
       */
      void bind(const std::string &value) const {
        check(sqlite3_db_handle(handle.get()), sqlite3_bind_text(handle.get(), 1, value.c_str(), -1, SQLITE_TRANSIENT));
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
       * @brief Read the serialized document in the first column.
       * @return Document text.
       */
      std::string text() const {
        const auto *value = sqlite3_column_text(handle.get(), 0);
        if (!value) {
          throw storage_error("Missing Sunshine state");
        }
        return reinterpret_cast<const char *>(value);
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
      if (version < 2 && target == 2) {
        // Never silently remap ambiguous shortcuts when upgrading.
        execute(db,
                "CREATE UNIQUE INDEX application_client_id ON applications(client_id);"
                "INSERT INTO migrations VALUES (2)");
      } else if (version == 2 && target == 1) {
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
      check(raw, result);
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
     * @brief Locate the database alongside the configured state file.
     * @param file Legacy state file.
     * @return Database path.
     */
    fs::path database_path(fs::path file) {
      file += ".sqlite3";
      return file;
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
  }  // namespace

  void migrate(const std::filesystem::path &database, int version) {
    auto db = transaction(database, version);
    execute(db.get(), "COMMIT");
  }

  bool assign_ids(const std::filesystem::path &database, nlohmann::ordered_json &catalog, std::span<const int> legacy_ids) {
    auto &apps = catalog.at("apps");
    if (!apps.is_array()) {
      throw std::invalid_argument("Expected an application list");
    }
    if (!legacy_ids.empty() && legacy_ids.size() != apps.size()) {
      throw std::invalid_argument("Expected one legacy ID per application");
    }
    auto db = transaction(database);
    std::set<int> used;
    bool changed = false;
    for (const auto &app : apps) {
      if (app.contains("sunshine-id")) {
        const auto &value = app.at("sunshine-id");
        if (!value.is_number_integer() || value < 1 || value > std::numeric_limits<int>::max() || !used.insert(value.get<int>()).second) {
          throw std::invalid_argument("Invalid or duplicate Sunshine application ID");
        }
        reserve(db.get(), value.get<int>());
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
        reserve(db.get(), id);
        app["sunshine-id"] = id;
      }
    }
    for (auto &app : apps) {
      if (!app.contains("sunshine-id")) {
        app["sunshine-id"] = allocate(db.get());
      }
    }
    execute(db.get(), "COMMIT");
    return changed;
  }

  void replace_file(const std::filesystem::path &file, const std::string &contents) {
    const auto destination = fs::canonical(file);
    const auto folder = destination.parent_path() / boost::filesystem::unique_path("sunshine-%%%%%%%%%%%%%%%%.tmp").string();
    if (!fs::create_directory(folder)) {
      throw storage_error("Cannot reserve temporary Sunshine directory");
    }
    const auto temp = folder / "data";
    try {
#ifndef _WIN32
      fs::permissions(folder, fs::perms::owner_all);
#endif
      std::ofstream out(temp, std::ios::binary);
      out.exceptions(std::ios::failbit | std::ios::badbit);
      out << contents;
      out.close();
#ifdef _WIN32
      // Preserve the access control list of the configuration being replaced.
      if (!ReplaceFileW(destination.c_str(), temp.c_str(), nullptr, 0, nullptr, nullptr)) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), "Replacing Sunshine configuration");
      }
#else
      fs::permissions(temp, fs::status(destination).permissions() & (fs::perms::owner_all | fs::perms::group_all | fs::perms::others_all));
      fs::rename(temp, destination);
#endif
    } catch (...) {
      std::error_code ec;
      fs::remove(temp, ec);
      fs::remove(folder, ec);
      throw;
    }
    std::error_code ec;
    fs::remove(folder, ec);
  }

  std::string load_clients(const std::filesystem::path &file, const std::function<void(const std::string &)> &validate) {
    auto db = transaction(database_path(file));
    std::string contents;
    {
      statement_t query(db.get(), "SELECT document FROM pairing WHERE id=1");
      if (query.step()) {
        contents = query.text();
      }
    }

    const bool needs_import = contents.empty();
    std::optional<nlohmann::ordered_json> legacy;
    if (fs::exists(file)) {
      std::ifstream input(file);
      auto document = nlohmann::ordered_json::parse(input);
      if (document.contains("root")) {
        const auto candidate = nlohmann::ordered_json {{"root", document.at("root")}}.dump();
        if (!needs_import && candidate != contents) {
          throw storage_error("Conflicting JSON and SQLite pairing state. Restore a matching backup.");
        }
        contents = candidate;
        document.erase("root");
        legacy = std::move(document);
      }
    }

    if (contents.empty()) {
      contents = "{}";
    }
    if (validate) {
      validate(contents);
    }
    if (needs_import) {
      write_clients(db.get(), contents);
    }
    execute(db.get(), "COMMIT");

    // Only retire the old trust list after the transaction is durable. A restart
    // between these operations reuses SQLite and finishes the interrupted cleanup.
    if (legacy) {
      replace_file(file, legacy->dump(4) + "\n");
    }
    return contents;
  }

  void save_clients(const std::filesystem::path &file, const std::string &contents) {
    auto db = transaction(database_path(file));
    write_clients(db.get(), contents);
    execute(db.get(), "COMMIT");
  }
}  // namespace state_store
