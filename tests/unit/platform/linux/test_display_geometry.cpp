/**
 * @file tests/unit/platform/linux/test_display_geometry.cpp
 * @brief Verify Linux input desktop bounds and streamed output metadata.
 */

// test includes
#include "../../../tests_common.h"

// standard includes
#include <algorithm>
#include <array>

// local includes
#include "src/platform/linux/display_geometry.h"
#include "src/platform/linux/kms_display.h"
#include "src/video.h"

namespace {
  /**
   * @brief Geometry-only capture display, without installed graphics devices.
   */
  class geometry_display_t: public platf::display_t {
  public:
    /**
     * @brief Complete without capturing frames.
     * @return Successful capture status.
     */
    platf::capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, const std::atomic<bool> *) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Return no image for a geometry-only display.
     * @return Null image.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return nullptr;
    }

    /**
     * @brief Complete without populating an image.
     * @return Success.
     */
    int dummy_img(platf::img_t *) override {
      return 0;
    }
  };
}  // namespace

/**
 * @brief One backend can refresh its outputs while another keeps its original connector and input bounds.
 */
TEST(KmsDisplayEnumerationTest, KeepsPlaneAndDesktopGeometryWithTheSelectedBackend) {
  platf::kms::display_enumeration_t hardware;
  hardware.cards.push_back({"/dev/dri/card1", {}});
  hardware.outputs.emplace_back("DP-1", 0U, 31U, 51U);
  hardware.desktop.add({.offset_x = 0, .offset_y = 0, .width = 1920, .height = 1080});

  platf::kms::display_enumeration_t software;
  software.cards.push_back({"/dev/dri/card0", {}});
  software.cards.push_back({"/dev/dri/card1", {}});
  software.outputs.emplace_back("HDMI-A-1", 0U, 57U, 67U);
  software.outputs.emplace_back("DP-1", 1U, 31U, 51U);
  software.desktop.add({.offset_x = -1280, .offset_y = 0, .width = 1280, .height = 720});
  software.desktop.add({.offset_x = 0, .offset_y = 0, .width = 1920, .height = 1080});

  EXPECT_EQ(hardware.display_index(""), 0U);
  EXPECT_EQ(software.display_index("1"), 1U);
  EXPECT_FALSE(hardware.display_index("HDMI-A-1"));
  const auto software_index = software.display_index("DP-1");
  const auto hardware_index = hardware.display_index("DP-1");
  ASSERT_EQ(software_index, 1U);
  ASSERT_EQ(hardware_index, 0U);
  EXPECT_EQ(software.cards[software.outputs[*software_index].card_index].path, "/dev/dri/card1");
  EXPECT_EQ(hardware.outputs[*hardware_index].plane_id, 31U);
  EXPECT_EQ(hardware.outputs[*hardware_index].crtc_id, 51U);

  geometry_display_t hardware_display;
  geometry_display_t software_display;
  hardware.desktop.apply(hardware_display);
  software.desktop.apply(software_display);
  EXPECT_EQ(hardware_display.env_width, 1920);
  EXPECT_EQ(hardware_display.env_offset_x, 0);
  EXPECT_EQ(software_display.env_width, 3200);
  EXPECT_EQ(software_display.env_offset_x, -1280);
}

/**
 * @brief Default KMS capture follows the compositor even when DRM lists the other card first.
 */
TEST(KmsDisplayEnumerationTest, PrefersTheDesktopPrimaryAndPreservesTheOtherOutputs) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card0", {{51U, {.monitor_index = 0, .viewport = {.width = 1920, .height = 1080}}}, {52U, {.monitor_index = 1}}}});
  enumeration.cards.push_back({"/dev/dri/card1", {{51U, {.monitor_index = 2, .viewport = {.width = 1920, .height = 1080}}}}});
  enumeration.outputs = {{"DP-3", 0, 31, 51}, {"HDMI-A-1", 0, 32, 52}, {"DP-1", 1, 41, 51}};

  enumeration.prefer_output("DP-1", {.width = 1920, .height = 1080});

  const auto index = enumeration.display_index("");
  ASSERT_TRUE(index);
  const auto &output = enumeration.outputs.at(*index);
  EXPECT_EQ(output.name, "DP-1");
  EXPECT_EQ(output.card_index, 1U);
  EXPECT_EQ(output.plane_id, 41U);
  EXPECT_EQ(enumeration.display_index("DP-3"), 1U);
  EXPECT_EQ(enumeration.display_index("HDMI-A-1"), 2U);
  EXPECT_EQ(enumeration.cards[1].crtc_to_monitor.at(51).monitor_index, 0U);
  EXPECT_EQ(enumeration.cards[0].crtc_to_monitor.at(51).monitor_index, 1U);
  EXPECT_EQ(enumeration.cards[0].crtc_to_monitor.at(52).monitor_index, 2U);
}

