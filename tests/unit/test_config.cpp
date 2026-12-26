/**
 * @file tests/unit/test_config.cpp
 * @brief Tests for Sunshine configuration parsing, range validation, and persistence helpers.
 */

// test includes
#include "../state_store_test_utils.h"
#include "../tests_common.h"

// standard includes
#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

// local includes
#include <src/config.h>
#include <src/legacy_config.h>
#include <src/settings.h>
#include <src/state_store.h>
#include <src/utility.h>
#include <sunshine/update_defaults.h>

using namespace std::literals;

/**
 * @brief Preparation commands own their command strings and copy privilege settings.
 */
TEST(ConfigPrepCommandTest, PreservesCommandsAndElevationWithBothConstructors) {
  const config::prep_cmd_t paired {"launch"s, "undo"s, true};
  EXPECT_EQ(paired.do_cmd, "launch");
  EXPECT_EQ(paired.undo_cmd, "undo");
  EXPECT_TRUE(paired.elevated);

  const config::prep_cmd_t single {"launch-only"s, false};
  EXPECT_EQ(single.do_cmd, "launch-only");
  EXPECT_TRUE(single.undo_cmd.empty());
  EXPECT_FALSE(single.elevated);
}

TEST(ConfigParsingTest, ParsedEntriesOwnKeysAndSupportStringViewLookup) {
  std::string input = "encoder = software\nencoder = nvenc\n";
  const auto entries = config::parse_legacy_config(input);
  input.assign(input.size(), 'x');

  const std::string padded = "__encoder__";
  const auto key = std::string_view {padded}.substr(2, 7);
  const auto found = entries.find(key);
  ASSERT_NE(found, entries.end());
  EXPECT_EQ(found->second, "software");
  EXPECT_FALSE(entries.contains("missing"sv));
  EXPECT_EQ(entries.size(), 1);
}

/**
 * @brief Duplicate configuration keys retain their first nonempty entry.
 */
TEST(ConfigParsingTest, DuplicateKeysPreserveFirstValueAfterIgnoredEmptyEntry) {
  const auto entries = config::parse_legacy_config("encoder = software\nencoder = nvenc\noutput_name =\noutput_name = later\noutput_name = ignored\n");
  EXPECT_EQ(entries.at("encoder"), "software");
  EXPECT_EQ(entries.at("output_name"), "later");
  EXPECT_EQ(entries.size(), 2);
}

/** @brief Count physical lines across mixed endings and retain a final setting without a newline. */
TEST(ConfigParsingTest, CountsMixedLineEndingsInImportWarnings) {
  auto &warnings = config::sunshine.import_warnings;
  const auto before = warnings.size();
  const auto entries = config::parse_legacy_config("# header\r\n\rencoder = software\ninvalid\r\n\tport = 48001 ");
  ASSERT_EQ(warnings.size(), before + 1);
  EXPECT_EQ(warnings.back(), "Cannot migrate configuration line 4");
  warnings.resize(before);
  EXPECT_EQ(entries.at("encoder"), "software");
  EXPECT_EQ(entries.at("port"), "48001");
}

/** @brief Escaped quotes must not turn a hash or bracket inside a command into syntax. */
TEST(ConfigParsingTest, PreservesEscapedQuotesAndCommentsInCommands) {
  const auto entries = config::parse_legacy_config(R"(global_prep_cmd = [
    {"do":"echo \"#]\""}
  ] # outside
  port = 48001)");
  EXPECT_EQ(entries.at("global_prep_cmd"), R"([{"do":"echo \"#]\""}])");
  EXPECT_EQ(entries.at("port"), "48001");
}

TEST(ConfigDefaultsTest, UsesAutomaticGamepadSelection) {
  EXPECT_EQ(config::input.gamepad, "auto");
}

TEST(ConfigDefaultsTest, TreatsFp16SdrCapturesAsLinear) {
  EXPECT_FALSE(config::video.fp16_sdr_gamma_encoded);
}

TEST(ConfigDefaultsTest, PacesKmsCaptureOnTimer) {
  EXPECT_FALSE(config::video.kms_vblank_capture);
}

TEST(ConfigDefaultsTest, PreservesAmdEncoderNumericDefaults) {
  EXPECT_EQ(config::video.amd.amd_usage_h264, 1);
  EXPECT_EQ(config::video.amd.amd_usage_hevc, 1);
  EXPECT_EQ(config::video.amd.amd_usage_av1, 2);
  EXPECT_EQ(config::video.amd.amd_rc_h264, 3);
  EXPECT_EQ(config::video.amd.amd_rc_hevc, 1);
  EXPECT_EQ(config::video.amd.amd_rc_av1, 1);
  EXPECT_EQ(config::video.amd.amd_quality_h264, 0);
  EXPECT_EQ(config::video.amd.amd_quality_hevc, 5);
  EXPECT_EQ(config::video.amd.amd_quality_av1, 70);
  EXPECT_EQ(config::video.amd.amd_coder, 0);
}

using NvencPresetNameParam = std::pair<int, std::string_view>;

/**
 * @brief Parameterized coverage for FFmpeg's symbolic NVENC preset names.
 */
struct NvencPresetNameTest: testing::TestWithParam<NvencPresetNameParam> {};

TEST_P(NvencPresetNameTest, UsesStableSymbolicName) {
  const auto &[quality_preset, expected] = GetParam();

  EXPECT_EQ(expected, config::nv::ffmpeg_preset_from_quality(quality_preset));
}

INSTANTIATE_TEST_SUITE_P(
  NvencQualityPresets,
  NvencPresetNameTest,
  testing::Values(
    NvencPresetNameParam {1, "p1"sv},
    NvencPresetNameParam {2, "p2"sv},
    NvencPresetNameParam {3, "p3"sv},
    NvencPresetNameParam {4, "p4"sv},
    NvencPresetNameParam {5, "p5"sv},
    NvencPresetNameParam {6, "p6"sv},
    NvencPresetNameParam {7, "p7"sv}
  )
);

namespace {

