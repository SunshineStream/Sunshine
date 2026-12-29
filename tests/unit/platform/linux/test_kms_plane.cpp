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
  #include <cstddef>
  #include <cstdint>
  #include <optional>
  #include <span>
  #include <utility>

  #ifdef SUNSHINE_BUILD_DRM
    // lib includes
    #include <xf86drmMode.h>
  #endif

  // local includes
  #include "src/platform/linux/kms_plane.h"

using namespace std::literals;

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

TEST(KmsPlaneCropTest, SelectsUltrawideNextToPortraitMonitor) {
  platf::kms::plane_crop_t crop;
  crop.record("SRC_W", 15, 3440ULL << 16);
  crop.record("SRC_X", 11, 1200ULL << 16);
  crop.record("SRC_H", 16, 1440ULL << 16);
  crop.record("SRC_Y", 12, 159ULL << 16);
  crop.record("CRTC_X", 13, 0);
  crop.record("CRTC_Y", 14, 0);

  const auto origin = crop.origin(4640, 1920, 3440, 1440);
  ASSERT_TRUE(origin);
  EXPECT_EQ(origin->first, 1200);
  EXPECT_EQ(origin->second, 159);
}

TEST(KmsPlaneCropTest, TracksOnlyTheRegionUsedForCapture) {
  struct property_t {
    const char *name;
    std::uint32_t prop_id;
  };

  const property_t x {"SRC_X", 1};
  const property_t y {"SRC_Y", 2};
  const property_t width {"SRC_W", 3};
  const property_t height {"SRC_H", 4};
  const std::array source {
    std::pair {&width, 3440ULL << 16},
    std::pair {&height, 1440ULL << 16},
    std::pair {&x, 1200ULL << 16},
    std::pair {&y, 159ULL << 16},
  };
  platf::kms::capture_region_t region {24, 32, std::nullopt};

  // Neither missing nor scaled properties should replace the CRTC origin or enable per-frame reads.
  region.apply_crop(std::span {source}.first(3), 4640, 1920, 3440, 1440);
  EXPECT_EQ(region.x, 24);
  EXPECT_EQ(region.y, 32);
  EXPECT_FALSE(region.crop);
  region.apply_crop(source, 4640, 1920, 1720, 720);
  EXPECT_EQ(region.x, 24);
  EXPECT_EQ(region.y, 32);
  EXPECT_FALSE(region.crop);

  region.apply_crop(source, 4640, 1920, 3440, 1440);
  EXPECT_EQ(region.x, 1200);
  EXPECT_EQ(region.y, 159);
  ASSERT_TRUE(region.crop);
  const std::array<std::uint32_t, 4> ids {1, 2, 3, 4};
  const std::array<std::uint64_t, 4> values {1200ULL << 16, 159ULL << 16, 3440ULL << 16, 1440ULL << 16};
  EXPECT_TRUE(region.crop->matches(ids, values));
}

TEST(KmsPlaneCropTest, AcceptsZeroOriginAndIgnoresPageFlips) {
  const platf::kms::plane_crop_t crop {{1, 0}, {2, 0}, {3, 1200ULL << 16}, {4, 1920ULL << 16}};
  const auto origin = crop.origin(4640, 1920, 1200, 1920);
  ASSERT_TRUE(origin);
  EXPECT_EQ(*origin, std::make_pair(0, 0));

  const std::array<std::uint32_t, 5> ids {4, 3, 2, 1, 5};
  std::array<std::uint64_t, 5> values {1920ULL << 16, 1200ULL << 16, 0, 0, 42};
  EXPECT_TRUE(crop.matches(ids, values));
  values.back() = 43;
  EXPECT_TRUE(crop.matches(ids, values));
}

TEST(KmsPlaneCropTest, DetectsMovementOrResizeWithoutFramebufferChange) {
  const platf::kms::plane_crop_t crop {{1, 0}, {2, 0}, {3, 1920ULL << 16}, {4, 1080ULL << 16}};
  const std::array<std::uint32_t, 4> ids {1, 2, 3, 4};
  const std::array<std::uint64_t, 4> values {0, 0, 1920ULL << 16, 1080ULL << 16};
  for (std::size_t i = 0; i < values.size(); ++i) {
    auto changed = values;
    changed[i] += 1ULL << 16;
    EXPECT_FALSE(crop.matches(ids, changed));
  }
  EXPECT_FALSE(crop.matches(std::span {ids}.first(3), values));
  EXPECT_FALSE(crop.matches(ids, std::span {values}.first(3)));
}

TEST(KmsPlaneCropTest, KeepsCrtcFallbackWhenSourceCannotBeCopiedDirectly) {
  platf::kms::plane_crop_t crop {{1, 0}, {2, 0}, {3, 1920ULL << 16}, {4, 1080ULL << 16}};
  EXPECT_FALSE(crop.origin(3840, 1080, 1280, 1080));
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 720));
  EXPECT_FALSE(crop.origin(3840, 1080, 0, 1080));
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 0));
  crop.x.value = 1921ULL << 16;
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 1080));
  crop.x.value = 1;
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 1080));
  crop.x.value = 0;
  crop.y.value = 1;
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 1080));
  crop.y.value = 1ULL << 16;
  EXPECT_FALSE(crop.origin(3840, 1080, 1920, 1080));
  crop.y.value = 0;
  for (auto *property : {&crop.x, &crop.y, &crop.width, &crop.height}) {
    const auto id = std::exchange(property->id, 0);
    EXPECT_FALSE(crop.origin(3840, 1080, 1920, 1080));
    property->id = id;
  }
}

  #ifdef SUNSHINE_BUILD_DRM
TEST(KmsPlaneCropTest, ChecksOnlyActiveCropsAndReinitializesOnMovement) {
  const platf::kms::plane_crop_t crop {{1, 0}, {2, 0}, {3, 1920ULL << 16}, {4, 1080ULL << 16}};
  std::array<std::uint32_t, 5> ids {5, 4, 3, 2, 1};
  std::array<std::uint64_t, 5> values {42, 1080ULL << 16, 1920ULL << 16, 0, 0};
  drmModeObjectProperties props {5, ids.data(), values.data()};
  drmModeObjectProperties *current = nullptr;
  unsigned int reads = 0;
  const auto read = [&current, &reads] {
    ++reads;
    return current;
  };

  EXPECT_EQ(platf::kms::check_plane_crop(std::nullopt, true, read), platf::capture_e::ok);
  EXPECT_EQ(platf::kms::check_plane_crop(crop, false, read), platf::capture_e::ok);
  EXPECT_EQ(reads, 0U);

  EXPECT_EQ(platf::kms::check_plane_crop(crop, true, read), platf::capture_e::timeout);
  current = &props;
  EXPECT_EQ(platf::kms::check_plane_crop(crop, true, read), platf::capture_e::ok);
  values.front() = 43;  // Only the framebuffer ID changed.
  EXPECT_EQ(platf::kms::check_plane_crop(crop, true, read), platf::capture_e::ok);
  values.back() = 1920ULL << 16;  // The plane moved to the other monitor.
  EXPECT_EQ(platf::kms::check_plane_crop(crop, true, read), platf::capture_e::reinit);
}
  #endif

#endif
