/**
 * @file tests/unit/test_state_store.cpp
 * @brief Exercise SQLite migrations and shortcut stability against temporary on-disk databases.
 */

// test includes
#include "../state_store_test_utils.h"
#include "../tests_common.h"

// standard includes
#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>

// lib includes
#include <nlohmann/json.hpp>
#include <sqlite3.h>

// local includes
#include <src/state_store.h>

namespace {
  using json = nlohmann::ordered_json;
  namespace fs = std::filesystem;

  /**
   * @brief Create an isolated directory for each database fixture.
   */
  class StateStoreTest: public BaseTest {
  protected:
    /**
     * @brief Execute fixture SQL separately from the production connection.
     * @param sql Assertion query returning one integer.
     * @param setup Optional fixture change to apply before the query.
     * @return First column.
     */
    int query(const char *sql, const char *setup = nullptr) const {
      sqlite3 *raw = nullptr;
      const auto utf8 = database.u8string();
      const std::string filename(utf8.begin(), utf8.end());
      const auto result = sqlite3_open(filename.c_str(), &raw);
      const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, &sqlite3_close);
      EXPECT_EQ(result, SQLITE_OK);
      if (setup) {
        EXPECT_EQ(sqlite3_exec(db.get(), setup, nullptr, nullptr, nullptr), SQLITE_OK);
      }
      sqlite3_stmt *stmt = nullptr;
      const auto prepared = sqlite3_prepare_v2(db.get(), sql, -1, &stmt, nullptr);
      const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, &sqlite3_finalize);
      EXPECT_EQ(prepared, SQLITE_OK);
      if (!statement) {
        return -1;
      }
      EXPECT_EQ(sqlite3_step(statement.get()), SQLITE_ROW);
      return sqlite3_column_int(statement.get(), 0);
    }

    const test_utils::ScopedStateDirectory directory;  ///< Owns the local database directory for this test.
    const fs::path state = directory.path / "state.json";  ///< Legacy file.
    const fs::path database = directory.path / "state.json.sqlite3";  ///< SQLite fixture.
  };
}  // namespace

TEST_F(StateStoreTest, FreshIdsSurviveReorderRenameArtworkAndReopen) {
  auto catalog = json::parse(R"({"apps":[{"name":"A"},{"name":"B"}]})");
  EXPECT_TRUE(state_store::assign_ids(database, catalog));
  auto &apps = catalog.at("apps");
  EXPECT_EQ(apps[0]["sunshine-id"], 1);
  EXPECT_EQ(apps[1]["sunshine-id"], 2);
  apps[0]["name"] = "Z";
  apps[0]["image-path"] = "new.png";
  std::swap(apps[0], apps[1]);
  EXPECT_FALSE(state_store::assign_ids(database, catalog));
  EXPECT_EQ(apps[1]["sunshine-id"], 1);
  apps.erase(0);
  apps.push_back({{"name", "B"}});
  EXPECT_TRUE(state_store::assign_ids(database, catalog));
  EXPECT_EQ(apps[1]["sunshine-id"], 3);
}

TEST_F(StateStoreTest, ImportPreservesLargeHashesAndSkipsOccupiedSequenceValues) {
  auto catalog = json::parse(R"({"apps":[{"name":"A"},{"name":"B"}]})");
  EXPECT_TRUE(state_store::assign_ids(database, catalog, std::array {std::numeric_limits<int>::max(), 3}));
  auto &apps = catalog.at("apps");
  apps.push_back({{"name", "C"}});
  EXPECT_TRUE(state_store::assign_ids(database, catalog));
  EXPECT_EQ(apps[0]["sunshine-id"], std::numeric_limits<int>::max());
  EXPECT_EQ(apps[1]["sunshine-id"], 3);
  EXPECT_EQ(apps[2]["sunshine-id"], 4);
}

TEST_F(StateStoreTest, AllocationCannotTakeALaterLegacyShortcut) {
  auto catalog = json::parse(R"({"apps":[{"name":"New"},{"name":"Old"}]})");
  ASSERT_TRUE(state_store::assign_ids(database, catalog, std::array {0, 1}));
  EXPECT_EQ(catalog.at("apps").at(0).at("sunshine-id"), 2);
  EXPECT_EQ(catalog.at("apps").at(1).at("sunshine-id"), 1);
}