  /**
   * @brief Fixture that redirects configuration persistence to a temporary file.
   */
  class ConfigPersistenceTest: public testing::Test {
  protected:
    /**
     * @brief Preserve the active config path and prepare an empty temporary path.
     */
    void SetUp() override {
      original_config_file_ = config::sunshine.database;
      original_gamepad_driver_ = config::input.gamepad_driver;
      original_gamepad_ = config::input.gamepad;
      config_file_ = directory.path / "sunshine.db";
      config::sunshine.database = config_file_.string();
      config::input.gamepad_driver.clear();
    }

    /**
     * @brief Remove the temporary file and restore the active config path.
     */
    void TearDown() override {
      config::sunshine.database = std::move(original_config_file_);
      config::input.gamepad_driver = std::move(original_gamepad_driver_);
      config::input.gamepad = std::move(original_gamepad_);
    }

    /**
     * @brief Get the temporary configuration file used by the test.
     *
     * @return Temporary configuration file path.
     */
    const std::filesystem::path &config_file() const {
      return config_file_;
    }

  private:
    test_utils::ScopedStateDirectory directory;  ///< Database directory owned by this test.
    std::filesystem::path config_file_;  ///< Temporary configuration file used by the test.
    std::string original_config_file_;  ///< Active configuration path restored after each test.
    std::string original_gamepad_driver_;  ///< Gamepad driver preference restored after each test.
    std::string original_gamepad_;  ///< Gamepad profile restored after each test.
  };

}  // namespace

/** @brief Invalid overrides must stop parsing before a custom profile is created. */
TEST_F(ConfigPersistenceTest, RejectsIncompleteOverridesBeforeOpeningCustomProfile) {
  std::string program = "sunshine";
  auto path = (config_file().parent_path() / "custom.conf").string();
  std::string valid = "port = 48800";
  for (std::string invalid : {" = 1", "port = \t"}) {
    std::array args {program.data(), path.data(), valid.data(), invalid.data()};
    EXPECT_EQ(config::parse(static_cast<int>(args.size()), args.data()), -1);
    EXPECT_EQ(config::sunshine.database, path + ".db");
    EXPECT_FALSE(std::filesystem::exists(config::sunshine.database));
  }
}

/** @brief Alternate spellings of the default configuration must reopen the same saved profile. */
TEST_F(ConfigPersistenceTest, ReopensDefaultDatabaseThroughEquivalentConfigPaths) {
  namespace fs = std::filesystem;
  const auto root = config_file().parent_path();
  const auto standard = root / "sunshine.conf";
  const auto other = root / "other";
  ASSERT_TRUE(fs::create_directory(other));
  state_store::save_settings(config_file(), {{"port", "48999"}});

  for (const auto &file : {standard, root / "." / "sunshine.conf", other / ".." / "sunshine.conf"}) {
    const auto database = config::database_for_config(file, root);
    ASSERT_EQ(database, config_file());
    const auto saved = state_store::load_settings(database);
    EXPECT_EQ(saved.at("port"), "48999");
  }
  EXPECT_FALSE(fs::exists(root / "sunshine.conf.db"));
  EXPECT_EQ(config::database_for_config(other / "sunshine.conf", root), other / "sunshine.conf.db");
  EXPECT_EQ(config::database_for_config(root / "gaming.conf", root), root / "gaming.conf.db");
  EXPECT_EQ(config::database_for_config("sunshine.conf", fs::current_path()), fs::current_path() / "sunshine.db");
  const auto fresh = fs::absolute(root) / "fresh";
  EXPECT_EQ(config::database_for_config(fresh / "." / "sunshine.conf", fresh), fresh / "sunshine.db");
}

/** @brief A case alias of the standard file must not import a second copy of the profile. */
TEST_F(ConfigPersistenceTest, MatchesConfigurationCaseOnTheHostFilesystem) {
  namespace fs = std::filesystem;
  const auto root = config_file().parent_path();
  const auto standard = root / "sunshine.conf";
  const auto alternate = root / "Sunshine.CONF";
#ifdef _WIN32
  EXPECT_EQ(config::database_for_config(alternate, root), config_file());
#endif
  EXPECT_EQ(config::database_for_config(root / "other" / "Sunshine.CONF", root), root / "other" / "Sunshine.CONF.db");
  std::ofstream(standard) << "port = 48888\n";
  ASSERT_TRUE(fs::exists(standard));
  state_store::save_settings(config_file(), {{"port", "48999"}});

  if (fs::exists(alternate)) {
    ASSERT_TRUE(fs::equivalent(standard, alternate));
    const auto database = config::database_for_config(alternate, root);
    ASSERT_EQ(database, config_file());
    EXPECT_EQ(state_store::load_settings(database).at("port"), "48999");
    ASSERT_TRUE(fs::remove(standard));
    EXPECT_EQ(config::database_for_config(alternate, root), config_file());
  } else {
    EXPECT_EQ(config::database_for_config(alternate, root), root / "Sunshine.CONF.db");
    std::ofstream(alternate) << "port = 47777\n";
    ASSERT_FALSE(fs::equivalent(standard, alternate));
    EXPECT_EQ(config::database_for_config(alternate, root), root / "Sunshine.CONF.db");
    ASSERT_TRUE(fs::remove(standard));
    ASSERT_TRUE(fs::remove(alternate));
    EXPECT_EQ(config::database_for_config(alternate, root), root / "Sunshine.CONF.db");
  }
}

/** @brief A preview profile stays authoritative until the user moves it to the new name. */
TEST_F(ConfigPersistenceTest, PrefersCurrentDatabaseAndReusesPreviewWithoutCopying) {
  const auto root = config_file().parent_path();
  for (const auto &path : {config_file(), root / "gaming.conf.db"}) {
    auto preview = path;
    preview.replace_extension(".sqlite3");
    EXPECT_EQ(config::profile_database(path), path);
    state_store::save_settings(preview, {{"port", "48888"}});
    EXPECT_EQ(config::profile_database(path), preview);
    EXPECT_FALSE(std::filesystem::exists(path));
    state_store::save_settings(path, {{"port", "48999"}});
    EXPECT_EQ(config::profile_database(path), path);
    const auto saved = state_store::load_settings(preview);
    EXPECT_EQ(saved.at("port"), "48888");
  }
}

