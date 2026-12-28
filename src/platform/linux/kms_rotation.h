/**
 * @file src/platform/linux/kms_rotation.h
 * @brief Declarations for turning a KMS capture upright when the compositor rotates the screen.
 */
#pragma once

// standard includes
#include <cstdint>
#include <optional>

// lib includes
#include <drm_mode.h>

namespace platf::kms {
  /**
   * @brief Quarter turns, counter-clockwise, that bring a captured plane's picture upright.
   *
   * A compositor that rotates an output without the plane's hardware rotation scans out a
   * picture already turned; one that uses the hardware rotation scans out an upright picture
   * and the display turns it. The plane's reflections are part of what the hardware does: both
   * together are a half turn. So the compositor is only taken to have turned the picture when
   * the plane does nothing to it.
   *
   * @param output_transform Wayland output transform (0 normal, 1-3 a turn by 90, 180 or 270
   *        degrees counter-clockwise, 4-7 flipped).
   * @param plane_rotation DRM rotation property of the plane (DRM_MODE_ROTATE_* and REFLECT_*).
   * @return 0-3, or -1 for a flipped transform, which isn't turned back.
   */
  constexpr int upright_quarter_turns(int output_transform, std::uint64_t plane_rotation) {
    if (output_transform < 0 || output_transform > 7) {
      return 0;
    }
    if (output_transform > 3) {
      return -1;
    }
    if (plane_rotation != DRM_MODE_ROTATE_0) {
      return 0;
    }
    // Turned by 90 counter-clockwise (1) is turned back by 270 (3), and the other way round.
    return (4 - output_transform) % 4;
  }

  /**
   * @brief Decide whether the compositor has turned the captured output since capture was initialized.
   *
   * The compositor draws every orientation into a framebuffer of the same size, so the size of
   * the captured framebuffer does not show the change.
   *
   * @param current_transform Transform the compositor reports for the output now, or no value
   *        when the output is not followed.
   * @param output_transform Transform the capture was initialized with.
   * @return `true` when capture has to be reinitialized.
   */
  constexpr bool output_transform_changed(std::optional<int> current_transform, int output_transform) {
    return current_transform.has_value() && *current_transform != output_transform;
  }
}  // namespace platf::kms
