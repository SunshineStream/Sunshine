/**
 * @file tests/unit/platform/linux/test_kmsgrab_rotation.cpp
 * @brief Test how KMS capture turns a screen the compositor rotated back upright.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <tuple>

#ifdef SUNSHINE_BUILD_DRM
  // lib includes
  #include <fcntl.h>
  #include <unistd.h>

  // local includes
  #include "src/platform/linux/graphics.h"
  #include "src/platform/linux/kms_rotation.h"
  #include "src/platform/linux/wayland.h"

namespace {

  using platf::kms::compositor_lookout_t;
  using platf::kms::output_transform_changed;
  using platf::kms::upright_quarter_turns;

  TEST(KmsGrabRotation, NormalOutputIsNotTurned) {
    EXPECT_EQ(upright_quarter_turns(0, DRM_MODE_ROTATE_0), 0);
  }

  TEST(KmsGrabRotation, OutputTurnedByCompositorIsTurnedBack) {
    // Output turned 90 degrees counter-clockwise: turned back by 270.
    EXPECT_EQ(upright_quarter_turns(1, DRM_MODE_ROTATE_0), 3);
    EXPECT_EQ(upright_quarter_turns(2, DRM_MODE_ROTATE_0), 2);
    // Output turned 270 degrees counter-clockwise (GNOME's "right"): turned back by 90.
    EXPECT_EQ(upright_quarter_turns(3, DRM_MODE_ROTATE_0), 1);
  }

  TEST(KmsGrabRotation, OutputTurnedByThePlanesReflectionsIsAlreadyUpright) {
    // Both reflections together are the plane's half turn.
    EXPECT_EQ(upright_quarter_turns(2, DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y), 0);
  }

  TEST(KmsGrabRotation, PlaneThatReflectsIsNotTurned) {
    // The plane changes the picture, so the output transform alone doesn't say how the framebuffer is turned.
    EXPECT_EQ(upright_quarter_turns(3, DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X), 0);
    EXPECT_EQ(upright_quarter_turns(1, DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_Y), 0);
  }

  TEST(KmsGrabRotation, OutputRotatedByThePlaneIsAlreadyUpright) {
    // The hardware turns the scanout: the framebuffer holds the picture upright.
    EXPECT_EQ(upright_quarter_turns(1, DRM_MODE_ROTATE_90), 0);
    EXPECT_EQ(upright_quarter_turns(2, DRM_MODE_ROTATE_180), 0);
    EXPECT_EQ(upright_quarter_turns(3, DRM_MODE_ROTATE_270), 0);
  }

  TEST(KmsGrabRotation, FlippedTransformsAreNotTurned) {
    for (int transform = 4; transform <= 7; ++transform) {
      EXPECT_EQ(upright_quarter_turns(transform, DRM_MODE_ROTATE_0), -1) << transform;
    }
  }

  TEST(KmsGrabRotation, UnknownTransformIsNotTurned) {
    EXPECT_EQ(upright_quarter_turns(-1, DRM_MODE_ROTATE_0), 0);
    EXPECT_EQ(upright_quarter_turns(8, DRM_MODE_ROTATE_0), 0);
  }

  TEST(KmsGrabRotation, OutputTurnedWhileCapturingReinitializes) {
    // Capture starts on an output the compositor shows upside down: the conversion turns it back.
    int output_transform = 2;
    EXPECT_EQ(upright_quarter_turns(output_transform, DRM_MODE_ROTATE_0), 2);
    EXPECT_FALSE(output_transform_changed(2, output_transform));

    // Back to normal, in a framebuffer of the same size: only the transform shows it.
    EXPECT_TRUE(output_transform_changed(0, output_transform));

    // The rebuilt capture takes the new transform, and turns nothing.
    output_transform = 0;
    EXPECT_EQ(upright_quarter_turns(output_transform, DRM_MODE_ROTATE_0), 0);
    EXPECT_FALSE(output_transform_changed(0, output_transform));
  }

  TEST(KmsGrabRotation, QuarterTurnWhileCapturingReinitializes) {
    EXPECT_TRUE(output_transform_changed(3, 0));
    EXPECT_TRUE(output_transform_changed(1, 3));
  }

  TEST(KmsGrabRotation, OutputThatIsNotFollowedNeverReinitializes) {
    EXPECT_FALSE(output_transform_changed(std::nullopt, 0));
    EXPECT_FALSE(output_transform_changed(std::nullopt, 2));
  }

  // A capture that fails after writing descriptors to the image (the output turned, the framebuffer changed size)
  // leaves them to its caller, which closes them. The image must not close those numbers again: by then they
  // can belong to a file or socket opened elsewhere.
  TEST(KmsGrabRotation, FailedCaptureLeavesItsDescriptorsToTheCaller) {
    std::array<int, 2> fds {};
    ASSERT_EQ(pipe(fds.data()), 0);
    const int borrowed = fds[0];
    {
      egl::img_descriptor_t img;
      img.sd.fds.fill(-1);
      img.sd.fds[0] = borrowed;
      img.forget_fds();

      // The caller closes it, and its number is taken by something else before the image is destroyed.
      ASSERT_EQ(close(borrowed), 0);
      ASSERT_EQ(dup2(fds[1], borrowed), borrowed);
    }
    EXPECT_NE(fcntl(borrowed, F_GETFD), -1);
    close(borrowed);
    close(fds[1]);
  }

  // An image that does own its descriptors still closes them.
  TEST(KmsGrabRotation, ImageClosesTheDescriptorsItOwns) {
    std::array<int, 2> fds {};
    ASSERT_EQ(pipe(fds.data()), 0);
    {
      egl::img_descriptor_t img;
      img.sd.fds.fill(-1);
      img.sd.fds[0] = fds[0];
    }
    EXPECT_EQ(fcntl(fds[0], F_GETFD), -1);
    close(fds[1]);
  }

  // A 2560x1440 framebuffer turned a quarter in a 2560x1440 frame is an 810x1440 picture in the middle, at
  // x = 875, where video::make_port() puts it for absolute input. 4:4:4 used to put it at x = 1750.
  TEST(KmsGrabRotation, QuarterTurnedPictureIsCentered) {
    const auto placement = egl::place_picture(2560, 1440, 2560, 1440, 1);
    EXPECT_EQ(placement.width, 810);
    EXPECT_EQ(placement.height, 1440);
    EXPECT_EQ(placement.offsetX, 875);
    EXPECT_EQ(placement.offsetY, 0);
  }

  TEST(KmsGrabRotation, PictureIsCenteredForEveryTurnAndTarget) {
    for (const auto &[out_width, out_height] : {std::tuple {2560, 1440}, std::tuple {1080, 1920}, std::tuple {1920, 1200}}) {
      for (int rotation = 0; rotation < 4; ++rotation) {
        const auto placement = egl::place_picture(2560, 1440, out_width, out_height, rotation);
        // One side fills the frame, the other is centered (to the pixel lost in rounding).
        EXPECT_TRUE(placement.width == out_width || placement.height == out_height) << out_width << "x" << out_height << " " << rotation;
        EXPECT_NEAR(placement.offsetX * 2 + placement.width, out_width, 2) << out_width << "x" << out_height << " " << rotation;
        EXPECT_NEAR(placement.offsetY * 2 + placement.height, out_height, 2) << out_width << "x" << out_height << " " << rotation;
        // Turned a quarter, the picture is taller than wide.
        EXPECT_EQ(placement.height > placement.width, rotation % 2 == 1) << out_width << "x" << out_height << " " << rotation;
      }
    }
  }

  TEST(KmsGrabRotation, CompositorThatAnsweredIsNotLookedFor) {
    compositor_lookout_t lookout;
    const std::chrono::steady_clock::time_point start {};
    EXPECT_FALSE(lookout.due(start, std::chrono::seconds {2}));
    EXPECT_FALSE(lookout.due(start + std::chrono::hours {1}, std::chrono::seconds {2}));
  }

  TEST(KmsGrabRotation, MissingCompositorIsLookedForOncePerInterval) {
    const std::chrono::steady_clock::time_point start {};
    const std::chrono::seconds interval {2};
    compositor_lookout_t lookout {.missing = true, .next_look = start + interval};

    // Not right after capture started, and not at every frame.
    EXPECT_FALSE(lookout.due(start, interval));
    EXPECT_FALSE(lookout.due(start + std::chrono::milliseconds {1999}, interval));
    EXPECT_TRUE(lookout.due(start + interval, interval));
    EXPECT_FALSE(lookout.due(start + interval + std::chrono::milliseconds {16}, interval));
    EXPECT_TRUE(lookout.due(start + interval * 2, interval));
  }

  TEST(KmsGrabRotation, CompositorLostWhileCapturingIsLookedFor) {
    const std::chrono::steady_clock::time_point start {};
    const std::chrono::seconds interval {2};
    compositor_lookout_t lookout {.next_look = start + interval};
    EXPECT_FALSE(lookout.due(start + interval, interval));

    lookout.missing = true;
    EXPECT_TRUE(lookout.due(start + interval, interval));
  }

  #ifdef SUNSHINE_BUILD_WAYLAND
  /**
   * @brief Sets WAYLAND_DISPLAY for one test and puts back what it was.
   */
  class wayland_display_env_t {
  public:
    /**
     * @brief Set or unset WAYLAND_DISPLAY.
     *
     * @param value The value to set, or nullptr to unset it.
     */
    explicit wayland_display_env_t(const char *value) {
      if (const char *old = std::getenv("WAYLAND_DISPLAY")) {  // NOSONAR(cpp:S1874): `_dupenv_s` not available
        before = old;
      }
      if (value) {
        setenv("WAYLAND_DISPLAY", value, 1);
      } else {
        unsetenv("WAYLAND_DISPLAY");
      }
    }

    ~wayland_display_env_t() {
      if (before) {
        setenv("WAYLAND_DISPLAY", before->c_str(), 1);
      } else {
        unsetenv("WAYLAND_DISPLAY");
      }
    }

    wayland_display_env_t(const wayland_display_env_t &) = delete;
    wayland_display_env_t &operator=(const wayland_display_env_t &) = delete;

  private:
    std::optional<std::string> before;  ///< WAYLAND_DISPLAY before the test, if it was set.
  };

  TEST(KmsGrabRotation, NoCompositorIsReachableWithoutWaylandDisplay) {
    const wayland_display_env_t env {nullptr};
    EXPECT_FALSE(wl::reachable());
  }

  TEST(KmsGrabRotation, CompositorThatIsNotRunningIsNotReachable) {
    const wayland_display_env_t env {"/nonexistent/sunshine-test-wayland-0"};
    EXPECT_FALSE(wl::reachable());
  }

  TEST(KmsGrabRotation, WatchThatNeverFollowedAnOutputIsNotLost) {
    const wl::output_watch_t watch;
    EXPECT_FALSE(watch.lost());
  }

  TEST(KmsGrabRotation, GeometryEventOfTheOutputReinitializes) {
    wl::monitor_t monitor {nullptr};
    monitor.wl_listener.geometry(&monitor, nullptr, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "", "", WL_OUTPUT_TRANSFORM_180);
    const int output_transform = monitor.viewport.transform;
    EXPECT_FALSE(output_transform_changed(monitor.viewport.transform, output_transform));

    monitor.wl_listener.geometry(&monitor, nullptr, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_UNKNOWN, "", "", WL_OUTPUT_TRANSFORM_NORMAL);
    EXPECT_TRUE(output_transform_changed(monitor.viewport.transform, output_transform));
  }

  TEST(KmsGrabRotation, WatchWithoutAnOutputReportsNoTransform) {
    wl::output_watch_t watch;
    EXPECT_FALSE(watch.transform().has_value());
  }
  #endif

}  // namespace
#endif