TEST_F(ConfigPersistenceTest, ImportsCustomPathsOnceAndKeepsCommandLineOverridesTransient) {
  const auto root = config_file().parent_path();
  const auto legacy = root / "custom.conf";
  const auto state = root / "old.json";
  const auto apps = root / "applications.json";
  const auto credentials = root / "account.json";
  const auto original = std::format(
    "file_apps = {}\r\nfile_state = {}\r\ncredentials_file = {}\r\n"
    "port = 48800  # local\r\nupnp = yes\r\nunknown_option = secret\r\nfec_percentage = 101\r\n"
    "global_prep_cmd = [\n  {{\"do\":\"echo #1\"}}\n]\n",
    apps.string(),
    state.string(),
    credentials.string()
  );
  std::ofstream(legacy, std::ios::binary) << original;
  std::ofstream(state) << R"({"root":{"uniqueid":"original","named_devices":[]}})";
  std::ofstream(apps) << R"json({"env":{"NAME":"Desk"},"apps":[{"name":"$(NAME)","cmd":"launch"}]})json";
  std::ofstream(credentials) << R"({"username":"owner","password":"hash","salt":"old salt"})";
  const auto active = config::load_profile(config_file(), legacy, {{"port", "48900"}});
  EXPECT_EQ(active.at("port"), "48900");
  EXPECT_EQ(active.at("upnp"), "enabled");
  EXPECT_EQ(active.at("global_prep_cmd"), R"([{"do":"echo #1"}])");
  const auto saved = state_store::load_settings(config_file());
  EXPECT_EQ(saved.size(), 3U);
  EXPECT_EQ(saved.at("port"), "48800");
  const auto account = state_store::load_account(config_file());
  ASSERT_TRUE(account);
  EXPECT_EQ(account->username, "owner");
  EXPECT_EQ(account->hash, "hash");
  EXPECT_EQ(nlohmann::json::parse(state_store::load_clients(config_file())).at("root").at("uniqueid"), "original");
  const auto catalog = state_store::load_catalog(config_file());
  EXPECT_EQ(catalog.at("env").at("NAME"), "Desk");
  EXPECT_EQ(catalog.at("apps").front().at("name"), "$(NAME)");
  EXPECT_GT(catalog.at("apps").front().at("sunshine-id").get<int>(), 0);
  std::ifstream source(legacy, std::ios::binary);
  EXPECT_EQ(std::string(std::istreambuf_iterator<char>(source), {}), original);
  state_store::save_settings(config_file(), {{"port", "48999"}});
  std::ofstream(state) << "{broken";
  const auto reopened = config::load_profile(config_file(), legacy, {});
  ASSERT_EQ(reopened.size(), 1U);
  EXPECT_EQ(reopened.at("port"), "48999");
}

/** @brief The formatted display mapping in the guide must survive the one-time import. */
TEST_F(ConfigPersistenceTest, ImportsMultilineDisplayRemappingOnce) {
  const auto root = config_file().parent_path();
  const auto file = root / "old.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  std::ofstream(file) << R"(dd_mode_remapping = { # ignore this closing brace }
    "mixed": [
      {
        "requested_fps": "60",
        "final_refresh_rate": "119.95"
      }
    ],
    "resolution_only": [],
    "refresh_rate_only": []
  }
  port = 48001)";

  const auto settings = config::load_profile(config_file(), file, paths);
  EXPECT_EQ(settings.at("port"), "48001");
  const auto mapping = nlohmann::json::parse(settings.at("dd_mode_remapping"));
  EXPECT_EQ(mapping.at("mixed").at(0).at("final_refresh_rate"), "119.95");
  std::ofstream(file) << "port = 48002";
  EXPECT_EQ(config::load_profile(config_file(), file, paths), settings);
}

/** @brief A saved limit that streaming ignored must not prevent loading the rest of the profile. */
TEST_F(ConfigPersistenceTest, IgnoresInactiveStoredPacketLimits) {
  const auto root = config_file().parent_path();
  const auto file = root / "sunshine.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  config::load_profile(config_file(), file, paths);
  const config::config_map_t saved {{"packetsize", "199"}, {"port", "48800"}};
  state_store::save_settings(config_file(), saved);

  const auto settings = config::load_profile(config_file(), file, {});
  EXPECT_EQ(settings.at("packetsize"), "0");
  EXPECT_EQ(settings.at("port"), "48800");
  EXPECT_EQ(config::load_profile(config_file(), file, {{"packetsize", "200"}}).at("packetsize"), "200");
  EXPECT_THROW(config::load_profile(config_file(), file, {{"packetsize", "199"}}), std::invalid_argument);
  EXPECT_EQ(state_store::load_settings(config_file()), saved);

  state_store::save_settings(config_file(), {{"packetsize", "200"}});
  EXPECT_EQ(config::load_profile(config_file(), file, {}).at("packetsize"), "200");
  state_store::save_settings(config_file(), {{"packetsize", "1x"}});
  EXPECT_THROW(config::load_profile(config_file(), file, {}), std::invalid_argument);
}

/** @brief Preserve the documented Quick Sync preset and normalize the old editor's spelling. */
TEST_F(ConfigPersistenceTest, PreservesVerySlowQuickSyncPreset) {
  const auto root = config_file().parent_path();
  const auto file = root / "old.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  std::ofstream(file) << "qsv_preset = veryslow\n";

  const auto imported = config::load_profile(config_file(), file, paths);
  ASSERT_TRUE(imported.contains("qsv_preset"));
  EXPECT_EQ(imported.at("qsv_preset"), "veryslow");
  std::ofstream(file) << "qsv_preset = medium\n";
  EXPECT_EQ(config::load_profile(config_file(), file, paths), imported);

  const auto saved = config::validated_settings({{"qsv_preset", "slowest"}});
  EXPECT_EQ(saved.at("qsv_preset"), "veryslow");
  EXPECT_THROW(config::setting_value("qsv_preset", "unknown"), std::invalid_argument);
}

/** @brief Legacy hexadecimal integers use the same signed low word on import and at launch. */
TEST_F(ConfigPersistenceTest, PreservesLegacyHexIntegersAtStartup) {
  const auto root = config_file().parent_path();
  const auto file = root / "old.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  std::ofstream(file) << "min_threads = \"0x100000004\"\nback_button_timeout = 0xffffffff\nfec_percentage = 0x100000000\noutput_name = 0x100000004\n";
  const config::config_map_t saved {{"min_threads", "4"}, {"back_button_timeout", "-1"}, {"fec_percentage", "0"}, {"output_name", "0x100000004"}};
  EXPECT_EQ(config::load_profile(config_file(), file, paths), saved);

  const auto overrides = config::load_profile(config_file(), file, {{"min_threads", "0x100000008"}, {"back_button_timeout", "\"0xfffffffe\""}});
  EXPECT_EQ(overrides.at("min_threads"), "8");
  EXPECT_EQ(overrides.at("back_button_timeout"), "-2");
  EXPECT_THROW(config::load_profile(config_file(), file, {{"fec_percentage", "0x100000065"}}), std::invalid_argument);
  EXPECT_THROW(config::load_profile(config_file(), file, {{"min_threads", "0xZ00000004"}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"min_threads", "0x100000004"}}), std::invalid_argument);
  EXPECT_EQ(config::load_profile(config_file(), file, {}), saved);
}

