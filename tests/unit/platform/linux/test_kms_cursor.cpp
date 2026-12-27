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
  using platf::kms::property_value;

  /// A 2x2 image no turn leaves as it is: pixel n holds the byte n four times.
  constexpr std::array<std::uint8_t, 16> upright {0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
  /// The same image turned by a half turn.
  constexpr std::array<std::uint8_t, 16> turned_image {3, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0};

  /**
   * @brief Read the cursor image the way update_cursor() does: again when it is stale, turned back when stored turned.
   *
   * @param turn The half turn state of the capture.
   * @param cursor_rotation Rotation property of the cursor plane, as it is now.
   * @param stored The image the cursor plane holds now.
   * @param image The image read before, replaced when stale.
   * @return `true` if the image was read again.
   */
  bool read_cursor(platf::kms::cursor_half_turn_t &turn, std::uint64_t cursor_rotation, const std::array<std::uint8_t, 16> &stored, std::array<std::uint8_t, 16> &image) {
    if (!turn.cursor_rotated(cursor_rotation)) {
      return false;
    }
    image = stored;
    if (turn.image) {
      half_turn_pixels(image);
    }
    return true;
  }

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

  // 180 degrees back to normal with the same plane and framebuffer size: capture starts over,
  // and the cursor is then placed where the screen has it.
  TEST(KmsCursor, PlaneLosingItsHalfTurnStartsCaptureOver) {
    const platf::kms::cursor_half_turn_t started_turned {.plane = true, .crtc_width = 1920, .crtc_height = 1080};

    EXPECT_FALSE(started_turned.plane_changed(DRM_MODE_ROTATE_180));
    EXPECT_FALSE(started_turned.plane_changed(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y));
    ASSERT_TRUE(started_turned.plane_changed(DRM_MODE_ROTATE_0));

    std::int32_t x = 100;
    std::int32_t y = 200;
    started_turned.place(x, y, 64, 64);
    EXPECT_EQ(x, 1756);
    EXPECT_EQ(y, 816);

    const platf::kms::cursor_half_turn_t started_over {.plane = is_half_turn(DRM_MODE_ROTATE_0), .crtc_width = 1920, .crtc_height = 1080};
    x = 100;
    y = 200;
    started_over.place(x, y, 64, 64);
    EXPECT_EQ(x, 100);
    EXPECT_EQ(y, 200);
  }

  TEST(KmsCursor, PlaneGainingAHalfTurnStartsCaptureOver) {
    const platf::kms::cursor_half_turn_t started_normal {.crtc_width = 1920, .crtc_height = 1080};

    EXPECT_FALSE(started_normal.plane_changed(DRM_MODE_ROTATE_0));
    EXPECT_TRUE(started_normal.plane_changed(DRM_MODE_ROTATE_180));
    EXPECT_TRUE(started_normal.plane_changed(DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y));
  }

  TEST(KmsCursor, PropertyValueIsFoundByItsId) {
    const std::array<std::uint32_t, 3> ids {7, 31, 12};
    const std::array<std::uint64_t, 3> values {70, DRM_MODE_ROTATE_180, 120};

    EXPECT_EQ(property_value(ids, values, 31, DRM_MODE_ROTATE_0), DRM_MODE_ROTATE_180);
    EXPECT_EQ(property_value(ids, values, 99, DRM_MODE_ROTATE_0), DRM_MODE_ROTATE_0);
    EXPECT_EQ(property_value({}, {}, 31, DRM_MODE_ROTATE_180), DRM_MODE_ROTATE_180);
  }

  // The cursor is hidden when capture starts, its plane not rotated; the compositor rotates it
  // with the screen when it shows it, and the image it holds is then upright already.
  TEST(KmsCursor, CursorPlaneRotatedWhenShownIsNotTurnedAgain) {
    platf::kms::cursor_half_turn_t turn {.plane = true, .crtc_width = 1920, .crtc_height = 1080};
    std::array<std::uint8_t, 16> image {};

    // Hidden, plane not rotated: whatever it held would be stored as the screen shows it.
    EXPECT_TRUE(read_cursor(turn, DRM_MODE_ROTATE_0, turned_image, image));
    EXPECT_EQ(image, upright);

    // Shown, plane rotated by the hardware: stored upright, read again and left as it is.
    EXPECT_TRUE(read_cursor(turn, DRM_MODE_ROTATE_180, upright, image));
    EXPECT_FALSE(turn.image);
    EXPECT_EQ(image, upright);
  }

  // Only the rotation of the cursor plane changes, the framebuffer stays: the image is read again either way.
  TEST(KmsCursor, CursorRotationAloneReadsTheImageAgain) {
    platf::kms::cursor_half_turn_t turn {.plane = true, .crtc_width = 1920, .crtc_height = 1080};
    std::array<std::uint8_t, 16> image {};

    EXPECT_FALSE(read_cursor(turn, DRM_MODE_ROTATE_180, upright, image));
    EXPECT_TRUE(read_cursor(turn, DRM_MODE_ROTATE_0, turned_image, image));
    EXPECT_EQ(image, upright);
    EXPECT_FALSE(read_cursor(turn, DRM_MODE_ROTATE_0, turned_image, image));
    EXPECT_TRUE(read_cursor(turn, DRM_MODE_ROTATE_180, upright, image));
    EXPECT_EQ(image, upright);
  }

  TEST(KmsCursor, CursorOnAPlaneThatIsNotTurnedIsNeverTurned) {
    platf::kms::cursor_half_turn_t turn {.crtc_width = 1920, .crtc_height = 1080};

    EXPECT_FALSE(turn.cursor_rotated(DRM_MODE_ROTATE_0));
    EXPECT_FALSE(turn.cursor_rotated(DRM_MODE_ROTATE_180));
    EXPECT_FALSE(turn.image);
  }

}  // namespace
#endif
