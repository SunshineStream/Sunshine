/**
 * @file src/platform/linux/kms_framebuffer.h
 * @brief Diagnostics for the framebuffer scanned out by a DRM plane.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <span>
#include <string>

// platform includes
#include <drm_fourcc.h>
#include <xf86drmMode.h>

// local includes
#include "src/utility.h"

namespace platf::kms {
  /**
   * @brief Distinguish the current framebuffer layout from the plane's supported formats.
   *
   * @param fb Active framebuffer, or null when only the legacy DRM query succeeded.
   * @param formats FourCC codes advertised by the plane.
   * @return A debug line with the explicit modifier and per-plane strides and offsets when available.
   */
  inline std::string describe_framebuffer(const drmModeFB2 *fb, std::span<const std::uint32_t> formats) {
    std::string result = "KMS framebuffer: ";
    if (fb) {
      result += std::format("format={} modifier=", util::view(fb->pixel_format));
      if ((fb->flags & DRM_MODE_FB_MODIFIERS) && fb->modifier != DRM_FORMAT_MOD_INVALID) {
        result += std::format("{:#x}", fb->modifier);
      } else {
        result += "unknown";
      }
      for (std::size_t i = 0; i < std::size(fb->handles); ++i) {
        if (fb->handles[i]) {
          result += std::format(" plane[{}] pitch={} offset={}", i, fb->pitches[i], fb->offsets[i]);
        }
      }
    } else {
      result += "legacy query, format and modifier unknown";
    }

    result += ", supported formats [";
    for (std::size_t i = 0; i < formats.size(); ++i) {
      if (i != 0) {
        result += ", ";
      }
      result += util::view(formats[i]);
    }
    result += ']';
    return result;
  }
}  // namespace platf::kms