/** @brief Command-line lists retain their original syntax without changing saved settings or the API. */
TEST_F(ConfigPersistenceTest, KeepsLegacyListOverridesTransient) {
  const auto root = config_file().parent_path();
  const auto file = root / "old.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  std::ofstream(file) << "keybindings = [65,66]\nglobal_prep_cmd = []\n";
  const config::config_map_t saved {{"keybindings", "[65,66]"}, {"global_prep_cmd", "[]"}};
  EXPECT_EQ(config::load_profile(config_file(), file, paths), saved);

  const auto keys = config::load_profile(config_file(), file, {{"keybindings", "0x4A, 0x4B,"}});
  EXPECT_EQ(keys.at("keybindings"), "[0x4A, 0x4B]");
  EXPECT_EQ(keys.at("global_prep_cmd"), "[]");

  const auto commands = R"([{"do":"start","elevated":"true"},{"undo":"stop","elevated":0}])";
  const auto override_settings = config::load_profile(config_file(), file, {{"global_prep_cmd", commands}});
  const auto expected = nlohmann::json::parse(R"([{"do":"start","elevated":true},{"undo":"stop","elevated":false}])");
  EXPECT_EQ(nlohmann::json::parse(override_settings.at("global_prep_cmd")), expected);
  EXPECT_EQ(config::load_profile(config_file(), file, {}), saved);

  EXPECT_THROW(config::load_profile(config_file(), file, {{"keybindings", "65,66,67"}}), std::invalid_argument);
  EXPECT_THROW(config::load_profile(config_file(), file, {{"global_prep_cmd", R"([{"elevated":2}])"}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"keybindings", "65,66"}}), std::invalid_argument);
  EXPECT_THROW(config::validated_settings({{"global_prep_cmd", commands}}), std::invalid_argument);
  EXPECT_EQ(state_store::load_settings(config_file()), saved);
}

/** @brief Keep every command when a legacy list mixes quoted, numeric and boolean elevation flags. */
TEST_F(ConfigPersistenceTest, ImportsLegacyCommandElevationOnce) {
  const auto root = config_file().parent_path();
  const auto file = root / "old.conf";
  const config::config_map_t paths {{"file_apps", (root / "apps.json").string()}, {"file_state", (root / "state.json").string()}};
  std::ofstream(file) << R"(global_prep_cmd = [
    {"do":"prepare","undo":"restore","elevated":"false"},
    {"do":"start","elevated":"true"},
    {"elevated":"0"},{"elevated":"1"},{"elevated":0},{"elevated":1},
    {"elevated":false},{"elevated":true},{"undo":"finish"}
  ])";

  const auto settings = config::load_profile(config_file(), file, paths);
  ASSERT_TRUE(settings.contains("global_prep_cmd"));
  const auto expected = nlohmann::json::parse(R"([
    {"do":"prepare","undo":"restore","elevated":false},
    {"do":"start","elevated":true},
    {"elevated":false},{"elevated":true},{"elevated":false},{"elevated":true},
    {"elevated":false},{"elevated":true},{"undo":"finish"}
  ])");
  EXPECT_EQ(nlohmann::json::parse(settings.at("global_prep_cmd")), expected);
  std::ofstream(file) << "global_prep_cmd = []";
  EXPECT_EQ(config::load_profile(config_file(), file, paths), settings);
}

/** @brief Reject unknown elevation flags and keep compatibility conversions out of new settings. */
TEST(ConfigParsingTest, RejectsInvalidCommandElevation) {
  auto &warnings = config::sunshine.import_warnings;
  const auto before = warnings.size();
  for (const auto value : {R"([{"elevated":"yes"}])", R"([{"elevated":2}])", "null", "[invalid]"}) {
    const auto entries = config::parse_legacy_config(std::format("global_prep_cmd = {}\nport = 48001", value));
    EXPECT_EQ(warnings.size(), before + 1);
    warnings.resize(before);
    EXPECT_FALSE(entries.contains("global_prep_cmd"));
    EXPECT_EQ(entries.at("port"), "48001");
  }
  EXPECT_THROW(config::setting_value("global_prep_cmd", R"([{"elevated":"true"}])"), std::invalid_argument);
}

