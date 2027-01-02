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
  #include <memory>
  #include <new>
  #include <optional>
  #include <vector>

  #ifdef SUNSHINE_BUILD_DRM
    // platform includes
    #include <xf86drm.h>
  #endif

  // local includes
  #include "src/platform/linux/kms_plane.h"

using namespace std::literals;

namespace {
  const auto start = std::chrono::steady_clock::time_point {} + 1h;  ///< An arbitrary starting time.
}  // namespace

  #ifdef SUNSHINE_BUILD_DRM
namespace {
  /**
   * @brief Simulate a missing descriptor followed by rotation and plane type.
   * @param id Property ID.
   * @return A descriptor to be released by drmModeFreeProperty, or null for an unknown ID.
   */
  drmModePropertyRes *lookup_property(int, std::uint32_t id) {
    if (id != 2 && id != 3) {
      return nullptr;
    }
    auto *storage = static_cast<drmModePropertyRes *>(drmMalloc(sizeof(drmModePropertyRes)));
    if (!storage) {
      throw std::bad_alloc {};
    }
    return std::construct_at(storage, id == 2 ? drmModePropertyRes {.prop_id = id, .name = "rotation"} : drmModePropertyRes {.prop_id = id, .name = "type"});
  }

  /**
   * @brief Read simulated DRM properties through the capture backend.
   * @param type Plane type, or no value if the type is missing.
   * @return Readable descriptors and values.
   */
  platf::kms::properties_t plane_props(std::optional<std::uint64_t> type) {
    std::array<std::uint32_t, 3> ids {1, 2, 3};
    std::array<std::uint64_t, 3> values {DRM_PLANE_TYPE_PRIMARY, DRM_MODE_ROTATE_0, type.value_or(0)};
    const drmModeObjectProperties object {
      .count_props = type ? 3U : 2U,
      .props = ids.data(),
      .prop_values = values.data()
    };
    return platf::kms::read_properties(-1, &object, lookup_property);
  }
}  // namespace

TEST(KmsDisplayPlaneTest, SkipsFailedDescriptorsWithoutShiftingPropertyValues) {
  EXPECT_TRUE(platf::kms::read_properties(-1, nullptr, lookup_property).empty());
  const auto props = plane_props(DRM_PLANE_TYPE_CURSOR);
  ASSERT_EQ(props.size(), 2U);
  EXPECT_EQ(props.front().first->prop_id, 2U);
  EXPECT_EQ(props.front().second, DRM_MODE_ROTATE_0);
  EXPECT_EQ(props.back().first->prop_id, 3U);
  EXPECT_EQ(props.back().second, DRM_PLANE_TYPE_CURSOR);
}

TEST(KmsDisplayPlaneTest, TogglingAnOverlayKeepsBothMonitorIndicesStable) {
  const std::array properties {
    plane_props(DRM_PLANE_TYPE_OVERLAY),
    plane_props(DRM_PLANE_TYPE_PRIMARY),
    plane_props(DRM_PLANE_TYPE_PRIMARY),
    plane_props(DRM_PLANE_TYPE_CURSOR),
    plane_props(std::nullopt)
  };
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
      if (platf::kms::is_display_plane(plane, properties.at(plane.plane_id - 1))) {
        displays.push_back(plane.plane_id);
      }
    }
    EXPECT_EQ(displays, (std::vector<std::uint32_t> {2, 3}));
  }
}

TEST(KmsDisplayPlaneTest, DistinguishesOverlayFromMissingType) {
  using platf::kms::prop_value_by_name;
  EXPECT_EQ(prop_value_by_name(plane_props(DRM_PLANE_TYPE_OVERLAY), "type"), DRM_PLANE_TYPE_OVERLAY);
  EXPECT_EQ(prop_value_by_name(plane_props(std::nullopt), "type"), std::nullopt);
  EXPECT_EQ(prop_value_by_name(plane_props(std::nullopt), "rotation"), DRM_MODE_ROTATE_0);
  EXPECT_EQ(prop_value_by_name({}, "type"), std::nullopt);
}

TEST(KmsDisplayPlaneTest, MatchesHiddenCursorOnlyToCompatibleCrtcs) {
  using platf::kms::is_cursor_plane;
  const auto cursor = plane_props(DRM_PLANE_TYPE_CURSOR);
  drmModePlane plane {};
  plane.possible_crtcs = 1U | (1U << 31);
  EXPECT_TRUE(is_cursor_plane(plane, cursor, 0));
  EXPECT_TRUE(is_cursor_plane(plane, cursor, 31));
  EXPECT_FALSE(is_cursor_plane(plane, cursor, 1));
  EXPECT_FALSE(is_cursor_plane(plane, cursor, -1));
  EXPECT_FALSE(is_cursor_plane(plane, cursor, 32));
  EXPECT_FALSE(is_cursor_plane(plane, plane_props(DRM_PLANE_TYPE_OVERLAY), 0));
  EXPECT_FALSE(is_cursor_plane(plane, plane_props(std::nullopt), 0));
  EXPECT_FALSE(platf::kms::is_display_plane(plane, cursor));
}

TEST(KmsDisplayPlaneTest, SkipsInactivePrimaryPlanes) {
  const auto primary = plane_props(DRM_PLANE_TYPE_PRIMARY);
  drmModePlane plane {};
  plane.plane_id = 2;
  plane.crtc_id = 10;
  EXPECT_FALSE(platf::kms::is_display_plane(plane, primary));
  plane.crtc_id = 0;
  plane.fb_id = 100;
  EXPECT_FALSE(platf::kms::is_display_plane(plane, primary));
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
