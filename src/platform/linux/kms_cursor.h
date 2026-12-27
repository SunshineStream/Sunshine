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
    std::uint32_t rotation_id {0};  ///< ID of the captured plane's rotation property, or zero if it has none.

    /**
     * @brief Whether the captured plane is turned differently now than when capture started.
     *
     * @param plane_rotation DRM rotation property of the captured plane, as it is now.
     * @return `true` if the plane gained or lost its half turn, which the capture has to start over for.
     */
    constexpr bool plane_changed(std::uint64_t plane_rotation) const {
      return is_half_turn(plane_rotation) != plane;
    }

    /**
     * @brief Take the cursor plane's rotation as it is now.
     *
     * A cursor plane the hardware doesn't turn with the captured one holds the image as the
     * screen shows it: turned, on a screen turned by a half turn. A compositor can set the
     * rotation only when it shows the cursor, so this is asked each time the cursor is read.
     *
     * @param cursor_rotation DRM rotation property of the cursor plane, as it is now.
     * @return `true` if the stored image is to be turned differently than before, so an image read earlier is stale.
     */
    constexpr bool cursor_rotated(std::uint64_t cursor_rotation) {
      const bool turn_image = plane && !is_half_turn(cursor_rotation);
      const bool changed = turn_image != image;
      image = turn_image;
      return changed;
    }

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
   * @brief The value of a property among those read from a DRM object.
   *
   * @param ids IDs of the object's properties.
   * @param values Values of the same properties, in the same order.
   * @param id ID of the property asked for.
   * @param fallback Value to return when the object doesn't have the property.
   * @return The property's value, or `fallback`.
   */
  constexpr std::uint64_t property_value(std::span<const std::uint32_t> ids, std::span<const std::uint64_t> values, std::uint32_t id, std::uint64_t fallback) {
    for (std::size_t i = 0; i < ids.size() && i < values.size(); ++i) {
      if (ids[i] == id) {
        return values[i];
      }
    }
    return fallback;
  }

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