/** @brief The old list reader accepted bare key pairs and a final comma. */
TEST(ConfigParsingTest, ImportsLegacyKeybindingLists) {
  auto &warnings = config::sunshine.import_warnings;
  const auto before = warnings.size();
  const auto bare = config::parse_legacy_config("keybindings = 0x4A, 0x4B, 65, 66 # remap\n");
  const auto multiline = config::parse_legacy_config("keybindings = [\n  0x4A, 0x4B,\n  65, 66,\n]");
  const auto empty = config::parse_legacy_config("keybindings = []");
  EXPECT_EQ(warnings.size(), before);
  EXPECT_TRUE(config::parse_legacy_config("keybindings = [,]").empty());
  EXPECT_TRUE(config::parse_legacy_config("keybindings = 65, 66, 67,").empty());
  EXPECT_EQ(warnings.size(), before + 2);
  warnings.resize(before);
  ASSERT_TRUE(empty.contains("keybindings"));
  EXPECT_EQ(empty.at("keybindings"), "[]");
  ASSERT_TRUE(bare.contains("keybindings"));
  ASSERT_TRUE(multiline.contains("keybindings"));
  EXPECT_EQ(bare.at("keybindings"), "[0x4A, 0x4B, 65, 66]");
  EXPECT_EQ(multiline.at("keybindings"), "[\n0x4A, 0x4B,\n65, 66]");
  EXPECT_THROW(config::setting_value("keybindings", "65, 66"), std::invalid_argument);
}

/** @brief Verify the saved key codes at runtime and restore the input settings on exit. */
TEST_F(ConfigPersistenceTest, AppliesValidatedKeybindingsAfterReload) {
  auto original_input = config::input;
  auto original_settings = config::modified_config_settings;
  const auto restore = util::fail_guard([&original_input, &original_settings]() {
    config::input = std::move(original_input);
    config::modified_config_settings = std::move(original_settings);
  });
  config::input.keybindings = {{16, 160}};
  const auto saved = config::validated_settings({{"keybindings", "[65 , 66, 0X4A, \"0x4B\" , 65, 67, 16, 17, 68, 69\n]"}});
  state_store::save_settings(config_file(), saved);
  const auto loaded = state_store::load_settings(config_file());
  EXPECT_EQ(loaded, saved);
  config::apply_config_for_test("keybindings = " + loaded.at("keybindings"));
  const std::unordered_map<int, int> expected {{16, 160}, {65, 66}, {74, 75}, {68, 69}};
  EXPECT_EQ(config::input.keybindings, expected);
}

/** @brief Reject malformed pairs before any of the submitted mappings take effect. */
TEST(ConfigParsingTest, RejectsIncompleteKeybindings) {
  for (const auto value : {"[65,66", "[65,66,]", "[65,66,67]", "[65, ]", "[ ,66]", "[65,0xGG]", "[0x80000000,66]"}) {
    EXPECT_THROW(config::validated_settings({{"keybindings", value}}), std::invalid_argument) << value;
  }
}

/** @brief A missing brace must not consume the settings that follow it. */
TEST(ConfigParsingTest, IsolatesIncompleteDisplayRemapping) {
  const auto warnings = config::sunshine.import_warnings.size();
  const auto entries = config::parse_legacy_config("dd_mode_remapping = {\r\n  \"mixed\": [\r\noutput_name = {partial\r\nport = 48001\r\n");
  EXPECT_TRUE(config::parse_legacy_config("dd_mode_remapping = {").empty());
  EXPECT_EQ(config::sunshine.import_warnings.size(), warnings + 2);
  config::sunshine.import_warnings.resize(warnings);
  EXPECT_FALSE(entries.contains("dd_mode_remapping"));
  EXPECT_EQ(entries.at("output_name"), "{partial");
  EXPECT_EQ(entries.at("port"), "48001");
}

