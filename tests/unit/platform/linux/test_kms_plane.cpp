/**
 * @file tests/unit/platform/linux/test_kms_plane.cpp
 * @brief Tests for tracking the DRM plane captured by KMS capture.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <chrono>
  #include <cstdint>

  #ifdef SUNSHINE_BUILD_DRM
    // lib includes
    #include <drm_fourcc.h>
    #include <xf86drmMode.h>

    // local includes
    #include "src/platform/linux/kms_framebuffer.h"
  #endif

  // local includes
  #include "src/platform/linux/kms_plane.h"

using namespace std::literals;

  #ifdef SUNSHINE_BUILD_DRM
TEST(KmsFramebufferTest, ReportsActiveLayoutSeparatelyFromSupportedFormats) {
  drmModeFB2 fb {};
  fb.pixel_format = DRM_FORMAT_XRGB8888;
  fb.flags = DRM_MODE_FB_MODIFIERS;
  fb.modifier = I915_FORMAT_MOD_Y_TILED_CCS;
  fb.handles[0] = 7;
  fb.handles[1] = 7;
  fb.pitches[0] = 7680;
  fb.pitches[1] = 256;
  fb.offsets[1] = 8388608;
  const std::array<std::uint32_t, 2> formats {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888};

  EXPECT_EQ(platf::kms::describe_framebuffer(&fb, formats),
            "KMS framebuffer: format=XR24 modifier=0x100000000000004 plane[0] pitch=7680 offset=0 "
            "plane[1] pitch=256 offset=8388608, supported formats [AR24, XR24]");
}

TEST(KmsFramebufferTest, DistinguishesLinearFromUnspecifiedAndInvalidModifiers) {
  drmModeFB2 fb {};
  fb.pixel_format = DRM_FORMAT_XRGB8888;
  fb.modifier = DRM_FORMAT_MOD_LINEAR;
  const std::array<std::uint32_t, 1> formats {DRM_FORMAT_XRGB8888};
  EXPECT_TRUE(platf::kms::describe_framebuffer(&fb, formats).contains("modifier=unknown"));

  fb.flags = DRM_MODE_FB_MODIFIERS;
  EXPECT_EQ(platf::kms::describe_framebuffer(&fb, formats), "KMS framebuffer: format=XR24 modifier=0x0, supported formats [XR24]");
  fb.modifier = DRM_FORMAT_MOD_INVALID;
  EXPECT_TRUE(platf::kms::describe_framebuffer(&fb, formats).contains("modifier=unknown"));
}

TEST(KmsFramebufferTest, AcceptsLegacyFramebufferAndEmptyFormatList) {
  EXPECT_EQ(platf::kms::describe_framebuffer(nullptr, {}), "KMS framebuffer: legacy query, format and modifier unknown, supported formats []");
}
  #endif

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;  ///< An arbitrary starting time.
}  // namespace

TEST(KmsEmptyPlaneTimerTest, NeverDueWhilePlaneHasFramebuffer) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(true, start));
  EXPECT_FALSE(timer.update(true, start + 10s));
  EXPECT_EQ(timer.empty_for(start + 10s), 0ms);
}

TEST(KmsEmptyPlaneTimerTest, DueOnceEmptyForTheDelay) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(false, start));
  EXPECT_FALSE(timer.update(false, start + 249ms));
  EXPECT_TRUE(timer.update(false, start + 250ms));
  EXPECT_EQ(timer.empty_for(start + 300ms), 300ms);
}

TEST(KmsEmptyPlaneTimerTest, FramebufferReturningResetsTheDelay) {
  platf::kms::empty_plane_timer_t timer {250ms};
  EXPECT_FALSE(timer.update(false, start));
  EXPECT_FALSE(timer.update(true, start + 200ms));
  EXPECT_FALSE(timer.update(false, start + 300ms));
  EXPECT_FALSE(timer.update(false, start + 500ms));
  EXPECT_TRUE(timer.update(false, start + 550ms));
}

#endif
