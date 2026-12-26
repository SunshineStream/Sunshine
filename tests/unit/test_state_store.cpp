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
#include <src/settings.h>
#include <src/state_store.h>
#include <src/state_store_migrations.h>

namespace {
  using json = nlohmann::ordered_json;
  namespace fs = std::filesystem;

  /** @brief Exercise the production runner with a reversible change that only exists in this fixture. */
  constexpr std::array test_migrations {
    state_store::migrations[0],
    state_store::migration_t {
      "CREATE INDEX test_settings_value ON settings(value);",
      "DROP INDEX test_settings_value;"
    }
  };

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
  state_store::migrate(database, 1);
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

TEST_F(StateStoreTest, FreshProfileHasOneCompleteInitialSchema) {
  state_store::initialize(database, [] {
    state_store::profile_t profile;
    profile.catalog = json::parse(R"({"env":{},"apps":[]})");
    return profile;
  });
  EXPECT_EQ(query("SELECT COUNT(*) FROM migrations"), 1);
  EXPECT_EQ(query("SELECT version FROM migrations"), 1);
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name IN ('applications','pairing','settings','account','profile','catalog')"), 6);
  EXPECT_EQ(query("SELECT COUNT(*) FROM pragma_index_list('applications') WHERE name='application_client_id' AND \"unique\"=1"), 1);
  EXPECT_THROW(state_store::migrate(database, 0), state_store::storage_error);
  EXPECT_THROW(state_store::migrate(database, 2), state_store::storage_error);
}

/** @brief Reject a negative stored version before indexing the migration steps. */
TEST_F(StateStoreTest, RejectsNegativeSchemaVersionWithoutChangingTheProfile) {
  state_store::save_settings(database, {{"port", "48888"}});
  ASSERT_EQ(query("SELECT version FROM migrations", "UPDATE migrations SET version = -1"), -1);
  EXPECT_THROW(state_store::migrate(database, 1), state_store::storage_error);
  EXPECT_EQ(query("SELECT version FROM migrations"), -1);
  EXPECT_EQ(query("SELECT value FROM settings WHERE name='port'"), 48888);
}

TEST_F(StateStoreTest, UpgradeAndDowngradeRetainClientsAndIds) {
  state_store::save_settings(database, {{"port", "48888"}});
  state_store::save_clients(database, R"({"root":{"uniqueid":"host"}})");
  EXPECT_EQ(query("SELECT client_id FROM applications", "INSERT INTO applications(client_id) VALUES(808)"), 808);
  const auto *index_count = "SELECT COUNT(*) FROM sqlite_master WHERE name='test_settings_value'";
  state_store::migrate(database, 2, test_migrations);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  EXPECT_EQ(query(index_count), 1);
  EXPECT_THROW(state_store::load_settings(database), state_store::storage_error);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  state_store::migrate(database, 1, test_migrations);
  EXPECT_EQ(query("SELECT COUNT(*) FROM migrations"), 1);
  EXPECT_EQ(query(index_count), 0);
  EXPECT_EQ(query("SELECT client_id FROM applications"), 808);
  EXPECT_EQ(state_store::load_settings(database).at("port"), "48888");
  EXPECT_EQ(json::parse(state_store::load_clients(database))["root"]["uniqueid"], "host");
  state_store::migrate(database, 2, test_migrations);
  EXPECT_EQ(query(index_count), 1);
}

TEST_F(StateStoreTest, FailedUpgradePreservesPriorSchemaAndCanBeRetried) {
  state_store::save_settings(database, {{"port", "48888"}});
  EXPECT_EQ(query("SELECT COUNT(*) FROM settings", "CREATE TRIGGER fail_record BEFORE INSERT ON migrations BEGIN SELECT RAISE(ABORT,'fail'); END"), 1);
  EXPECT_THROW(state_store::migrate(database, 2, test_migrations), state_store::storage_error);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 1);
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE name='test_settings_value'"), 0);
  EXPECT_EQ(query("SELECT value FROM settings WHERE name='port'", "DROP TRIGGER fail_record"), 48888);
  state_store::migrate(database, 2, test_migrations);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE name='test_settings_value'"), 1);
}