/**
 * @brief A connector name and CRTC ID can both repeat across cards. Capture the monitor that receives the primary's rotation.
 */
TEST(KmsDisplayEnumerationTest, PrefersThePrimaryModeAcrossCardsWithTheSameConnectorName) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card0", {{51U, {.type = 10U, .index = 1U, .monitor_index = 0, .viewport = {.width = 1920, .height = 1080}}}}});
  enumeration.cards.push_back({"/dev/dri/card1", {{51U, {.type = 10U, .index = 1U, .monitor_index = 1, .viewport = {.width = 3840, .height = 2160}}}}});
  enumeration.outputs = {{"DP-1", 0, 31, 51}, {"DP-1", 1, 41, 51}};
  const platf::touch_port_t primary {.width = 3840, .height = 2160, .logical_width = 2160, .logical_height = 3840, .output_name = "DP-1", .transform = 3};

  enumeration.prefer_output(primary.output_name, primary);
  const auto *monitor = platf::kms::apply_compositor_output(enumeration.cards, 10U, 1U, primary);

  ASSERT_EQ(monitor, &enumeration.cards[1].crtc_to_monitor.at(51));
  EXPECT_TRUE(monitor->transform_known);
  EXPECT_EQ(monitor->monitor_index, 0U);
  EXPECT_EQ(enumeration.cards[0].crtc_to_monitor.at(51).monitor_index, 1U);
  EXPECT_EQ(enumeration.outputs.at(enumeration.display_index("").value()).card_index, 1U);
  EXPECT_EQ(enumeration.outputs.at(enumeration.display_index("DP-1").value()).plane_id, 41U);
}

/**
 * @brief When the primary mode is missing or ambiguous, retain the first connector of that name.
 */
TEST(KmsDisplayEnumerationTest, KeepsTheFirstConnectorWithoutAUniqueModeMatch) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card0", {{51U, {.viewport = {.width = 1920, .height = 1080}}}}});
  enumeration.cards.push_back({"/dev/dri/card1", {{51U, {.viewport = {.width = 3840, .height = 2160}}}}});
  enumeration.cards.push_back({"/dev/dri/card2", {{51U, {.viewport = {.width = 3840, .height = 2160}}}}});
  enumeration.outputs = {{"DP-1", 0, 31, 51}, {"DP-1", 1, 41, 51}, {"DP-1", 2, 51, 51}};

  enumeration.prefer_output("DP-1", {.width = 3840, .height = 2160});
  EXPECT_EQ(enumeration.outputs.front().card_index, 0U);
  enumeration.prefer_output("DP-1", {.width = 2560, .height = 1440});
  EXPECT_EQ(enumeration.outputs.front().card_index, 0U);
}

/**
 * @brief An absent primary or an already preferred connector leaves the KMS list alone.
 */
TEST(KmsDisplayEnumerationTest, KeepsTheFirstAvailableOutputWhenThePrimaryIsMissing) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.prefer_output("DP-1", {});
  EXPECT_TRUE(enumeration.outputs.empty());
  enumeration.outputs = {{"DP-3", 0, 31, 51}, {"HDMI-A-1", 0, 32, 52}};
  enumeration.prefer_output("DP-1", {});
  enumeration.prefer_output("DP-3", {});
  EXPECT_EQ(enumeration.outputs.front().name, "DP-3");
  EXPECT_EQ(enumeration.display_index("HDMI-A-1"), 1U);
}

/**
 * @brief Outputs on cards skipped for the memory type still belong to the compositor desktop.
 */