/** @brief Unclosed lists must not hide custom file locations or later settings during import. */
TEST(ConfigParsingTest, ResumesAfterIncompleteLegacyLists) {
  auto &warnings = config::sunshine.import_warnings;
  const auto before = warnings.size();
  const auto entries = config::parse_legacy_config(R"(global_prep_cmd = [
    {"do":"echo name=value"}
    file_apps = custom apps.json
    keybindings = [
      0x10, 0xA0,
    # The next setting starts a new entry.
    file_state = custom state.json
    port = 48001)");
  EXPECT_EQ(warnings.size(), before + 2);
  warnings.resize(before);
  EXPECT_FALSE(entries.contains("global_prep_cmd"));
  EXPECT_FALSE(entries.contains("keybindings"));
  ASSERT_EQ(entries.size(), 3U);
  EXPECT_EQ(entries.at("file_apps"), "custom apps.json");
  EXPECT_EQ(entries.at("file_state"), "custom state.json");
  EXPECT_EQ(entries.at("port"), "48001");
}

TEST_F(ConfigPersistenceTest, InvalidAccountPreventsImportAndCanBeRepaired) {
  const auto root = config_file().parent_path();
  const auto state = root / "old.json";
  const auto file = root / "old.conf";
  std::ofstream(file) << "file_state = " << state.string() << "\nfile_apps = " << (root / "missing.json").string() << "\nport = 48001\n";
  std::ofstream(state) << R"({"username":"owner"})";
  EXPECT_THROW(config::load_profile(config_file(), file, {}), nlohmann::json::exception);
  EXPECT_TRUE(state_store::load_settings(config_file()).empty());
  std::ofstream(state) << R"({"username":"owner","password":"hash","salt":"salt"})";
  EXPECT_EQ(config::load_profile(config_file(), file, {}).at("port"), "48001");
  EXPECT_EQ(state_store::load_account(config_file())->username, "owner");
}

TEST_F(ConfigPersistenceTest, FreshProfileUsesDefaultsWithoutCreatingLegacyFiles) {
  const auto root = config_file().parent_path();
  const auto file = root / "sunshine.conf";
  const auto state = root / "sunshine_state.json";
  const auto apps = root / "apps.json";
  auto values = config::load_profile(config_file(), file, {{"file_state", state.string()}, {"file_apps", apps.string()}});
  EXPECT_TRUE(values.empty());
  config::supply_defaults(values);
  EXPECT_EQ(values.at("port"), "47989");
  EXPECT_EQ(values.at("fec_percentage"), "20");
  EXPECT_EQ(values.at("gamepad"), "auto");
  EXPECT_EQ(values.at("key_repeat_delay"), "500");
  EXPECT_EQ(values.at("system_tray"), "enabled");
  EXPECT_EQ(values.at("update_source"), config::update_defaults::source);
  const auto catalog = state_store::load_catalog(config_file());
  const auto &defaults = catalog.at("apps");
  EXPECT_EQ(defaults.front().at("name"), "Desktop");
  for (const auto &app : defaults) {
    EXPECT_NE(app.at("name"), "Low Res Desktop");
  }
  EXPECT_FALSE(state_store::load_account(config_file()));
  EXPECT_FALSE(std::filesystem::exists(file));
  EXPECT_FALSE(std::filesystem::exists(apps));
  EXPECT_FALSE(std::filesystem::exists(state));
}

TEST_F(ConfigPersistenceTest, AddsMissingOptionWithoutReplacingPreferences) {
  state_store::save_settings(config_file(), {{"port", "48123"}});
  EXPECT_TRUE(config::persist_config_option_if_missing("gamepad_driver", "all"));
  EXPECT_FALSE(config::persist_config_option_if_missing("gamepad_driver", "virtualhid"));
  const auto settings = state_store::load_settings(config_file());
  EXPECT_EQ(settings.at("gamepad_driver"), "all");
  EXPECT_EQ(settings.at("port"), "48123");
}

TEST_F(ConfigPersistenceTest, DoesNotReplaceAnExistingOption) {
  state_store::save_settings(config_file(), {{"gamepad_driver", "vigembus"}});
  EXPECT_FALSE(config::persist_config_option_if_missing("gamepad_driver", "all"));
  EXPECT_EQ(state_store::load_settings(config_file()).at("gamepad_driver"), "vigembus");
}

TEST_F(ConfigPersistenceTest, SelectsAllDriversOnlyForLicensedUsersWithoutAPreference) {
  EXPECT_FALSE(config::select_all_gamepad_drivers_if_licensed(false));
  EXPECT_TRUE(config::input.gamepad_driver.empty());
  EXPECT_TRUE(state_store::load_settings(config_file()).empty());

  EXPECT_TRUE(config::select_all_gamepad_drivers_if_licensed(true));
  EXPECT_EQ(config::input.gamepad_driver, config::GAMEPAD_DRIVER_ALL);
  EXPECT_EQ(state_store::load_settings(config_file()).at("gamepad_driver"), "all");

  EXPECT_FALSE(config::select_all_gamepad_drivers_if_licensed(true));
  EXPECT_EQ(state_store::load_settings(config_file()).at("gamepad_driver"), "all");
}

TEST_F(ConfigPersistenceTest, AcceptsAllGamepadProfilesAcrossRepeatedConfigurationChanges) {
  constexpr std::array profiles {"generic"sv, "x360"sv, "xone"sv, "xseries"sv, "ds4"sv, "ds5"sv, "switch"sv};
  for (const auto profile : profiles) {
    config::input.gamepad = "auto";
    config::apply_config_for_test(std::string {"gamepad = "} + std::string {profile} + "\n");
    EXPECT_EQ(config::input.gamepad, profile);
  }
}

TEST_F(ConfigPersistenceTest, ParsesFp16SdrGammaEncodedOption) {
  config::apply_config_for_test("fp16_sdr_gamma_encoded = enabled\n");
  EXPECT_TRUE(config::video.fp16_sdr_gamma_encoded);

  config::apply_config_for_test("fp16_sdr_gamma_encoded = disabled\n");
  EXPECT_FALSE(config::video.fp16_sdr_gamma_encoded);
}

/**
 * @brief Verify the KMS vblank capture option parses enabled and disabled values.
 */
TEST_F(ConfigPersistenceTest, ParsesKmsVblankCaptureOption) {
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  config::apply_config_for_test("kms_vblank_capture = enabled\n");
  EXPECT_TRUE(config::video.kms_vblank_capture);

  config::apply_config_for_test("kms_vblank_capture = disabled\n");
  EXPECT_FALSE(config::video.kms_vblank_capture);
}

/**
 * @brief Verify the DSCP tagging option parses enabled and disabled values.
 */
TEST_F(ConfigPersistenceTest, ParsesDscpTaggingOption) {
  config::apply_config_for_test("dscp_tagging = disabled\n");
  EXPECT_FALSE(config::stream.dscp_tagging);

  config::apply_config_for_test("dscp_tagging = enabled\n");
  EXPECT_TRUE(config::stream.dscp_tagging);
}

/**
 * @brief Verify mixed-case boolean values update configuration correctly.
 */
TEST_F(ConfigPersistenceTest, ParsesBooleanOptionsCaseInsensitively) {
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  constexpr std::array cases {
    std::pair {"Enabled"sv, true},
    std::pair {"TRUE"sv, true},
    std::pair {"On"sv, true},
    std::pair {"Yes"sv, true},
    std::pair {"Disabled"sv, false},
    std::pair {"False"sv, false},
    std::pair {"OFF"sv, false},
  };
  for (const auto &[setting, expected] : cases) {
    config::video.fp16_sdr_gamma_encoded = !expected;
    config::apply_config_for_test(std::string {"fp16_sdr_gamma_encoded = "} + std::string {setting} + "\n");
    EXPECT_EQ(config::video.fp16_sdr_gamma_encoded, expected) << setting;
  }
}

TEST_F(ConfigPersistenceTest, ParsesHexIntegersWiderThanAnInt) {
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  config::apply_config_for_test("min_threads = 0x1234567890\n");
  EXPECT_EQ(config::video.min_threads, 0x34567890);
}

TEST_F(ConfigPersistenceTest, ParsesFecPercentagesAndRejectsOutOfRangeValues) {
  const auto original_stream = config::stream;
  const auto restore_stream = util::fail_guard([original_stream]() {
    config::stream = original_stream;
  });
  constexpr std::array cases {
    std::pair {0, 0},
    std::pair {1, 1},
    std::pair {20, 20},
    std::pair {99, 99},
    std::pair {100, 100},
    std::pair {-1, 20},
    std::pair {101, 20},
    std::pair {255, 20},
  };
  for (const auto &[setting, expected] : cases) {
    config::stream.fec_percentage = 20;
    config::apply_config_for_test(std::format("fec_percentage = {}\n", setting));
    EXPECT_EQ(config::stream.fec_percentage, expected) << setting;
  }
}

TEST_F(ConfigPersistenceTest, ParsesNvencTwoPassModesAndDefaultsUnknownValues) {
  using enum nvenc::nvenc_two_pass;
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  constexpr std::array cases {
    std::pair {"disabled"sv, disabled},
    std::pair {"quarter_res"sv, quarter_resolution},
    std::pair {"full_res"sv, full_resolution},
    std::pair {"unknown"sv, quarter_resolution},
  };
  for (const auto &[setting, expected] : cases) {
    if (setting == "unknown") {
      EXPECT_TRUE(config::parse_legacy_config("nvenc_twopass = unknown").empty());
    }
    config::video.nv.two_pass = setting == "unknown" ? quarter_resolution : full_resolution;
    config::apply_config_for_test(std::string {"nvenc_twopass = "} + std::string {setting} + "\n");
    EXPECT_EQ(config::video.nv.two_pass, expected) << setting;
  }
}

/**
 * @brief Verify resolution-cap parsing rejects malformed values without changing the configured dimensions.
 */
TEST_F(ConfigPersistenceTest, ParsesMaxStreamResolutionAndRejectsMalformedValues) {
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  config::video.max_stream_width = 0;
  config::video.max_stream_height = 0;
  config::apply_config_for_test("max_stream_resolution = 2560x1440\n");
  EXPECT_EQ(config::video.max_stream_width, 2560);
  EXPECT_EQ(config::video.max_stream_height, 1440);

  constexpr std::array malformed {
    "2560"sv,
    "2560x"sv,
    "x1440"sv,
    "0x1440"sv,
    "2560x0"sv,
    "1x1440"sv,
    "2560x1"sv,
    "-2560x1440"sv,
    "2560x1440x"sv,
    "2560 x 1440"sv,
    "widthxheight"sv,
  };
  for (const auto setting : malformed) {
    config::video.max_stream_width = 1;
    config::video.max_stream_height = 1;
    config::apply_config_for_test(std::string {"max_stream_resolution = "} + std::string {setting} + "\n");
    EXPECT_EQ(config::video.max_stream_width, 1) << setting;
    EXPECT_EQ(config::video.max_stream_height, 1) << setting;
  }
}

/**
 * @brief Expected outcome of capping one client-requested resolution.
 */
struct StreamResolutionCapCase {
  int max_width;  ///< Configured maximum width.
  int max_height;  ///< Configured maximum height.
  int width;  ///< Client-requested width.
  int height;  ///< Client-requested height.
  bool capped;  ///< Whether the cap applies.
  int expected_width;  ///< Width after capping.
  int expected_height;  ///< Height after capping.
};

/**
 * @brief Parameterized fixture for config::cap_stream_resolution.
 */
struct StreamResolutionCapTest: testing::TestWithParam<StreamResolutionCapCase> {};

/**
 * @brief Verify resolution caps preserve aspect ratio and produce even dimensions while leaving uncapped requests unchanged.
 */
TEST_P(StreamResolutionCapTest, CapsPreservingAspectRatioWithEvenDimensions) {
  const auto original_video = config::video;
  const auto restore_video = util::fail_guard([original_video]() {
    config::video = original_video;
  });
  const auto &param = GetParam();
  config::video.max_stream_width = param.max_width;
  config::video.max_stream_height = param.max_height;

  int width = param.width;
  int height = param.height;
  EXPECT_EQ(config::cap_stream_resolution(width, height), param.capped);
  EXPECT_EQ(width, param.expected_width);
  EXPECT_EQ(height, param.expected_height);
}

INSTANTIATE_TEST_SUITE_P(
  ConfigCapStreamResolution,
  StreamResolutionCapTest,
  testing::Values(
    // Disabled cap
    StreamResolutionCapCase {0, 0, 3840, 2160, false, 3840, 2160},
    StreamResolutionCapCase {2560, 0, 3840, 2160, false, 3840, 2160},
    // Requests within the cap are untouched
    StreamResolutionCapCase {2560, 1440, 2560, 1440, false, 2560, 1440},
    StreamResolutionCapCase {2560, 1440, 1920, 1080, false, 1920, 1080},
    // Invalid requests are untouched
    StreamResolutionCapCase {2560, 1440, 0, 2160, false, 0, 2160},
    // Same aspect ratio lands exactly on the cap
    StreamResolutionCapCase {2560, 1440, 3840, 2160, true, 2560, 1440},
    // Width-limited ultrawide: 1440 * 2560 / 3440 = 1071.6, rounded down to even
    StreamResolutionCapCase {2560, 1440, 3440, 1440, true, 2560, 1070},
    // Height-limited portrait request
    StreamResolutionCapCase {2560, 1440, 2160, 3840, true, 810, 1440},
    // A single dimension over the cap still scales both
    StreamResolutionCapCase {1920, 1080, 1920, 1200, true, 1728, 1080},
    // Floating-point scaling used to land two pixels short of the cap here
    StreamResolutionCapCase {1280, 720, 640, 1142, true, 402, 720},
    // Extreme aspect ratios never collapse to zero
    StreamResolutionCapCase {100, 100, 10000, 2, true, 100, 2}
  )
);

/**
 * @brief Verify accepted Web UI base paths are normalized without a trailing slash.
 */
TEST(ConfigWebUiBasePathTest, NormalizesAcceptedPaths) {
  constexpr std::array cases {
    std::pair {""sv, ""sv},
    std::pair {"/"sv, ""sv},
    std::pair {"/sunshine"sv, "/sunshine"sv},
    std::pair {"/sunshine/"sv, "/sunshine"sv},
    std::pair {"/apps/"sv, "/apps"sv},
    std::pair {"/proxy/config/"sv, "/proxy/config"sv},
    std::pair {"/a/b/sunshine"sv, "/a/b/sunshine"sv},
    std::pair {"/my-host_1.0~x/"sv, "/my-host_1.0~x"sv},
    std::pair {"/apis"sv, "/apis"sv},
    std::pair {"/x/api"sv, "/x/api"sv},
    std::pair {"/logout/proxy"sv, "/logout/proxy"sv},
  };
  for (const auto &[value, expected] : cases) {
    const auto normalized = config::normalize_web_ui_base_path(value);
    ASSERT_TRUE(normalized.has_value()) << value;
    EXPECT_EQ(*normalized, expected) << value;
  }
}

/**
 * @brief Verify Web UI base paths that are not plain same-origin absolute paths are rejected.
 */
TEST(ConfigWebUiBasePathTest, RejectsUnsafePaths) {
  constexpr std::array values {
    "sunshine"sv,
    "https://example.com/sunshine"sv,
    "//example.com/"sv,
    "///example.com"sv,
    "/a//b"sv,
    "//"sv,
    "/sunshine?x=1"sv,
    "/sunshine#fragment"sv,
    "/sun shine"sv,
    "/sun\\shine"sv,
    "/\\example.com"sv,
    "/sun\tshine"sv,
    "/sun\nshine"sv,
    "/\"><script>alert(1)</script>"sv,
    "/a'b"sv,
    "/a&b"sv,
    "/a%2Fb"sv,
    "/."sv,
    "/.."sv,
    "/a/../b"sv,
    "/a/./b"sv,
    "/api"sv,
    "/assets/"sv,
    "/images/x"sv,
    "/a:b"sv,
    "/logout"sv,
    "/logout/"sv,
  };
  for (const auto value : values) {
    EXPECT_FALSE(config::normalize_web_ui_base_path(value).has_value()) << value;
  }
  EXPECT_FALSE(config::normalize_web_ui_base_path("/" + std::string(256, 'a')).has_value());
  EXPECT_TRUE(config::normalize_web_ui_base_path("/" + std::string(255, 'a')).has_value());
}

/**
 * @brief Verify the configured Web UI base path is applied, and an invalid value falls back to the root.
 */
TEST_F(ConfigPersistenceTest, ParsesWebUiBasePathOption) {
  const auto original_base_path = config::sunshine.web_ui_base_path;
  const auto restore_base_path = util::fail_guard([original_base_path]() {
    config::sunshine.web_ui_base_path = original_base_path;
  });
  config::apply_config_for_test("web_ui_base_path = /proxy/config/\n");
  EXPECT_EQ(config::sunshine.web_ui_base_path, "/proxy/config");

  config::apply_config_for_test("web_ui_base_path = //example.com/\n");
  EXPECT_TRUE(config::sunshine.web_ui_base_path.empty());

  config::sunshine.web_ui_base_path = "/sunshine";
  config::apply_config_for_test("dscp_tagging = enabled\n");
  EXPECT_TRUE(config::sunshine.web_ui_base_path.empty());
}

/**
 * @brief Package defaults can select a probe but cannot enable polling or upgrades.
 */
TEST(UpdateSettings, RequiresOptInForThePackageCommand) {
  config::sunshine_t::updates_t settings;
  EXPECT_EQ(settings.source, config::update_defaults::source);
  EXPECT_EQ(settings.check_command, config::update_defaults::check_command);
  EXPECT_EQ(settings.interval, 0);
  EXPECT_FALSE(settings.command_enabled);
  EXPECT_TRUE(settings.command.empty());
  EXPECT_TRUE(settings.enabled_command().empty());

  settings.command_enabled = true;
  EXPECT_EQ(settings.enabled_command(), config::update_defaults::command);
  settings.source = settings.source == "github" ? "homebrew" : "github";
  EXPECT_TRUE(settings.enabled_command().empty());
  settings.command = "local-notifier";
  EXPECT_EQ(settings.enabled_command(), "local-notifier");
  settings.command_enabled = false;
  EXPECT_TRUE(settings.enabled_command().empty());
}

/**
 * @brief Require explicit opt-in for pre-releases and upgrade commands, and reject invalid intervals.
 */
TEST_F(ConfigPersistenceTest, ReadsUpdateCheckSettings) {
  const auto restore = util::fail_guard([original = config::sunshine.updates, preview = config::sunshine.notify_pre_releases]() {
    config::sunshine.notify_pre_releases = preview;
    config::sunshine.updates = original;
  });
  config::apply_config_for_test("update_source = custom\nupdate_check_command = probe --version\n");
  EXPECT_EQ(config::sunshine.updates.source, "custom");
  EXPECT_EQ(config::sunshine.updates.check_command, "probe --version");
  config::apply_config_for_test("update_check_interval = 24\nupdate_command = notify --channel sunshine\n");
  EXPECT_EQ(config::sunshine.updates.interval, 24);
  EXPECT_EQ(config::sunshine.updates.command, "notify --channel sunshine");
  EXPECT_TRUE(config::sunshine.updates.enabled_command().empty());
  for (const auto *value : {"1", "TRUE", "yes", "ON", "enable", "Enabled \t", "true  # opt in"}) {
    config::sunshine.notify_pre_releases = false;
    config::sunshine.updates.command_enabled = false;
    config::apply_config_for_test(std::format("notify_pre_releases = {0}\nupdate_command_enabled = {0}\n", value));
    EXPECT_TRUE(config::sunshine.notify_pre_releases) << value;
    EXPECT_EQ(config::sunshine.updates.enabled_command(), "notify --channel sunshine") << value;
  }
  for (const auto *value : {"-1", "10", "off1", "disabled", "true1", "01"}) {
    config::sunshine.notify_pre_releases = true;
    config::sunshine.updates.command_enabled = true;
    const auto text = std::format("notify_pre_releases = {0}\nupdate_command_enabled = {0}\n", value);
    if (std::string_view(value) != "disabled") {
      EXPECT_TRUE(config::parse_legacy_config(text).empty());
      config::config_map_t defaults;
      config::supply_defaults(defaults);
      EXPECT_EQ(defaults.at("update_command_enabled"), "disabled");
      EXPECT_EQ(defaults.at("notify_pre_releases"), "disabled");
      continue;
    }
    config::apply_config_for_test(text);
    EXPECT_FALSE(config::sunshine.notify_pre_releases) << value;
    EXPECT_TRUE(config::sunshine.updates.enabled_command().empty()) << value;
  }
  config::apply_config_for_test("update_check_interval = 8761\n");
  EXPECT_EQ(config::sunshine.updates.interval, 24);
  config::apply_config_for_test("update_check_interval = 0\n");
  EXPECT_EQ(config::sunshine.updates.interval, 0);
}
