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
  #include <optional>
  #include <utility>
  #include <vector>

  // local includes
  #include "src/platform/linux/kms_plane.h"

using namespace std::literals;

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;  ///< An arbitrary starting time.
}  // namespace

  #ifdef SUNSHINE_BUILD_DRM
namespace {
  /**
   * @brief A card with two primary planes, an overlay, a cursor and an unreadable plane type.
   */
  struct test_card_t {
    const std::array<std::optional<std::uint64_t>, 5> types {
      DRM_PLANE_TYPE_OVERLAY,
      DRM_PLANE_TYPE_PRIMARY,
      DRM_PLANE_TYPE_PRIMARY,
      DRM_PLANE_TYPE_CURSOR,
      std::nullopt
    };  ///< Plane types in ID order, starting at ID 1.

    const drmModePropertyRes rotation {.name = "rotation"};  ///< Unrelated property.
    const drmModePropertyRes type {.name = "type"};  ///< Immutable plane type.

    /**
     * @brief Simulate a failed descriptor lookup before the plane's readable properties.
     * @param id Plane ID.
     * @return The descriptors and values reported for this plane.
     */
    std::vector<std::pair<const drmModePropertyRes *, std::uint64_t>> plane_props(std::uint32_t id) const {
      std::vector<std::pair<const drmModePropertyRes *, std::uint64_t>> props {
        {nullptr, DRM_PLANE_TYPE_PRIMARY},
        {&rotation, DRM_MODE_ROTATE_0}
      };
      if (const auto value = types.at(id - 1)) {
        props.emplace_back(&type, *value);
      }
      return props;
    }
  };
}  // namespace

TEST(KmsDisplayPlaneTest, TogglingAnOverlayKeepsBothMonitorIndicesStable) {
  const test_card_t card;
  std::array<drmModePlane, 5> planes {};
  for (std::uint32_t i = 0; i < planes.size(); ++i) {
    planes[i].plane_id = i + 1;
    planes[i].crtc_id = i == 2 ? 20 : 10;
    planes[i].fb_id = 100 + i;
  }

  for (const auto overlay_fb : {0U, 100U, 0U}) {
    planes[0].fb_id = overlay_fb;
    std::vector<std::uint32_t> displays;
    for (const auto &plane : planes) {
      if (platf::kms::is_display_plane(plane, card)) {
        displays.push_back(plane.plane_id);
      }
    }
    EXPECT_EQ(displays, (std::vector<std::uint32_t> {2, 3}));
  }
}

TEST(KmsDisplayPlaneTest, DistinguishesOverlayAndHiddenCursorFromMissingType) {
  const test_card_t card;
  drmModePlane plane {};
  plane.plane_id = 1;
  EXPECT_EQ(platf::kms::plane_type(plane, card), DRM_PLANE_TYPE_OVERLAY);
  plane.plane_id = 4;
  EXPECT_EQ(platf::kms::plane_type(plane, card), DRM_PLANE_TYPE_CURSOR);
  EXPECT_FALSE(platf::kms::is_display_plane(plane, card));
  plane.plane_id = 5;
  EXPECT_EQ(platf::kms::plane_type(plane, card), std::nullopt);
  EXPECT_EQ(platf::kms::prop_value_by_name(card.plane_props(5), "rotation"), DRM_MODE_ROTATE_0);
}

TEST(KmsDisplayPlaneTest, SkipsInactivePrimaryPlanes) {
  const test_card_t card;
  drmModePlane plane {};
  plane.plane_id = 2;
  plane.crtc_id = 10;
  EXPECT_FALSE(platf::kms::is_display_plane(plane, card));
  plane.crtc_id = 0;
  plane.fb_id = 100;
  EXPECT_FALSE(platf::kms::is_display_plane(plane, card));
}

TEST(KmsDisplayPlaneTest, RejectsMissingEmptyAndReassignedPlanes) {
  EXPECT_EQ(platf::kms::framebuffer_id(nullptr, 10), 0U);
  drmModePlane plane {};
  plane.crtc_id = 10;
  EXPECT_EQ(platf::kms::framebuffer_id(&plane, 10), 0U);
  plane.fb_id = 100;
  EXPECT_EQ(platf::kms::framebuffer_id(&plane, 10), 100U);
  plane.crtc_id = 20;
  EXPECT_EQ(platf::kms::framebuffer_id(&plane, 10), 0U);
}

TEST(KmsDisplayPlaneTest, RestoringTheSelectedDisplayRestartsTheGracePeriod) {
  using platf::capture_e;
  platf::kms::empty_plane_timer_t timer {250ms};
  drmModePlane plane {};
  plane.fb_id = 101;
  plane.crtc_id = 20;
  EXPECT_EQ(timer.check_framebuffer(&plane, 10, start), capture_e::timeout);
  EXPECT_EQ(timer.check_framebuffer(nullptr, 10, start + 200ms), capture_e::timeout);
  plane.crtc_id = 10;
  EXPECT_EQ(timer.check_framebuffer(&plane, 10, start + 249ms), capture_e::ok);
  EXPECT_EQ(timer.empty_for(start + 249ms), 0ms);

  plane.fb_id = 0;
  EXPECT_EQ(timer.check_framebuffer(&plane, 10, start + 300ms), capture_e::timeout);
  plane.fb_id = 102;
  plane.crtc_id = 20;
  EXPECT_EQ(timer.check_framebuffer(&plane, 10, start + 549ms), capture_e::timeout);
  EXPECT_EQ(timer.check_framebuffer(&plane, 10, start + 550ms), capture_e::reinit);
  EXPECT_EQ(timer.empty_for(start + 550ms), 250ms);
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