TEST(KmsDisplayEnumerationTest, BuildsTheDesktopFromTheCompositorLayout) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card2", {{51U, {.viewport = {.width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080}}}}});
  const std::array<platf::touch_port_t, 2> compositor_viewports {{
    {.width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080},
    {.offset_y = -1080, .width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080},
  }};

  enumeration.build_desktop(compositor_viewports);

  const auto &bounds = enumeration.desktop.bounds();
  EXPECT_EQ(bounds.offset_x, 0);
  EXPECT_EQ(bounds.offset_y, -1080);
  EXPECT_EQ(bounds.width, 1920);
  EXPECT_EQ(bounds.height, 2160);
  EXPECT_EQ(bounds.logical_height, 2160);
}

/**
 * @brief A Wayland session that shares no output with the KMS capture keeps the KMS bounds.
 */
TEST(KmsDisplayEnumerationTest, KeepsKmsBoundsForAnUnrelatedCompositorLayout) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card0", {{51U, {.viewport = {.width = 3840, .height = 2160}}}}});
  const std::array<platf::touch_port_t, 1> compositor_viewports {{{.width = 1280, .height = 720, .logical_width = 1280, .logical_height = 720}}};

  enumeration.build_desktop(compositor_viewports);

  const auto &bounds = enumeration.desktop.bounds();
  EXPECT_EQ(bounds.width, 3840);
  EXPECT_EQ(bounds.height, 2160);
  EXPECT_EQ(bounds.logical_width, 3840);
  EXPECT_EQ(bounds.logical_height, 2160);
}

/**
 * @brief Without a valid compositor layout, the correlated KMS outputs define the desktop.
 */
TEST(KmsDisplayEnumerationTest, BuildsTheDesktopFromKmsOutputsWithoutACompositorLayout) {
  platf::kms::display_enumeration_t enumeration;
  enumeration.cards.push_back({"/dev/dri/card0", {{51U, {.viewport = {.offset_x = 1920, .width = 2560, .height = 1440, .logical_width = 1280, .logical_height = 720}}}}});
  const std::array<platf::touch_port_t, 1> invalid_viewports {{{.width = 0, .height = 0}}};

  enumeration.build_desktop(invalid_viewports);

  const auto &bounds = enumeration.desktop.bounds();
  EXPECT_EQ(bounds.offset_x, 1920);
  EXPECT_EQ(bounds.width, 2560);
  EXPECT_EQ(bounds.height, 1440);
  EXPECT_EQ(bounds.logical_width, 1280);
  EXPECT_EQ(bounds.logical_height, 720);
}

/**
 * @brief A compositor output takes its geometry, and its rotation, to the one KMS monitor of that name.
 */
TEST(KmsDisplayEnumerationTest, GivesTheCompositorOutputToItsMonitor) {
  std::array<platf::kms::card_descriptor_t, 1> cards {{
    {"/dev/dri/card0", {{51U, {.type = 10U, .index = 1U, .viewport = {.width = 3840, .height = 2160}}}, {52U, {.type = 11U, .index = 1U, .viewport = {.width = 3840, .height = 2160}}}}},
  }};

  const auto *monitor = platf::kms::apply_compositor_output(cards, 10U, 1U, {.offset_x = 100, .offset_y = 200, .width = 3840, .height = 2160, .logical_width = 2160, .logical_height = 3840, .output_name = "DP-1", .transform = 3});

  ASSERT_EQ(monitor, &cards[0].crtc_to_monitor.at(51U));
  EXPECT_EQ(monitor->viewport.output_name, "DP-1");
  EXPECT_EQ(monitor->viewport.offset_x, 100);
  EXPECT_EQ(monitor->viewport.offset_y, 200);
  EXPECT_EQ(monitor->viewport.width, 3840);
  EXPECT_EQ(monitor->viewport.logical_width, 2160);
  EXPECT_EQ(monitor->viewport.logical_height, 3840);
  EXPECT_EQ(monitor->viewport.transform, 3);
  EXPECT_TRUE(monitor->transform_known);
  EXPECT_FALSE(cards[0].crtc_to_monitor.at(52U).transform_known);
  EXPECT_EQ(platf::kms::apply_compositor_output(cards, 10U, 2U, {.width = 3840, .height = 2160}), nullptr);
}

/**
 * @brief With the same connector name on two cards, the rotation goes to the monitor whose mode is the output's, whichever card comes first.
 */
