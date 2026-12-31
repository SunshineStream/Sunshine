/**
 * @file tests/unit/platform/linux/test_x11grab.cpp
 * @brief Tests for X11 capture setup when RandR queries fail and for cursor blending.
 */

#ifdef SUNSHINE_BUILD_X11

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <chrono>
  #include <cstdint>
  #include <memory>
  #include <optional>
  #include <string>
  #include <thread>
  #include <utility>
  #include <vector>

  // lib includes
  #include <lizardbyte/common/env.h>
  #include <X11/Xlib.h>

  // local includes
  #include "src/display_device.h"
  #include "src/platform/linux/graphics.h"
  #include "src/platform/linux/x11grab.h"
  #include "src/video.h"

using namespace std::literals;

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

  /**
   * @brief Shows a known cursor and blends it into a small frame at chosen positions.
   */
  struct X11CursorBlendTest: PlatformTestSuite {
    static constexpr int frame_width = 24;  ///< Frame width in pixels.
    static constexpr int frame_height = 20;  ///< Frame height in pixels.
    static constexpr int pixel_size = 4;  ///< Bytes per frame and cursor pixel.
    static constexpr std::uint8_t background = 0x7F;  ///< Value of every frame byte before blending.

    void SetUp() override {
      PlatformTestSuite::SetUp();
      if (std::string name; !lizardbyte::common::get_env("DISPLAY", name)) {
        GTEST_SKIP() << "No X11 display is available";
      }

      // Xvfb resets when its last client disconnects and can refuse connections meanwhile.
      // This connection stays open during the test to prevent further resets.
      for (int attempt = 0; attempt < 50 && !display; ++attempt) {
        display = XOpenDisplay(nullptr);
        if (!display) {
          std::this_thread::sleep_for(20ms);
        }
      }
      if (!display) {
        GTEST_SKIP() << "Could not connect to the X11 display";
      }
      const auto root = DefaultRootWindow(display);

      // Opaque 8x6 two-color cursor in which every row and column is distinct
      constexpr char source_bits[] {0x01, 0x03, 0x07, 0x0F, 0x1F, 0x3F};
      const auto source = XCreateBitmapFromData(display, root, source_bits, 8, 6);
      XColor foreground {.red = 0xFFFF};
      XColor background_color {.blue = 0xFFFF};
      const auto x_cursor = XCreatePixmapCursor(display, source, None, &foreground, &background_color, 3, 2);

      // A grab shows the cursor regardless of which window is under the pointer
      ASSERT_EQ(XGrabPointer(display, root, True, 0, GrabModeAsync, GrabModeAsync, None, x_cursor, CurrentTime), GrabSuccess);
      XSync(display, False);

      blender = platf::x11::cursor_t::make();
      ASSERT_TRUE(blender);
      ASSERT_TRUE(blender->ctx);
      blender->capture(cursor);
      ASSERT_EQ(cursor.width, 8);
      ASSERT_EQ(cursor.height, 6);
    }

    void TearDown() override {
      blender.reset();
      if (display) {
        XCloseDisplay(display);
      }
      PlatformTestSuite::TearDown();
    }

    /**
     * @brief Blend the cursor with its image at a frame position and check every frame pixel.
     *
     * @param left Frame column of the left edge of the cursor image.
     * @param top Frame row of the top edge of the cursor image.
     */
    void expect_blended_at(int left, int top) {
      SCOPED_TRACE(testing::Message() << "cursor image at " << left << "," << top);

      std::vector<std::uint8_t> frame(frame_width * frame_height * pixel_size, background);
      platf::img_t img;
      img.data = frame.data();
      img.width = frame_width;
      img.height = frame_height;
      img.pixel_pitch = pixel_size;
      img.row_pitch = frame_width * pixel_size;

      blender->blend(img, cursor.x - left, cursor.y - top);

      std::vector<std::uint8_t> expected(frame.size(), background);
      for (int y = 0; y < cursor.height; ++y) {
        for (int x = 0; x < cursor.width; ++x) {
          const int column = left + x;
          const int row = top + y;
          if (column >= 0 && column < frame_width && row >= 0 && row < frame_height) {
            std::copy_n(cursor.data + (y * cursor.width + x) * pixel_size, pixel_size, expected.begin() + (row * frame_width + column) * pixel_size);
          }
        }
      }
      EXPECT_EQ(frame, expected);
    }

    Display *display {nullptr};  ///< Connection that owns the cursor and the pointer grab.
    std::optional<platf::x11::cursor_t> blender;  ///< Cursor blender under test.
    egl::cursor_t cursor {};  ///< Image and position of the displayed cursor.
  };
}  // namespace

TEST(X11Outputs, OnlyListsActiveConnectorsAndPreservesCaptureOrder) {
  platf::x11::output_names_t probe;
  probe.add("HDMI-1", false);
  probe.add("DP-1", true);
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

TEST_F(X11GrabTest, DisplayFailsWhenScreenResourcesUnavailable) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(-1, false), 0);
  EXPECT_FALSE(platf::x11_display(platf::mem_type_e::system, "0", capture_config));
}

TEST_F(X11GrabTest, DisplayFailsWhenCrtcInfoUnavailable) {
  ASSERT_EQ(platf::x11::fail_randr_for_testing(0, true), 0);
  EXPECT_FALSE(platf::x11_display(platf::mem_type_e::system, "0", capture_config));
}

TEST_F(X11CursorBlendTest, DrawsWholeCursorInsideDisplay) {
  expect_blended_at(5, 7);
  expect_blended_at(0, 0);
  expect_blended_at(frame_width - cursor.width, frame_height - cursor.height);
}

TEST_F(X11CursorBlendTest, SkipsCursorOutsideDisplay) {
  // Adjacent to each edge
  expect_blended_at(5, -cursor.height);
  expect_blended_at(-cursor.width, 7);
  expect_blended_at(5, frame_height);
  expect_blended_at(frame_width, 7);

  // On another monitor
  expect_blended_at(5, -1000);
  expect_blended_at(-1000, 7);
  expect_blended_at(-1000, -1000);
  expect_blended_at(1000, 1000);
}

TEST_F(X11CursorBlendTest, ClipsCursorCrossingDisplayEdges) {
  expect_blended_at(5, -2);
  expect_blended_at(-3, 7);
  expect_blended_at(-3, -2);
  expect_blended_at(1 - cursor.width, 1 - cursor.height);
  expect_blended_at(5, frame_height - 2);
  expect_blended_at(frame_width - 3, 7);
  expect_blended_at(frame_width - 3, frame_height - 2);
}

#endif
