/**
 * @file tests/unit/test_config.cpp
 * @brief Tests for Sunshine configuration parsing, range validation, and persistence helpers.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <string>
#include <utility>
#include <vector>

// local includes
#include <src/config.h>
#include <src/confighttp.h>
#include <src/file_handler.h>
#include <src/network.h>
#include <src/nvhttp.h>
#include <src/rtsp.h>
#include <src/stream.h>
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
  const auto entries = config::parse_config(input);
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
  const auto entries = config::parse_config("encoder = software\nencoder = nvenc\noutput_name =\noutput_name = later\noutput_name = ignored\n");
  EXPECT_EQ(entries.at("encoder"), "software");
  EXPECT_EQ(entries.at("output_name"), "later");
  EXPECT_EQ(entries.size(), 2);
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
      original_config_file_ = config::sunshine.config_file;
      original_gamepad_driver_ = config::input.gamepad_driver;
      original_gamepad_ = config::input.gamepad;
      original_apps_file_ = config::stream.file_apps;
      config_file_ = std::filesystem::temp_directory_path() / "sunshine_test_config_persistence.conf";  // NOSONAR(cpp:S5443): safe for tests
      std::filesystem::remove(config_file_);
      config::sunshine.config_file = config_file_.string();
      config::input.gamepad_driver.clear();
    }

    /**
     * @brief Remove the temporary file and restore the active config path.
     */
    void TearDown() override {
      config::sunshine.config_file = std::move(original_config_file_);
      config::input.gamepad_driver = std::move(original_gamepad_driver_);
      config::input.gamepad = std::move(original_gamepad_);
      config::stream.file_apps = std::move(original_apps_file_);
      std::filesystem::remove(config_file_.parent_path() / "sunshine_test_config_apps.json");
      std::filesystem::remove(config_file_);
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
    std::filesystem::path config_file_;  ///< Temporary configuration file used by the test.
    std::string original_config_file_;  ///< Active configuration path restored after each test.
    std::string original_gamepad_driver_;  ///< Gamepad driver preference restored after each test.
    std::string original_gamepad_;  ///< Gamepad profile restored after each test.
    std::string original_apps_file_;  ///< Applications file path restored after each test.
  };

}  // namespace

/**
 * @brief Keep the private Web UI above the six ports forwarded to Moonlight in Compact mode.
 */
TEST_F(ConfigPersistenceTest, FitsCompactPortsInOneForwardingBlock) {
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&original]() {
    config::sunshine = original;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  config::apply_config_for_test("port = \"50005\"\nport_profile = compact\n");
  EXPECT_EQ(net::map_port(stream::VIDEO_STREAM_PORT), 50000);
  EXPECT_EQ(net::map_port(stream::CONTROL_PORT), 50001);
  EXPECT_EQ(net::map_port(stream::AUDIO_STREAM_PORT), 50002);
  EXPECT_EQ(net::map_port(rtsp_stream::RTSP_SETUP_PORT), 50003);
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTPS), 50004);
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 50005);
  EXPECT_EQ(net::map_port(confighttp::PORT_HTTPS), 50006);
  const auto &origins = config::sunshine.csrf_allowed_origins;
  EXPECT_NE(std::ranges::find(origins, "https://localhost:50006"), origins.end());
  EXPECT_NE(std::ranges::find(origins, "https://127.0.0.1:50006"), origins.end());
  EXPECT_NE(std::ranges::find(origins, "https://[::1]:50006"), origins.end());
  EXPECT_EQ(std::ranges::find(origins, "https://localhost:50004"), origins.end());

  config::apply_config_for_test("port_profile = standard\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 50005);
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTPS), 50000);
  EXPECT_EQ(net::map_port(confighttp::PORT_HTTPS), 50006);
  EXPECT_EQ(net::map_port(rtsp_stream::RTSP_SETUP_PORT), 50026);
  EXPECT_EQ(net::map_port(stream::VIDEO_STREAM_PORT), 50014);
  EXPECT_EQ(net::map_port(stream::CONTROL_PORT), 50015);
  EXPECT_EQ(net::map_port(stream::AUDIO_STREAM_PORT), 50016);
}

/**
 * @brief Check both port limits and the fallback when Standard cannot retain a Compact port.
 */