TEST_F(StateStoreTest, FailedDowngradeRetainsNewerSchemaAndCanBeRetried) {
  state_store::migrate(database, 2, test_migrations);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations", "CREATE TRIGGER fail_remove BEFORE DELETE ON migrations BEGIN SELECT RAISE(ABORT,'fail'); END"), 2);
  EXPECT_THROW(state_store::migrate(database, 1, test_migrations), state_store::storage_error);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 2);
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE name='test_settings_value'", "DROP TRIGGER fail_remove"), 1);
  state_store::migrate(database, 1, test_migrations);
  EXPECT_EQ(query("SELECT MAX(version) FROM migrations"), 1);
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE name='test_settings_value'"), 0);
}

TEST_F(StateStoreTest, RestartDoesNotRestoreDeletedClientsOrResetEdits) {
  const std::string original = R"({"root":{"uniqueid":"host","named_devices":[{"name":"paired"}]}})";
  std::ofstream(state) << original;
  const auto importer = [this] {
    state_store::profile_t profile;
    profile.clients = json::parse(std::ifstream(state)).dump();
    profile.account = {"user", "salt", "hash"};
    profile.settings = {{"port", "48765"}};
    profile.catalog = json::parse(R"({"env":{"X":"Y"},"apps":[{"name":"Desktop","prep-cmd":[{"do":"prepare"}]}]})");
    profile.legacy_ids = {98};
    return profile;
  };
  state_store::initialize(database, importer);
  EXPECT_EQ(state_store::load_clients(database), original);
  EXPECT_EQ(state_store::load_settings(database).at("port"), "48765");
  const auto catalog = state_store::load_catalog(database);
  EXPECT_EQ(catalog.at("env").at("X"), "Y");
  EXPECT_EQ(catalog.at("apps").front().at("sunshine-id"), 98);
  EXPECT_EQ(catalog.at("apps").front().at("prep-cmd").front().at("do"), "prepare");
  ASSERT_TRUE(state_store::load_account(database));
  EXPECT_EQ(state_store::load_account(database)->username, "user");
  state_store::save_account(database, {"changed", "salt", "new hash"});
  state_store::save_settings(database, {});
  state_store::save_clients(database, R"({"root":{"uniqueid":"host","named_devices":[]}})");
  state_store::edit_catalog(database, [](auto &current) {
    current.at("apps").clear();
  });
  state_store::initialize(database, importer);
  EXPECT_TRUE(state_store::load_settings(database).empty());
  EXPECT_TRUE(state_store::load_catalog(database).at("apps").empty());
  EXPECT_TRUE(json::parse(state_store::load_clients(database)).at("root").at("named_devices").empty());
  EXPECT_EQ(state_store::load_account(database)->username, "changed");
  EXPECT_EQ(json::parse(std::ifstream(state)).dump(), original);
}

TEST_F(StateStoreTest, InvalidCatalogRollsBackEntireProfileAndAllowsRetry) {
  state_store::profile_t profile;
  profile.settings = {{"port", "48765"}};
  profile.clients = R"({"root":{"uniqueid":"host"}})";
  profile.account = {"user", "salt", "hash"};
  profile.catalog = json::parse(R"({"env":{},"apps":[{"sunshine-id":7},{"sunshine-id":7}]})");
  const auto importer = [&profile] {
    return profile;
  };
  EXPECT_THROW(state_store::initialize(database, importer), std::invalid_argument);
  EXPECT_TRUE(state_store::load_settings(database).empty());
  EXPECT_FALSE(state_store::load_account(database));
  EXPECT_EQ(state_store::load_clients(database), "{}");
  EXPECT_THROW(state_store::load_catalog(database), state_store::storage_error);
  profile.catalog.at("apps").erase(1);
  state_store::initialize(database, importer);
  EXPECT_EQ(state_store::load_catalog(database), profile.catalog);
  EXPECT_EQ(state_store::load_clients(database), profile.clients);
  EXPECT_EQ(state_store::load_settings(database), profile.settings);
  EXPECT_THROW(state_store::edit_catalog(database, [](auto &current) {
                 current.at("apps").push_back({{"sunshine-id", 7}});
               }),
               std::invalid_argument);
  EXPECT_EQ(state_store::load_catalog(database), profile.catalog);
}

