/**
 * @file tests/unit/platform/macos/test_display_uuid.cpp
 * @brief Tests for macOS display UUID lookup.
 */

#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <cctype>
  #include <memory>
  #include <optional>
  #include <string>
  #include <utility>

  // lib includes
  #include <CoreGraphics/CoreGraphics.h>
  #include <display_device/settings_manager_interface.h>
  #include <display_device/settings_persistence_interface.h>

  // local includes
  #include <src/config.h>
  #include <src/display_device.h>
  #include <src/platform/macos/misc.h>
  #include <src/rtsp.h>

namespace {
  /**
   * @brief Settings manager reporting a fixed device list, like libdisplaydevice does on macOS.
   */
  class fixed_devices_settings_manager_t: public display_device::SettingsManagerInterface {
  public:
    /**
     * @brief Remember the devices to report.
     * @param devices Devices returned by `enumAvailableDevices()`.
     */
    explicit fixed_devices_settings_manager_t(display_device::EnumeratedDeviceList devices):
        devices {std::move(devices)} {}

    [[nodiscard]] display_device::EnumeratedDeviceList enumAvailableDevices() const override {
      return devices;
    }

    [[nodiscard]] std::string getDisplayName(const std::string &device_id) const override {
      const auto device {std::ranges::find(devices, device_id, &display_device::EnumeratedDevice::m_device_id)};
      return device != std::end(devices) ? device->m_display_name : std::string {};
    }

    [[nodiscard]] ApplyResult applySettings(const display_device::SingleDisplayConfiguration &) override {
      return ApplyResult::Ok;
    }

    [[nodiscard]] RevertResult revertSettings() override {
      return RevertResult::Ok;
    }

    [[nodiscard]] bool resetPersistence() override {
      return true;
    }

  private:
    display_device::EnumeratedDeviceList devices;  ///< Devices currently reported as connected.
  };

  /**
   * @brief Drop the test settings manager when a test ends.
   */
  class display_device_guard_t {
  public:
    ~display_device_guard_t() {
      display_device::test_reset_display_device();
    }
  };

  /**
   * @brief Install a settings manager that reports the given devices.
   * @param devices Devices reported by libdisplaydevice.
   */
  void install_devices(display_device::EnumeratedDeviceList devices) {
    const auto persistence {display_device::test_make_watched_persistence()};
    display_device::test_install_settings_manager(std::make_unique<fixed_devices_settings_manager_t>(std::move(devices)), persistence);
  }

  /**
   * @brief Find a display that is currently online.
   * @return The first online display id, or empty when no display session is available.
   */
  std::optional<CGDirectDisplayID> first_online_display() {
    std::uint32_t display_count {};
    CGDirectDisplayID display_id {};
    if (CGGetOnlineDisplayList(1, &display_id, &display_count) != kCGErrorSuccess || display_count == 0) {
      return std::nullopt;
    }

    return display_id;
  }

  /**
   * @brief Parse a `verify_only` configuration for the given output.
   * @param output_name Configured output name.
   * @return The device id handed to libdisplaydevice.
   */
  std::string parsed_device_id(const std::string &output_name) {
    config::video_t video_config {};
    video_config.dd.configuration_option = config::video_t::dd_t::config_option_e::verify_only;
    video_config.output_name = output_name;

    const auto result {display_device::parse_configuration(video_config, {})};
    const auto *parsed_config {std::get_if<display_device::SingleDisplayConfiguration>(&result)};
    return parsed_config ? parsed_config->m_device_id : std::string {"<failed to parse>"};
  }
}  // namespace

TEST(MacosDisplayUuidTest, UnknownUuidHasNoDisplay) {
  EXPECT_FALSE(platf::display_id_from_uuid("").has_value());
  EXPECT_FALSE(platf::display_id_from_uuid("3").has_value());
  EXPECT_FALSE(platf::display_id_from_uuid("00000000-0000-0000-0000-000000000000").has_value());
}

TEST(MacosDisplayUuidTest, OnlineDisplayUuidRoundTrips) {
  const auto online_display {first_online_display()};
  if (!online_display) {
    GTEST_SKIP() << "No online display available";
  }
  const auto display_id {*online_display};

  const auto uuid {platf::display_uuid(display_id)};
  ASSERT_EQ(uuid.size(), 36U);
  EXPECT_EQ(platf::display_id_from_uuid(uuid), display_id);

  std::string lower_case_uuid {uuid};
  std::ranges::transform(lower_case_uuid, std::begin(lower_case_uuid), [](unsigned char character) {
    return static_cast<char>(std::tolower(character));
  });
  EXPECT_EQ(platf::display_id_from_uuid(lower_case_uuid), display_id);
}

TEST(MacosDisplayUuidTest, OutputNameUuidMapsToTheCurrentDisplayId) {
  const auto online_display {first_online_display()};
  if (!online_display) {
    GTEST_SKIP() << "No online display available";
  }
  const auto display_name {std::to_string(*online_display)};

  [[maybe_unused]] const display_device_guard_t guard;
  install_devices({{.m_device_id = "macos-cg-test", .m_display_name = display_name, .m_friendly_name = "Test"}});

  EXPECT_EQ(display_device::map_output_name(platf::display_uuid(*online_display)), display_name);
  EXPECT_EQ(display_device::map_output_name("macos-cg-test"), display_name);
  EXPECT_EQ(display_device::map_output_name("7"), "7");
  EXPECT_EQ(display_device::map_output_name("00000000-0000-0000-0000-000000000000"), "");
}

TEST(MacosDisplayUuidTest, DisplayPreparationUsesTheEnumeratedDeviceId) {
  const auto online_display {first_online_display()};
  if (!online_display) {
    GTEST_SKIP() << "No online display available";
  }
  const auto uuid {platf::display_uuid(*online_display)};

  [[maybe_unused]] const display_device_guard_t guard;
  install_devices({
    {.m_device_id = "macos-cg-other", .m_display_name = "0", .m_friendly_name = "Other"},
    {.m_device_id = "macos-cg-test", .m_display_name = std::to_string(*online_display), .m_friendly_name = "Test"},
  });

  EXPECT_EQ(parsed_device_id(uuid), "macos-cg-test");
  EXPECT_EQ(parsed_device_id("macos-cg-other"), "macos-cg-other");
  EXPECT_EQ(parsed_device_id("00000000-0000-0000-0000-000000000000"), "00000000-0000-0000-0000-000000000000");
}

TEST(MacosDisplayUuidTest, DisplayPreparationKeepsUuidWithoutEnumeratedDevice) {
  const auto online_display {first_online_display()};
  if (!online_display) {
    GTEST_SKIP() << "No online display available";
  }
  const auto uuid {platf::display_uuid(*online_display)};

  [[maybe_unused]] const display_device_guard_t guard;
  install_devices({{.m_device_id = "macos-cg-other", .m_display_name = "0", .m_friendly_name = "Other"}});

  EXPECT_EQ(parsed_device_id(uuid), uuid);
}
#endif