TEST_F(ConfigPersistenceTest, ChecksPortBoundsForTheSelectedProfile) {
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&original]() {
    config::sunshine = original;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  config::apply_config_for_test("port = 65514\nport_profile = unknown\n");
  EXPECT_EQ(net::map_port(rtsp_stream::RTSP_SETUP_PORT), 65535);
  config::apply_config_for_test("port = 65515\n");
  EXPECT_EQ(config::sunshine.port, 65514);
  config::apply_config_for_test("port = 1029\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTPS), 1024);
  config::apply_config_for_test("port = 1028\n");
  EXPECT_EQ(config::sunshine.port, 1029);

  config::apply_config_for_test("port = 65534\nport_profile = compact\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 65534);
  EXPECT_EQ(net::map_port(confighttp::PORT_HTTPS), 65535);
  config::apply_config_for_test("port = 65535\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 65534);
  config::apply_config_for_test("port_profile = standard\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 47989);

  config::apply_config_for_test("port = 1029\nport_profile = compact\n");
  EXPECT_EQ(net::map_port(stream::VIDEO_STREAM_PORT), 1024);
  config::apply_config_for_test("port = 1028\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 1029);
  config::apply_config_for_test("port_profile = standard\n");
  EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 1029);
}

/**
 * @brief Adding video ports must keep all existing service ports stable in both profiles.
 */
TEST_F(ConfigPersistenceTest, MapsVideoPortsByStreamIndex) {
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&original]() {
    config::sunshine = original;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();
  EXPECT_EQ(config::sunshine.monitor_count, 1);
  EXPECT_EQ(net::map_port_video(0), net::map_port(stream::VIDEO_STREAM_PORT));
  EXPECT_FALSE(net::map_port_video(1));

  for (const bool compact : {false, true}) {
    SCOPED_TRACE(compact);
    for (int count = 1; count <= 8; ++count) {
      SCOPED_TRACE(count);
      config::apply_config_for_test(std::format("port_profile = {}\nport = 47989\nmonitor_count = {}\n", compact ? "compact" : "standard", count));
      ASSERT_EQ(config::sunshine.monitor_count, count);
      EXPECT_FALSE(net::map_port_video(-1));
      EXPECT_FALSE(net::map_port_video(count));
      for (int index = 0; index < count; ++index) {
        EXPECT_EQ(net::map_port_video(index), (compact ? 47984 : 47998) - index);
      }
      EXPECT_EQ(net::map_port(nvhttp::PORT_HTTP), 47989);
      EXPECT_EQ(net::map_port(nvhttp::PORT_HTTPS), compact ? 47988 : 47984);
      EXPECT_EQ(net::map_port(confighttp::PORT_HTTPS), 47990);
      EXPECT_EQ(net::map_port(rtsp_stream::RTSP_SETUP_PORT), compact ? 47987 : 48010);
      EXPECT_EQ(net::map_port(stream::CONTROL_PORT), compact ? 47985 : 47999);
      EXPECT_EQ(net::map_port(stream::AUDIO_STREAM_PORT), compact ? 47986 : 48000);

      const auto min_port = compact ? 1028 + count : 1029;
      const auto max_port = compact ? 65534 : 65514;
      config::apply_config_for_test(std::format("port = {}\n", min_port));
      EXPECT_EQ(config::sunshine.port, min_port);
      EXPECT_EQ(net::map_port_video(count - 1), compact ? 1024 : 1039 - count);
      config::apply_config_for_test(std::format("port = {}\n", min_port - 1));
      EXPECT_EQ(config::sunshine.port, min_port);
      config::apply_config_for_test(std::format("port = {}\n", max_port));
      EXPECT_EQ(config::sunshine.port, max_port);
      config::apply_config_for_test(std::format("port = {}\n", max_port + 1));
      EXPECT_EQ(config::sunshine.port, max_port);
    }
  }
}

/**
 * @brief Reject invalid capacity values and recheck the current HTTP port when capacity increases.
 */
TEST_F(ConfigPersistenceTest, ChecksVideoPortCapacityBeforeChoosingHttpPort) {
  const auto original = config::sunshine;
  const auto restore = util::fail_guard([&original]() {
    config::sunshine = original;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  config::apply_config_for_test("port_profile = compact\nport = 1029\nmonitor_count = 1\n");
  EXPECT_EQ(net::map_port_video(0), 1024);
  config::apply_config_for_test("monitor_count = \"0x8\"\n");
  ASSERT_EQ(config::sunshine.monitor_count, 8);
  EXPECT_EQ(config::sunshine.port, 47989);
  config::apply_config_for_test("monitor_count = \"3\"\nport = 50007\n");
  EXPECT_EQ(net::map_port_video(2), 50000);
  for (const auto *invalid : {"0", "9", "-1", "2.5", "2x", "0x", "0x2q", "4294967298", "9999999999999999999999999999"}) {
    SCOPED_TRACE(invalid);
    config::apply_config_for_test(std::format("monitor_count = {}\n", invalid));
    EXPECT_EQ(config::sunshine.monitor_count, 3);
  }
  config::sunshine.port = 1029;
  EXPECT_FALSE(net::map_port_video(1));
  config::sunshine.port = 47989;
  config::sunshine.monitor_count = 9;
  EXPECT_FALSE(net::map_port_video(8));
}

/**
 * @brief Preserve display positions, including unassigned and duplicate entries.
 */
TEST_F(ConfigPersistenceTest, KeepsMonitorOutputPositionsWithinPortCapacity) {
  const auto original = config::sunshine;
  const auto video = config::video;
  const auto restore = util::fail_guard([&] {
    config::sunshine = original;
    config::video = video;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();
  config::apply_config_for_test("monitor_count = 8\noutput_name = panel\nmonitor_outputs = [\"left\", \"\", \"panel\", \"right\", \"left\", \"5\", \"{last}\"]\n");
  const std::vector<std::string> expected {"left", "", "", "right", "", "5", "{last}"};
  EXPECT_EQ(config::video.monitor_outputs, expected);
  config::apply_config_for_test("monitor_count = 2\n");
  EXPECT_EQ(config::video.monitor_outputs, expected);
  for (const auto *invalid : {"[\"left\",3]", "[null]", "{}", "[invalid]", "[\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\"]"}) {
    SCOPED_TRACE(invalid);
    config::apply_config_for_test(std::format("monitor_outputs = {}\n", invalid));
    EXPECT_TRUE(config::video.monitor_outputs.empty());
  }
}

TEST_F(ConfigPersistenceTest, AppendsMissingOptionWithoutReplacingExistingText) {
  ASSERT_EQ(file_handler::write_file(config_file().string().c_str(), "# retained comment"), 0);

  EXPECT_TRUE(config::persist_config_option_if_missing("gamepad_driver", "all"));
  EXPECT_EQ(
    file_handler::read_file(config_file().string().c_str()),
    "# retained comment\ngamepad_driver = all\n"
  );

  EXPECT_FALSE(config::persist_config_option_if_missing("gamepad_driver", "virtualhid"));
  EXPECT_EQ(
    file_handler::read_file(config_file().string().c_str()),
    "# retained comment\ngamepad_driver = all\n"
  );
}

TEST_F(ConfigPersistenceTest, DoesNotReplaceAnExistingOption) {
  ASSERT_EQ(file_handler::write_file(config_file().string().c_str(), "gamepad_driver = vigembus\n"), 0);

  EXPECT_FALSE(config::persist_config_option_if_missing("gamepad_driver", "all"));
  EXPECT_EQ(file_handler::read_file(config_file().string().c_str()), "gamepad_driver = vigembus\n");
}

TEST_F(ConfigPersistenceTest, SelectsAllDriversOnlyForLicensedUsersWithoutAPreference) {
  EXPECT_FALSE(config::select_all_gamepad_drivers_if_licensed(false));
  EXPECT_TRUE(config::input.gamepad_driver.empty());
  EXPECT_TRUE(file_handler::read_file(config_file().string().c_str()).empty());

  EXPECT_TRUE(config::select_all_gamepad_drivers_if_licensed(true));
  EXPECT_EQ(config::input.gamepad_driver, config::GAMEPAD_DRIVER_ALL);
  EXPECT_EQ(file_handler::read_file(config_file().string().c_str()), "gamepad_driver = all\n");

  EXPECT_FALSE(config::select_all_gamepad_drivers_if_licensed(true));
  EXPECT_EQ(file_handler::read_file(config_file().string().c_str()), "gamepad_driver = all\n");
}

TEST_F(ConfigPersistenceTest, AcceptsAllGamepadProfilesAcrossRepeatedConfigurationChanges) {
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  constexpr std::array profiles {"generic"sv, "x360"sv, "xone"sv, "xseries"sv, "ds4"sv, "ds5"sv, "switch"sv};
  for (const auto profile : profiles) {
    config::input.gamepad = "auto";
    config::apply_config_for_test(std::string {"gamepad = "} + std::string {profile} + "\n");
    EXPECT_EQ(config::input.gamepad, profile);
  }
}

TEST_F(ConfigPersistenceTest, ParsesFp16SdrGammaEncodedOption) {
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  config::apply_config_for_test("kms_vblank_capture = enabled\n");
  EXPECT_TRUE(config::video.kms_vblank_capture);

  config::apply_config_for_test("kms_vblank_capture = disabled\n");
  EXPECT_FALSE(config::video.kms_vblank_capture);
}

/**
 * @brief Verify the DSCP tagging option parses enabled and disabled values.
 */
TEST_F(ConfigPersistenceTest, ParsesDscpTaggingOption) {
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  config::apply_config_for_test("min_threads = 0x1234567890\n");
  EXPECT_EQ(config::video.min_threads, 0x34567890);
}

TEST_F(ConfigPersistenceTest, ParsesFecPercentagesAndRejectsOutOfRangeValues) {
  const auto original_stream = config::stream;
  const auto restore_stream = util::fail_guard([original_stream]() {
    config::stream = original_stream;
  });
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  constexpr std::array cases {
    std::pair {"disabled"sv, disabled},
    std::pair {"quarter_res"sv, quarter_resolution},
    std::pair {"full_res"sv, full_resolution},
    std::pair {"unknown"sv, quarter_resolution},
  };
  for (const auto &[setting, expected] : cases) {
    config::video.nv.two_pass = full_resolution;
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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
  const auto apps_file = config_file().parent_path() / "sunshine_test_config_apps.json";
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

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
    config::apply_config_for_test(std::format("notify_pre_releases = {0}\nupdate_command_enabled = {0}\n", value));
    EXPECT_FALSE(config::sunshine.notify_pre_releases) << value;
    EXPECT_TRUE(config::sunshine.updates.enabled_command().empty()) << value;
  }
  config::apply_config_for_test("update_check_interval = 8761\n");
  EXPECT_EQ(config::sunshine.updates.interval, 24);
  config::apply_config_for_test("update_check_interval = 0\n");
  EXPECT_EQ(config::sunshine.updates.interval, 0);
}