TEST_F(StateStoreTest, AllEditorDefaultsValidateAndRespectExplicitSettings) {
  config::config_map_t values {{"port", "48888"}};
  for (const auto &[name, rule] : config::setting_definitions().items()) {
    SCOPED_TRACE(name);
    EXPECT_TRUE(rule.at("overridable").is_boolean());
    EXPECT_TRUE(rule.at("type").is_string());
    EXPECT_NO_THROW(config::setting_value(name, rule.at("default")));
  }
  config::supply_defaults(values);
  EXPECT_EQ(values.at("port"), "48888");
  EXPECT_EQ(values.at("upnp"), "disabled");
  EXPECT_EQ(config::setting_value("upnp", true), "enabled");
  EXPECT_EQ(config::setting_value("min_log_level", "warning"), "3");
  EXPECT_EQ(config::setting_value("port", 47989), "47989");
  EXPECT_TRUE(config::validated_settings({{"upnp", nullptr}}).empty());
  EXPECT_THROW(config::setting_value("missing", ""), std::invalid_argument);
  EXPECT_THROW(config::setting_value("upnp", "maybe"), std::invalid_argument);
  EXPECT_THROW(config::setting_value("port", "48888x"), std::invalid_argument);
  EXPECT_THROW(config::setting_value("port", 65535), std::invalid_argument);
  EXPECT_THROW(config::setting_value("dd_mode_remapping", "{}"), std::invalid_argument);
  EXPECT_THROW(config::setting_value("global_prep_cmd", R"([{"do":false}])"), std::invalid_argument);
}

/** @brief Direct configuration requests must respect inclusive ranges and allowed strings. */
TEST(SettingsTest, ValidatesRangesAndChoicesBeforeSaving) {
  const auto settings = config::validated_settings({{"port", 1029}, {"minimum_fps_target", 1000.0}, {"origin_web_ui_allowed", "lan"}});
  EXPECT_EQ(settings.at("port"), "1029");
  EXPECT_EQ(settings.at("minimum_fps_target"), "1000.0");
  EXPECT_EQ(settings.at("origin_web_ui_allowed"), "lan");
  EXPECT_EQ(config::setting_value("port", 65514), "65514");
  EXPECT_EQ(config::setting_value("minimum_fps_target", 0), "0");
  EXPECT_THROW(config::validated_settings({{"port", 1028}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"port", "65515"}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"minimum_fps_target", -0.1}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"minimum_fps_target", "1000.1"}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"origin_web_ui_allowed", "invalid"}}), std::invalid_argument);
}

/** @brief Zero disables the packet limit. Active limits must be usable by the stream. */
TEST(SettingsTest, ValidatesPacketSizeBeforeSaving) {
  EXPECT_EQ(config::setting_value("packetsize", 0), "0");
  EXPECT_EQ(config::setting_value("packetsize", "0"), "0");
  EXPECT_EQ(config::setting_value("packetsize", config::PACKETSIZE_MIN), std::to_string(config::PACKETSIZE_MIN));
  EXPECT_EQ(config::setting_value("packetsize", config::PACKETSIZE_MAX), std::to_string(config::PACKETSIZE_MAX));
  for (const int size : {-1, 1, config::PACKETSIZE_MIN - 1, config::PACKETSIZE_MAX + 1}) {
    EXPECT_THROW(config::validated_settings({{"packetsize", size}}), std::invalid_argument);
    EXPECT_THROW(config::validated_settings({{"packetsize", std::to_string(size)}}), std::invalid_argument);
  }
  EXPECT_THROW(config::setting_value("port", 0), std::invalid_argument);
}

TEST_F(StateStoreTest, ImportsPreviousDatabaseWithoutReusingDeletedShortcuts) {
  EXPECT_EQ(query("SELECT COUNT(*) FROM applications",
                  "CREATE TABLE applications(id INTEGER PRIMARY KEY, client_id INTEGER);"
                  "CREATE TABLE pairing(id INTEGER PRIMARY KEY, document TEXT);"
                  "INSERT INTO applications(client_id) VALUES(2)"),
            1);
  const auto target = directory.path / "new.sqlite3";
  state_store::initialize(target, [this] {
    state_store::profile_t profile;
    state_store::import_preview(database, profile, true);
    profile.catalog = json::parse(R"({"env":{},"apps":[{"name":"New"}]})");
    return profile;
  });
  EXPECT_EQ(query("SELECT COUNT(*) FROM sqlite_master WHERE name='migrations'"), 0);
  EXPECT_GT(state_store::load_catalog(target).at("apps").front().at("sunshine-id").get<int>(), 2);
}