TEST_F(StateStoreTest, InvalidCatalogRollsBackReservations) {
  state_store::migrate(database, 2);
  for (const auto &invalid : {"1", "0", "-1", "2147483648", "1.5", "null", "\"1\""}) {
    auto catalog = json::parse(std::string(R"({"apps":[{"sunshine-id":1},{"sunshine-id":)") + invalid + "}]}");
    EXPECT_THROW(state_store::assign_ids(database, catalog), std::invalid_argument);
    EXPECT_EQ(query("SELECT COUNT(*) FROM applications"), 0);
  }
  auto incomplete = json::parse(R"({"apps":[{},{}]})");
  EXPECT_THROW(state_store::assign_ids(database, incomplete, std::array {123}), std::invalid_argument);
  EXPECT_EQ(query("SELECT COUNT(*) FROM applications"), 0);
  auto invalid = json::parse(R"({"apps":{}})");
  EXPECT_THROW(state_store::assign_ids(database, invalid), std::invalid_argument);
}

TEST_F(StateStoreTest, UpgradeAndDowngradeRetainClientsAndIds) {
  state_store::migrate(database, 1);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations", "INSERT INTO applications(client_id) VALUES(808)"), 1);
  state_store::save_clients(state, R"({"root":{"uniqueid":"host"}})");
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  state_store::migrate(database, 1);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 1);
  EXPECT_EQ(query("SELECT client_id FROM applications"), 808);
  EXPECT_EQ(json::parse(state_store::load_clients(state))["root"]["uniqueid"], "host");
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
}

TEST_F(StateStoreTest, FailedUpgradePreservesPriorSchemaAndCanBeRetried) {
  state_store::migrate(database, 1);
  EXPECT_EQ(query("SELECT COUNT(*) FROM applications", "INSERT INTO applications(client_id) VALUES(7),(7)"), 2);
  EXPECT_THROW(state_store::migrate(database, 2), state_store::storage_error);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 1);
  EXPECT_EQ(query("SELECT COUNT(*) FROM applications"), 2);
  EXPECT_EQ(query("SELECT COUNT(*) FROM applications", "UPDATE applications SET client_id=8 WHERE id=2"), 2);
  state_store::migrate(database, 2);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations", "INSERT INTO migrations VALUES(3)"), 3);
  EXPECT_THROW(state_store::migrate(database, 2), state_store::storage_error);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 3);
}

TEST_F(StateStoreTest, LegacyStateImportsOnlyPairingDataAndDoesNotReinstateRemovedClients) {
  const auto original = json::parse(R"({"username":"test","root":{"uniqueid":"host","named_devices":[{"name":"old","uuid":"device","cert":"fixture","enabled":false}]}})");
  std::ofstream(state) << original.dump();
  const auto imported = json::parse(state_store::load_clients(state));
  EXPECT_EQ(nlohmann::json(imported.at("root")), nlohmann::json(original.at("root")));
  EXPECT_FALSE(imported.contains("username"));
  const auto credentials = json::parse(std::ifstream(state));
  EXPECT_EQ(credentials.at("username"), "test");
  EXPECT_FALSE(credentials.contains("root"));
  state_store::save_clients(state, R"({"root":{"uniqueid":"host","named_devices":[]}})");
  EXPECT_TRUE(json::parse(state_store::load_clients(state)).at("root").at("named_devices").empty());
  ASSERT_TRUE(fs::remove(database));
  EXPECT_EQ(state_store::load_clients(state), "{}");
}

TEST_F(StateStoreTest, InvalidImportCanBeRepairedAndRetried) {
  std::ofstream(state) << "{broken";
  EXPECT_THROW(state_store::load_clients(state), json::parse_error);
  state_store::replace_file(state, R"({"root":{"uniqueid":"original"}})");
  const auto reject = [](const std::string &) {
    throw std::invalid_argument("Invalid client");
  };
  EXPECT_THROW(state_store::load_clients(state, reject), std::invalid_argument);
  EXPECT_TRUE(json::parse(std::ifstream(state)).contains("root"));
  EXPECT_EQ(state_store::load_clients(state), R"({"root":{"uniqueid":"original"}})");
  std::ofstream(state) << R"({"root":{"uniqueid":"restored"}})";
  EXPECT_THROW(state_store::load_clients(state), state_store::storage_error);
  EXPECT_EQ(json::parse(std::ifstream(state)).at("root").at("uniqueid"), "restored");
  EXPECT_THROW(state_store::replace_file(directory.path / "missing.json", "{}"), fs::filesystem_error);
}
