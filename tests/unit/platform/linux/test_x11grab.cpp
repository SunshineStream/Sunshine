/**
 * @file tests/unit/platform/linux/test_x11grab.cpp
 * @brief Tests for X11 capture setup when RandR queries fail.
 */

#ifdef SUNSHINE_BUILD_X11

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <cstdint>
  #include <memory>
  #include <string>
  #include <utility>
  #include <vector>

  // local includes
  #include "src/display_device.h"
  #include "src/platform/linux/misc.h"
  #include "src/platform/linux/x11grab.h"
  #include "src/video.h"
  #include "src/video_capture_groups.h"

namespace platf {
  std::shared_ptr<display_t> x11_display(mem_type_e hwdevice_type, const std::string &display_name, const ::video::config_t &config);
}  // namespace platf

namespace {
  const video::config_t capture_config {.width = 1920, .height = 1080, .framerate = 60};

  struct X11GrabTest: PlatformTestSuite {
    void SetUp() override {
      PlatformTestSuite::SetUp();
      if (platf::x11::query_outputs().all.empty()) {
        GTEST_SKIP() << "No X11 display with RandR outputs is available";
      }
    }

    void TearDown() override {
      if (!IsSkipped()) {
        EXPECT_EQ(platf::x11::fail_randr_for_testing(0, false), 0);
      }
      PlatformTestSuite::TearDown();
    }
  };
}  // namespace

TEST(X11Outputs, OnlyListsActiveConnectorsAndPreservesCaptureOrder) {
  platf::x11::output_names_t probe;
  probe.add("HDMI-1", false);
  probe.add("DP-1", true);
  EXPECT_EQ(probe.selectors, (std::vector<std::string> {"", "DP-1"}));
  video::display_switch_state_t state;
  video::encoder_t encoder {};
  state.start_worker();
  state.publish(encoder, {"HDMI-1", "DP-1"}, 1);
  ASSERT_TRUE(state.select("HDMI-1"));
  int current = 1;
  std::uint64_t generation = 0;
  const auto event = std::make_shared<safe::mail_raw_t>()->event<int>("monitor");
  state.poll(event).apply(current, probe.selectors, generation);
  EXPECT_EQ(current, 1);
  state.publish(encoder, probe.selectors, current);
  EXPECT_FALSE(state.select("HDMI-1"));
  EXPECT_TRUE(state.select("DP-1"));
  state.stop_worker();
  EXPECT_EQ(std::move(probe).take_names(true), (std::vector<std::string> {"HDMI-1", "DP-1"}));
  const auto options = display_device::output_options();
  EXPECT_EQ(options.size(), 1);
  EXPECT_TRUE(options.contains("DP-1"));

  platf::x11::output_names_t refresh;
  refresh.add("DP-1", false);
  EXPECT_EQ(std::move(refresh).take_names(true), (std::vector<std::string> {"DP-1"}));
  EXPECT_TRUE(display_device::output_options().empty());
}

TEST(X11Outputs, FallbackProbePreservesPreferredBackendChoices) {
  display_device::set_capture_outputs({"preferred"});
  platf::x11::output_names_t fallback;
  fallback.add("HDMI-1", false);
  fallback.add("DP-1", true);
  EXPECT_EQ(std::move(fallback).take_names(false).size(), 2);
  const auto options = display_device::output_options();
  EXPECT_EQ(options.size(), 1);
  EXPECT_TRUE(options.contains("preferred"));
  display_device::set_capture_outputs({});
}

TEST_F(X11GrabTest, DisplayNamesRetryTransientScreenResourcesFailure) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(2, false), 0);
  EXPECT_FALSE(platf::x11::query_outputs().all.empty());
}

TEST_F(X11GrabTest, DisplayNamesEmptyWhenScreenResourcesKeepFailing) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(-1, false), 0);
  EXPECT_TRUE(platf::x11::query_outputs().all.empty());
}

TEST_F(X11GrabTest, DisplaySucceedsForFirstMonitor) {
  EXPECT_TRUE(platf::x11_display(platf::mem_type_e::system, "0", capture_config));
}

/**
 * @brief A vanished RandR output falls back to the desktop only without a named selection.
 */
TEST_F(X11GrabTest, RejectsDesktopFallbackAfterNamedOutputDisappears) {
  const auto outputs = platf::x11::query_outputs();
  if (outputs.active.empty()) {
    GTEST_SKIP() << "No active RandR output is available";
  }
  const auto &name = outputs.active.front();
  const auto matched = platf::x11_display(platf::mem_type_e::system, name, capture_config);
  ASSERT_TRUE(matched);
  EXPECT_EQ(matched->output_name, name);
  EXPECT_EQ(platf::checked_display(matched, name), matched);

  const std::string missing = "disconnected-output";
  const auto desktop = platf::x11_display(platf::mem_type_e::system, missing, capture_config);
  ASSERT_TRUE(desktop);
  EXPECT_TRUE(desktop->output_name.empty());
  EXPECT_FALSE(platf::checked_display(desktop, missing));
  EXPECT_EQ(platf::checked_display(desktop, {}), desktop);
}

TEST_F(X11GrabTest, DisplayFailsWhenScreenResourcesUnavailable) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(-1, false), 0);
  EXPECT_FALSE(platf::x11_display(platf::mem_type_e::system, "0", capture_config));
}

TEST_F(X11GrabTest, DisplayFailsWhenCrtcInfoUnavailable) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(0, true), 0);
  EXPECT_FALSE(platf::x11_display(platf::mem_type_e::system, "0", capture_config));
}

#endif
