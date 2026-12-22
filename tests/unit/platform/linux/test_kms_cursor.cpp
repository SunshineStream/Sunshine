/**
 * @file tests/unit/platform/linux/test_kms_cursor.cpp
 * @brief Test where KMS capture draws the cursor on a plane the hardware turns by a half turn.
 */
// test includes
#include "../../../tests_common.h"

#ifdef SUNSHINE_BUILD_DRM
  // standard includes
  #include <array>
  #include <cstdint>

  // local includes
  #include "src/platform/linux/kms_cursor.h"

namespace {

  using platf::kms::half_turn_pixels;
  using platf::kms::half_turned_position;
  using platf::kms::is_half_turn;

  TEST(KmsCursor, RotationBy180AndBothReflectionsAreAHalfTurn) {
    EXPECT_TRUE(is_half_turn(DRM_MODE_ROTATE_180));
    EXPECT_TRUE(is_half_turn(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y));
  }

  TEST(KmsCursor, OtherRotationsAreNotAHalfTurn) {
    EXPECT_FALSE(is_half_turn(DRM_MODE_ROTATE_0));
    EXPECT_FALSE(is_half_turn(DRM_MODE_ROTATE_90));
    EXPECT_FALSE(is_half_turn(DRM_MODE_ROTATE_270));
    EXPECT_FALSE(is_half_turn(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X));
    EXPECT_FALSE(is_half_turn(DRM_MODE_ROTATE_180 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y));
  }

  TEST(KmsCursor, PositionIsCountedFromTheOtherEnd) {
    // A 256 pixel cursor plane at the left and top of a 3840x2160 screen is at the right and bottom of the framebuffer.
    EXPECT_EQ(half_turned_position(0, 256, 3840), 3584);
    EXPECT_EQ(half_turned_position(0, 256, 2160), 1904);
    EXPECT_EQ(half_turned_position(3584, 256, 3840), 0);

    // Turned twice, it is where it was.
    EXPECT_EQ(half_turned_position(half_turned_position(2724, 256, 3840), 256, 3840), 2724);
  }

  TEST(KmsCursor, CursorPartlyOffTheScreenStaysPartlyOff) {
    // 23 pixels left on the screen at its right edge: 23 pixels at the left edge of the framebuffer.
    EXPECT_EQ(half_turned_position(3817, 256, 3840), -233);
    EXPECT_EQ(half_turned_position(-233, 256, 3840), 3817);
  }

  TEST(KmsCursor, CursorIsPlacedInTheFramebufferOfAHalfTurnedPlane) {
    std::int32_t x = 2724;
    std::int32_t y = 2137;
    const platf::kms::cursor_half_turn_t turned {.plane = true, .crtc_width = 3840, .crtc_height = 2160};

    turned.place(x, y, 256, 256);

    EXPECT_EQ(x, 860);
    EXPECT_EQ(y, -233);
  }

  TEST(KmsCursor, CursorStaysWhereItIsOnAPlaneThatIsNotTurned) {
    std::int32_t x = 2724;
    std::int32_t y = 2137;
    const platf::kms::cursor_half_turn_t not_turned {.crtc_width = 3840, .crtc_height = 2160};

    not_turned.place(x, y, 256, 256);

    EXPECT_EQ(x, 2724);
    EXPECT_EQ(y, 2137);
  }

  TEST(KmsCursor, HalfTurnReversesThePixelsAndKeepsTheirBytes) {
    // A 3x2 image: pixel n holds the bytes n0..n3.
    std::array<std::uint8_t, 24> pixels {};
    for (std::size_t i = 0; i < pixels.size(); ++i) {
      pixels[i] = static_cast<std::uint8_t>((i / 4) * 16 + i % 4);
    }

    half_turn_pixels(pixels);

    for (std::size_t i = 0; i < pixels.size(); ++i) {
      EXPECT_EQ(pixels[i], (5 - i / 4) * 16 + i % 4) << i;
    }
  }

  TEST(KmsCursor, HalfTurnOfAnOddNumberOfPixelsKeepsTheMiddleOne) {
    std::array<std::uint8_t, 12> pixels {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};

    half_turn_pixels(pixels);

    EXPECT_EQ(pixels, (std::array<std::uint8_t, 12> {9, 10, 11, 12, 5, 6, 7, 8, 1, 2, 3, 4}));
  }

}  // namespace
#endif