TEST(KmsDisplayEnumerationTest, GivesTheRotationToTheMonitorWithTheOutputsMode) {
  for (const bool rotated_first : {false, true}) {
    const platf::kms::card_descriptor_t other {"/dev/dri/card0", {{51U, {.type = 10U, .index = 1U, .viewport = {.width = 1920, .height = 1080}}}}};
    const platf::kms::card_descriptor_t rotated {"/dev/dri/card1", {{61U, {.type = 10U, .index = 1U, .viewport = {.width = 3840, .height = 2160}}}}};
    std::array<platf::kms::card_descriptor_t, 2> cards {{rotated_first ? rotated : other, rotated_first ? other : rotated}};
    const auto &other_monitor = cards[rotated_first ? 1 : 0].crtc_to_monitor.at(51U);
    auto &rotated_monitor = cards[rotated_first ? 0 : 1].crtc_to_monitor.at(61U);

    const auto *monitor = platf::kms::apply_compositor_output(cards, 10U, 1U, {.width = 3840, .height = 2160, .logical_width = 2160, .logical_height = 3840, .output_name = "DP-1", .transform = 3});

    EXPECT_EQ(monitor, &rotated_monitor) << rotated_first;
    EXPECT_EQ(rotated_monitor.viewport.transform, 3) << rotated_first;
    EXPECT_TRUE(rotated_monitor.transform_known) << rotated_first;
    EXPECT_EQ(other_monitor.viewport.transform, 0) << rotated_first;
    EXPECT_FALSE(other_monitor.transform_known) << rotated_first;
    EXPECT_EQ(other_monitor.viewport.logical_width, 0) << rotated_first;
  }
}

/**
 * @brief A monitor that can't be told apart from another one is not turned.
 */
TEST(KmsDisplayEnumerationTest, LeavesTheRotationUnsetWhenTheMonitorIsAmbiguous) {
  // Two cards with the same connector name and the same mode: the first one is a guess.
  std::array<platf::kms::card_descriptor_t, 2> same_mode {{
    {"/dev/dri/card0", {{51U, {.type = 10U, .index = 1U, .viewport = {.width = 3840, .height = 2160}}}}},
    {"/dev/dri/card1", {{61U, {.type = 10U, .index = 1U, .viewport = {.width = 3840, .height = 2160}}}}},
  }};
  const platf::touch_port_t output {.width = 3840, .height = 2160, .logical_width = 2160, .logical_height = 3840, .output_name = "DP-1", .transform = 3};

  auto *monitor = platf::kms::apply_compositor_output(same_mode, 10U, 1U, output);

  ASSERT_EQ(monitor, &same_mode[0].crtc_to_monitor.at(51U));
  EXPECT_EQ(monitor->viewport.logical_width, 2160);
  EXPECT_EQ(monitor->viewport.transform, 0);
  EXPECT_FALSE(monitor->transform_known);
  EXPECT_FALSE(same_mode[1].crtc_to_monitor.at(61U).transform_known);

  // One monitor of that name, in another mode than the output: the name is all that agrees.
  std::array<platf::kms::card_descriptor_t, 1> other_mode {{
    {"/dev/dri/card0", {{51U, {.type = 10U, .index = 1U, .viewport = {.width = 1920, .height = 1080}}}}},
  }};

  monitor = platf::kms::apply_compositor_output(other_mode, 10U, 1U, output);

  ASSERT_EQ(monitor, &other_mode[0].crtc_to_monitor.at(51U));
  EXPECT_EQ(monitor->viewport.output_name, "DP-1");
  EXPECT_EQ(monitor->viewport.transform, 0);
  EXPECT_FALSE(monitor->transform_known);
}

TEST(LinuxDisplayGeometryTest, EmptyAndInvalidMonitorsDoNotCreateAnInputDesktop) {
  platf::desktop_geometry_t desktop;
  EXPECT_EQ(desktop.bounds().width, 0);
  EXPECT_EQ(desktop.bounds().height, 0);
  desktop.add({.width = 0, .height = 1080});
  desktop.add({.width = 1920, .height = -1});
  EXPECT_EQ(desktop.bounds().width, 0);
  EXPECT_EQ(desktop.bounds().logical_width, 0);
}

