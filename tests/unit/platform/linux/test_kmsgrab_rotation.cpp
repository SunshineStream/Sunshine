/**
 * @file tests/unit/platform/linux/test_kmsgrab_rotation.cpp
 * @brief Test how KMS capture turns a screen the compositor rotated back upright.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <cstdint>
#include <optional>

#ifdef SUNSHINE_BUILD_DRM
  // local includes
  #include "src/platform/linux/kms_rotation.h"
  #include "src/platform/linux/wayland.h"

namespace {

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

  #ifdef SUNSHINE_BUILD_WAYLAND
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
