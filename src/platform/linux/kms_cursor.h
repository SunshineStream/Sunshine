/**
 * @file src/platform/linux/kms_cursor.h
 * @brief Declarations for drawing the KMS cursor plane onto a plane the hardware turns.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

// lib includes
#include <drm_mode.h>

namespace platf::kms {
  /**
   * @brief Whether a plane's rotation property turns its framebuffer by a half turn on the way to the screen.
   *
   * @param plane_rotation DRM rotation property of the plane (DRM_MODE_ROTATE_* and REFLECT_*).
   * @return `true` for a rotation by 180 degrees, also when it is written as both reflections.
   */
  constexpr bool is_half_turn(std::uint64_t plane_rotation) {
    return plane_rotation == DRM_MODE_ROTATE_180 || plane_rotation == (DRM_MODE_ROTATE_0 | DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y);
  }

  /**
   * @brief Where something placed on the screen lies in a framebuffer the hardware turns by a half turn.
   *
   * A plane's position on the CRTC is in the coordinates of the screen, after the rotation.
   * The captured framebuffer is from before it, so along each axis the position is counted
   * from the other end.
   *
   * @param position Position on the CRTC, along one axis.
   * @param size Size on the CRTC, along the same axis.
   * @param crtc_size Size of the CRTC's mode along the same axis.
   * @return The position in the framebuffer, along that axis.
   */
  constexpr std::int32_t half_turned_position(std::int32_t position, std::uint32_t size, std::uint32_t crtc_size) {
    return static_cast<std::int32_t>(crtc_size) - position - static_cast<std::int32_t>(size);
  }

  /**
   * @brief What the hardware's half turn of the captured plane means for drawing the cursor onto it.
   */
  struct cursor_half_turn_t {
    bool plane {false};  ///< Whether the hardware turns the captured plane by a half turn.
    bool image {false};  ///< Whether the cursor image is stored as the screen shows it, and is turned back before it is drawn.
    std::uint32_t crtc_width {0};  ///< Width of the CRTC's mode.
    std::uint32_t crtc_height {0};  ///< Height of the CRTC's mode.

    /**
     * @brief Move a cursor placed on the CRTC to where it lies in the captured framebuffer.
     *
     * @param x Horizontal position on the CRTC, replaced by the one in the framebuffer.
     * @param y Vertical position on the CRTC, replaced by the one in the framebuffer.
     * @param width Width of the cursor on the CRTC.
     * @param height Height of the cursor on the CRTC.
     */
    constexpr void place(std::int32_t &x, std::int32_t &y, std::uint32_t width, std::uint32_t height) const {
      if (plane) {
        x = half_turned_position(x, width, crtc_width);
        y = half_turned_position(y, height, crtc_height);
      }
    }
  };

  /**
   * @brief Turn an image of 4-byte pixels by a half turn, in place.
   *
   * @param pixels Tightly packed rows of 4-byte pixels.
   */
  inline void half_turn_pixels(std::span<std::uint8_t> pixels) {
    const std::size_t count = pixels.size() / 4;
    for (std::size_t i = 0; i < count / 2; ++i) {
      std::swap_ranges(pixels.begin() + i * 4, pixels.begin() + i * 4 + 4, pixels.begin() + (count - 1 - i) * 4);
    }
  }
}  // namespace platf::kms