TEST(LinuxDisplayGeometryTest, PreservesTheFirstMonitorOriginAndFallsBackToPhysicalDimensions) {
  platf::desktop_geometry_t desktop;
  desktop.add({.offset_x = 800, .offset_y = 300, .width = 1920, .height = 1080, .output_name = "DP-1"});
  const auto &bounds = desktop.bounds();
  EXPECT_EQ(bounds.offset_x, 800);
  EXPECT_EQ(bounds.offset_y, 300);
  EXPECT_EQ(bounds.width, 1920);
  EXPECT_EQ(bounds.height, 1080);
  EXPECT_EQ(bounds.logical_width, 1920);
  EXPECT_EQ(bounds.logical_height, 1080);
  EXPECT_TRUE(bounds.output_name.empty());
  desktop.add({.width = -1, .height = 1080});
  EXPECT_EQ(bounds.width, 1920);
}

TEST(LinuxDisplayGeometryTest, IncludesMonitorsLeftOfAndAboveTheOriginInEitherOrder) {
  std::array monitors {
    platf::touch_port_t {.offset_x = -1920, .offset_y = -1080, .width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080},
    platf::touch_port_t {.offset_x = 0, .offset_y = 0, .width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080},
  };
  for (int order = 0; order < 2; ++order) {
    platf::desktop_geometry_t desktop;
    for (const auto &monitor : monitors) {
      desktop.add(monitor);
    }
    const auto &bounds = desktop.bounds();
    EXPECT_EQ(bounds.offset_x, -1920);
    EXPECT_EQ(bounds.offset_y, -1080);
    EXPECT_EQ(bounds.width, 3840);
    EXPECT_EQ(bounds.height, 2160);
    EXPECT_EQ(bounds.logical_width, 3840);
    EXPECT_EQ(bounds.logical_height, 2160);
    std::ranges::reverse(monitors);
  }
}

TEST(LinuxDisplayGeometryTest, UsesLogicalSizesForMixedScalingAndPreservesGaps) {
  platf::desktop_geometry_t desktop;
  desktop.add({.offset_x = -1920, .offset_y = 0, .width = 3840, .height = 2160, .logical_width = 1920, .logical_height = 1080});
  desktop.add({.offset_x = 300, .offset_y = -720, .width = 2560, .height = 1440, .logical_width = 1280, .logical_height = 720});
  EXPECT_EQ(desktop.bounds().offset_x, -1920);
  EXPECT_EQ(desktop.bounds().offset_y, -720);
  EXPECT_EQ(desktop.bounds().logical_width, 3500);
  EXPECT_EQ(desktop.bounds().logical_height, 1800);
  desktop.add({.offset_x = 1580, .offset_y = 0, .width = 640, .height = 480, .logical_width = 640, .logical_height = 0});
  EXPECT_EQ(desktop.bounds().logical_width, 4140);
}

TEST(LinuxDisplayGeometryTest, PublishesDesktopOriginAndStreamedConnectorThroughTheTouchPort) {
  geometry_display_t display;
  display.width = 3840;
  display.height = 2160;
  display.logical_width = 1920;
  display.logical_height = 1080;
  display.offset_x = -1920;
  display.offset_y = -1080;
  display.output_name = "DP-1";
  platf::desktop_geometry_t desktop;
  desktop.add({.offset_x = -1920, .offset_y = -1080, .width = 3840, .height = 2160, .logical_width = 1920, .logical_height = 1080});
  desktop.add({.width = 1920, .height = 1080, .logical_width = 1920, .logical_height = 1080});
  desktop.apply(display);
  EXPECT_EQ(display.env_offset_x, -1920);
  EXPECT_EQ(display.env_offset_y, -1080);
  EXPECT_EQ(display.env_width, 3840);
  EXPECT_EQ(display.env_height, 2160);
  EXPECT_EQ(display.env_logical_width, 3840);
  EXPECT_EQ(display.env_logical_height, 2160);
  video::config_t config {};
  config.width = 2560;
  config.height = 1080;
  const auto port = video::make_port(&display, config);
  EXPECT_EQ(port.output_name, "DP-1");
  EXPECT_EQ(port.offset_x, -1920);
  EXPECT_EQ(port.offset_y, -1080);
  EXPECT_EQ(port.env_offset_x, -1920);
  EXPECT_EQ(port.env_offset_y, -1080);
  EXPECT_EQ(port.env_logical_width, 3840);
  EXPECT_EQ(port.env_logical_height, 2160);
  EXPECT_FLOAT_EQ(port.scalar_inv, 2.0F);
  EXPECT_FLOAT_EQ(port.scalar_tpcoords, 2.0F);
  EXPECT_FLOAT_EQ(port.client_offsetX, 320.0F);
}
