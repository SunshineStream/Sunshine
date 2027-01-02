/**
 * @file tests/unit/platform/linux/test_kms_plane.cpp
 * @brief Tests for tracking the DRM plane captured by KMS capture.
 */

#ifdef __linux__

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <chrono>
  #include <cstdint>
  #include <map>
  #include <vector>

  #ifdef SUNSHINE_BUILD_DRM
    // lib includes
    #include <drm_fourcc.h>
  #endif

  // local includes
  #include "src/platform/linux/kms_plane.h"

using namespace std::literals;

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;  ///< An arbitrary starting time.
}  // namespace

  #ifdef SUNSHINE_BUILD_DRM
/**
 * @brief The scanout and encoding GPUs can support different layouts for the same RGB format.
 */
TEST(KmsPlaneTest, FallsBackOnlyForAnIncompatibleScanoutLayout) {
  constexpr std::uint64_t intel_modifier = 0x0100000000000008ULL;
  const std::map<std::uint32_t, std::vector<std::uint64_t>> formats {
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
    {DRM_FORMAT_ARGB8888, {DRM_FORMAT_MOD_LINEAR, intel_modifier}},
  };

  EXPECT_TRUE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_XRGB8888, intel_modifier));
  EXPECT_FALSE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_FALSE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_ARGB8888, intel_modifier));
}

/**
 * @brief Missing modifier information must not disable the working direct import path.
 */
TEST(KmsPlaneTest, RetainsDirectCaptureForUnknownLayouts) {
  const std::map<std::uint32_t, std::vector<std::uint64_t>> formats {
    {DRM_FORMAT_XRGB8888, {DRM_FORMAT_MOD_LINEAR}},
    {DRM_FORMAT_ARGB8888, {}},
  };
  EXPECT_FALSE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_INVALID));
  EXPECT_FALSE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_XBGR8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_FALSE(platf::kms::needs_ram_capture(formats, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR));
  EXPECT_FALSE(platf::kms::needs_ram_capture({}, DRM_FORMAT_XRGB8888, DRM_FORMAT_MOD_LINEAR));
}
  #endif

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
