/**
 * @file src/platform/macos/display_helpers.mm
 * @brief Definitions for display geometry and pixel buffer helpers shared by the macOS capture backends.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

// platform includes
#import <AppKit/AppKit.h>

// local includes
#include "src/logging.h"
#include "src/platform/macos/display_helpers.h"

namespace platf::display_helpers {
  using namespace std::literals;

  namespace {
#if defined(__arm64__) || defined(__aarch64__)
    /**
     * @brief Find the AppKit screen matching a CoreGraphics display ID.
     *
     * @param display_id CoreGraphics display identifier.
     * @return Matching `NSScreen`, or `nil` if not found.
     */
    NSScreen *find_screen(CGDirectDisplayID display_id) {
      for (NSScreen *screen in [NSScreen screens]) {
        NSNumber *screen_number = screen.deviceDescription[@"NSScreenNumber"];
        if (screen_number && screen_number.unsignedIntValue == display_id) {
          return screen;
        }
      }
      return nil;
    }
#endif

    /**
     * @brief Fill one plane of a locked pixel buffer.
     *
     * @param base Base address of the plane.
     * @param bytes Size of the plane in bytes, including row padding.
     * @param format Pixel format of the buffer.
     * @param plane Plane index; 0 is luma, 1 is interleaved chroma.
     */
    void fill_plane_black(void *base, std::size_t bytes, OSType format, std::size_t plane) {
      if (format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) {
        std::memset(base, plane == 0 ? 16 : 128, bytes);
      } else if (format == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange) {
        // x420 stores each 10-bit sample in the high bits of a 16-bit word.
        const auto value = static_cast<std::uint16_t>((plane == 0 ? 64 : 512) << 6);
        std::fill_n(static_cast<std::uint16_t *>(base), bytes / sizeof(std::uint16_t), value);
      } else {
        std::memset(base, 0, bytes);
      }
    }
  }  // namespace

  void fill_black(CVPixelBufferRef pixel_buffer) {
    CVPixelBufferLockBaseAddress(pixel_buffer, 0);

    const auto format = CVPixelBufferGetPixelFormatType(pixel_buffer);
    if (CVPixelBufferIsPlanar(pixel_buffer)) {
      for (std::size_t plane = 0; plane < CVPixelBufferGetPlaneCount(pixel_buffer); ++plane) {
        fill_plane_black(
          CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, plane),
          CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, plane) * CVPixelBufferGetHeightOfPlane(pixel_buffer, plane),
          format,
          plane
        );
      }
    } else {
      fill_plane_black(
        CVPixelBufferGetBaseAddress(pixel_buffer),
        CVPixelBufferGetBytesPerRow(pixel_buffer) * CVPixelBufferGetHeight(pixel_buffer),
        format,
        0
      );
    }

    CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);
  }

  CGRect active_desktop_bounds(CGDirectDisplayID fallback_display) {
    std::uint32_t display_count {};
    if (CGGetActiveDisplayList(0, nullptr, &display_count) != kCGErrorSuccess || display_count == 0) {
      return CGDisplayBounds(fallback_display);
    }

    std::vector<CGDirectDisplayID> displays(display_count);
    if (CGGetActiveDisplayList(display_count, displays.data(), &display_count) != kCGErrorSuccess || display_count == 0) {
      return CGDisplayBounds(fallback_display);
    }

    auto bounds = CGDisplayBounds(displays.front());
    for (std::uint32_t index = 1; index < display_count; ++index) {
      bounds = CGRectUnion(bounds, CGDisplayBounds(displays[index]));
    }
    return bounds;
  }

  void apply_display_geometry(display_t &display, CGRect selected_display_bounds, CGRect desktop_bounds) {
    display.offset_x = static_cast<int>(selected_display_bounds.origin.x);
    display.offset_y = static_cast<int>(selected_display_bounds.origin.y);
    display.logical_width = static_cast<int>(selected_display_bounds.size.width);
    display.logical_height = static_cast<int>(selected_display_bounds.size.height);
    display.env_offset_x = static_cast<int>(desktop_bounds.origin.x);
    display.env_offset_y = static_cast<int>(desktop_bounds.origin.y);
    display.env_logical_width = static_cast<int>(desktop_bounds.size.width);
    display.env_logical_height = static_cast<int>(desktop_bounds.size.height);
    display.env_width = display.env_logical_width;
    display.env_height = display.env_logical_height;
  }

  void init_display_geometry(display_t &display, CGDirectDisplayID display_id) {
    apply_display_geometry(display, CGDisplayBounds(display_id), active_desktop_bounds(display_id));

    BOOST_LOG(debug) << "Selected display bounds: "sv << display.offset_x << 'x' << display.offset_y << ' '
                     << display.logical_width << 'x' << display.logical_height;
    BOOST_LOG(debug) << "Active desktop bounds: "sv << display.env_offset_x << 'x' << display.env_offset_y << ' '
                     << display.env_logical_width << 'x' << display.env_logical_height;
  }

  bool supports_hdr_capture() {
#if defined(__arm64__) || defined(__aarch64__)
    if (@available(macOS 15.0, *)) {
      return true;
    }
#endif
    return false;
  }

  bool is_display_hdr_from_edr(double max_potential_edr) {
    return std::isfinite(max_potential_edr) && max_potential_edr > 1.0;
  }

  bool should_capture_hdr(bool hdr_fallback, int dynamic_range) {
    return !hdr_fallback && dynamic_range > 0;
  }

  bool is_display_hdr(CGDirectDisplayID display_id) {
#if defined(__arm64__) || defined(__aarch64__)
    if (@available(macOS 15.0, *)) {
      @autoreleasepool {
        NSScreen *screen = find_screen(display_id);
        return screen != nil && is_display_hdr_from_edr(screen.maximumPotentialExtendedDynamicRangeColorComponentValue);
      }
    }
#else
    (void) display_id;
#endif
    return false;
  }

  bool populate_hdr_metadata(double max_potential_edr, double max_reference_edr, SS_HDR_METADATA &metadata) {
    std::memset(&metadata, 0, sizeof(metadata));
    if (!is_display_hdr_from_edr(max_potential_edr)) {
      return false;
    }

    // SCCaptureDynamicRangeHDRCanonicalDisplay + kCGColorSpaceITUR_2100_PQ delivers Rec. 2020 PQ
    // frames, so report Rec. 2020 primaries and D65 white point (scaled by 50000).
    metadata.displayPrimaries[0].x = 35400;  // 0.708
    metadata.displayPrimaries[0].y = 14600;  // 0.292
    metadata.displayPrimaries[1].x = 8500;  // 0.170
    metadata.displayPrimaries[1].y = 39850;  // 0.797
    metadata.displayPrimaries[2].x = 6550;  // 0.131
    metadata.displayPrimaries[2].y = 2300;  // 0.046
    metadata.whitePoint.x = 15635;  // 0.3127
    metadata.whitePoint.y = 16450;  // 0.3290

    if (std::isfinite(max_reference_edr) && max_reference_edr > 1.0) {
      metadata.maxDisplayLuminance = static_cast<std::uint16_t>(
        std::clamp<long>(std::lround(max_reference_edr * 100.0), 100L, 10000L)
      );
    } else {
      metadata.maxDisplayLuminance = 1000;
    }

    metadata.minDisplayLuminance = 50;  // 0.005 nits in 0.0001-nit units
    metadata.maxContentLightLevel = 0;
    metadata.maxFrameAverageLightLevel = 0;
    return true;
  }

  bool get_display_hdr_metadata(CGDirectDisplayID display_id, SS_HDR_METADATA &metadata) {
    std::memset(&metadata, 0, sizeof(metadata));
#if defined(__arm64__) || defined(__aarch64__)
    if (@available(macOS 15.0, *)) {
      @autoreleasepool {
        NSScreen *screen = find_screen(display_id);
        if (!screen) {
          return false;
        }
        return populate_hdr_metadata(
          screen.maximumPotentialExtendedDynamicRangeColorComponentValue,
          screen.maximumReferenceExtendedDynamicRangeColorComponentValue,
          metadata
        );
      }
    }
#else
    (void) display_id;
#endif
    return false;
  }
}  // namespace platf::display_helpers
