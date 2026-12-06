/**
 * @file tests/unit/platform/linux/test_kmsgrab_rotation.cpp
 * @brief Test how KMS capture turns a screen the compositor rotated back upright.
 */
// test includes
#include "../../../tests_common.h"

// standard includes
#include <cstdint>

#ifdef SUNSHINE_BUILD_DRM
  // lib includes
  #include <drm_mode.h>

namespace platf::kms {

  int upright_quarter_turns(int output_transform, std::uint64_t plane_rotation);

}  // namespace platf::kms

namespace {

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

  TEST(KmsGrabRotation, ReflectionBitsOfAnUnrotatedPlaneDontStopTheTurn) {
    EXPECT_EQ(upright_quarter_turns(3, DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X), 1);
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

}  // namespace
#endif
