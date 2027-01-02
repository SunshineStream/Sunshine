/**
 * @file src/platform/linux/kms_plane.h
 * @brief Declarations for tracking the DRM plane captured by KMS capture.
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

// local includes
#include "src/platform/common.h"

namespace platf::kms {
  /**
   * @brief The source rectangle of a DRM plane within a shared framebuffer.
   *
   * Cache the property IDs with the initial 16.16 values so refresh can check for a
   * moved crop without looking up property names again.
   */
  struct plane_crop_t {
    /**
     * @brief A DRM property and its value when capture started.
     */
    struct property_t {
      std::uint32_t id {};  ///< Property ID, or zero if unavailable.
      std::uint64_t value {};  ///< Source coordinate or extent in 16.16 pixels.
    };

    property_t x;  ///< SRC_X.
    property_t y;  ///< SRC_Y.
    property_t width;  ///< SRC_W.
    property_t height;  ///< SRC_H.

    /**
     * @brief Keep the source properties from the plane selected for capture.
     *
     * @param name DRM property name.
     * @param id Property ID used for subsequent reads.
     * @param value Initial property value.
     */
    void record(std::string_view name, std::uint32_t id, std::uint64_t value) {
      if (name == "SRC_X") {
        x = {id, value};
      } else if (name == "SRC_Y") {
        y = {id, value};
      } else if (name == "SRC_W") {
        width = {id, value};
      } else if (name == "SRC_H") {
        height = {id, value};
      }
    }

    /**
     * @brief Check that the plane describes an unscaled, whole-pixel crop we can copy directly.
     *
     * @param fb_width Framebuffer width in pixels.
     * @param fb_height Framebuffer height in pixels.
     * @param capture_width Width read by the capture backend.
     * @param capture_height Height read by the capture backend.
     * @return Pixel origin, or no value to keep the legacy CRTC coordinates.
     */
    std::optional<std::pair<int, int>> origin(std::uint32_t fb_width, std::uint32_t fb_height, std::uint32_t capture_width, std::uint32_t capture_height) const {
      if (!x.id || !y.id || !width.id || !height.id || !capture_width || !capture_height) {
        return std::nullopt;
      }
      if (width.value != (std::uint64_t {capture_width} << 16) || height.value != (std::uint64_t {capture_height} << 16)) {
        return std::nullopt;
      }
      const auto left = x.value >> 16;
      const auto top = y.value >> 16;
      if ((x.value & 0xffff) || (y.value & 0xffff) || left + capture_width > fb_width || top + capture_height > fb_height) {
        return std::nullopt;
      }
      return std::pair {static_cast<int>(left), static_cast<int>(top)};
    }

    /**
     * @brief Compare the current plane properties with the crop used by the encoder.
     *
     * @param ids Property IDs from the same plane.
     * @param values Current property values in the same order.
     * @return True if the complete source rectangle is unchanged.
     */
    bool matches(std::span<const std::uint32_t> ids, std::span<const std::uint64_t> values) const {
      for (const auto &property : {x, y, width, height}) {
        const auto it = std::ranges::find(ids, property.id);
        const auto index = static_cast<std::size_t>(it - ids.begin());
        if (it == ids.end() || index >= values.size() || values[index] != property.value) {
          return false;
        }
      }
      return true;
    }
  };

  /**
   * @brief Visible part of a cursor along one axis of the captured display.
   */
  struct cursor_span_t {
    std::size_t source {};  ///< First visible pixel in the cursor.
    std::size_t destination {};  ///< First pixel to blend in the frame.
    std::size_t length {};  ///< Number of visible pixels.
  };

  /**
   * @brief Intersect a cursor plane with the display in CRTC coordinates.
   *
   * @param position Cursor position relative to the display, independent of the framebuffer crop.
   * @param extent Width or height of the cursor image.
   * @param frame_size Width or height of the captured frame.
   * @return Corresponding source and destination ranges, empty when the cursor is off screen.
   */
  constexpr cursor_span_t clip_cursor_axis(std::int32_t position, std::uint32_t extent, std::int32_t frame_size) {
    // Widen before adding the unsigned extent so even an extreme negative origin stays signed.
    const std::int64_t first = std::max(0, position);
    const auto last = std::min<std::int64_t>(frame_size, static_cast<std::int64_t>(position) + extent);
    if (last <= first) {
      return {};
    }

    return {
      static_cast<std::size_t>(first - position),
      static_cast<std::size_t>(first),
      static_cast<std::size_t>(last - first),
    };
  }

  /**
   * @brief Composite one premultiplied BGRA cursor pixel over the captured pixel.
   *
   * @param src Cursor pixel.
   * @param dst Frame pixel. A translucent cursor preserves its alpha byte.
   */
  inline void blend_cursor_pixel(std::span<const std::uint8_t, 4> src, std::span<std::uint8_t, 4> dst) {
    if (const auto alpha = src[3]; alpha == 255) {
      std::ranges::copy(src, dst.begin());
    } else {
      for (std::size_t channel = 0; channel < 3; ++channel) {
        dst[channel] = src[channel] + (dst[channel] * (255 - alpha) + 127) / 255;
      }
    }
  }

  /**
   * @brief Blend an unscaled KMS cursor into the cropped RAM frame.
   *
   * @param img Captured BGRA image, including its row stride.
   * @param x Horizontal cursor position on the selected CRTC.
   * @param y Vertical cursor position on the selected CRTC.
   * @param width Source width in pixels.
   * @param height Source height in pixels.
   * @param pixels Packed BGRA cursor pixels with premultiplied alpha.
   */
  inline void blend_cursor(img_t &img, std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> pixels) {
    const auto horizontal = clip_cursor_axis(x, width, img.width);
    const auto vertical = clip_cursor_axis(y, height, img.height);
    if (!horizontal.length || !vertical.length) {
      return;
    }

    for (std::size_t row = 0; row < vertical.length; ++row) {
      const auto offset = (vertical.source + row) * width + horizontal.source;
      const auto *src = pixels.data() + offset * 4;
      auto *dst = img.data + (vertical.destination + row) * img.row_pitch + horizontal.destination * img.pixel_pitch;
      for (std::size_t col = 0; col < horizontal.length; ++col) {
        blend_cursor_pixel(std::span<const std::uint8_t, 4> {src, 4}, std::span<std::uint8_t, 4> {dst, 4});
        src += 4;
        dst += img.pixel_pitch;
      }
    }
  }

  /**
   * @brief Origin of the captured pixels and the plane properties that selected it.
   *
   * Desktop coordinates for input are independent of this framebuffer region.
   */
  struct capture_region_t {
    int x {};  ///< Horizontal pixel offset in the framebuffer.
    int y {};  ///< Vertical pixel offset in the framebuffer.
    std::optional<plane_crop_t> crop;  ///< Properties to monitor when the plane supplies a usable crop.

    /**
     * @brief Replace the CRTC origin only when the whole plane can be copied without scaling.
     *
     * @tparam Properties Range of DRM property handles paired with their current values.
     * @param props Properties read from the selected plane.
     * @param fb_width Framebuffer width in pixels.
     * @param fb_height Framebuffer height in pixels.
     * @param capture_width Width after accounting for plane rotation.
     * @param capture_height Height after accounting for plane rotation.
     */
    template<class Properties>
    void apply_crop(const Properties &props, std::uint32_t fb_width, std::uint32_t fb_height, std::uint32_t capture_width, std::uint32_t capture_height) {
      plane_crop_t source;
      for (const auto &[prop, value] : props) {
        source.record(prop->name, prop->prop_id, value);
      }
      if (const auto origin = source.origin(fb_width, fb_height, capture_width, capture_height)) {
        x = origin->first;
        y = origin->second;
        crop = source;
      }
    }
  };

  /**
   * @brief Decide whether the next frame can use the original capture region.
   *
   * @tparam ReadProperties Callable returning the current DRM object properties or null on failure.
   * @param crop Source rectangle selected at startup, if the framebuffer is shared.
   * @param has_fb Whether this plane currently scans out a framebuffer.
   * @param read_properties Read the selected plane only when a crop needs checking.
   * @return Retry a failed read, reinitialize a changed crop, or continue capturing.
   */
  template<class ReadProperties>
  capture_e check_plane_crop(const std::optional<plane_crop_t> &crop, bool has_fb, const ReadProperties &read_properties) {
    using enum capture_e;
    if (!crop || !has_fb) {
      return ok;
    }
    const auto props = read_properties();
    if (!props) {
      return timeout;
    }
    return crop->matches({props->props, props->count_props}, {props->prop_values, props->count_props}) ? ok : reinit;
  }

  /**
   * @brief Decides when a captured plane that has lost its framebuffer should be picked again.
   *
   * A compositor may move its picture to another plane while a stream is running, or restart.
   * The plane being captured then has no framebuffer, and capturing it again only repeats the
   * last frame. Once it has stayed empty for the given delay, capture should be reinitialized so
   * a plane is chosen again.
   */
  class empty_plane_timer_t {
  public:
    /**
     * @brief Construct a timer.
     *
     * @param delay How long the plane may have no framebuffer before a reinit is due.
     */
    explicit empty_plane_timer_t(std::chrono::steady_clock::duration delay):
        delay_ {delay} {
    }

    /**
     * @brief Record whether the plane has a framebuffer now.
     *
     * @param has_fb True when the plane currently scans out a framebuffer.
     * @param now The current time.
     * @return True once the plane has had no framebuffer for at least the delay.
     */
    bool update(bool has_fb, std::chrono::steady_clock::time_point now) {
      if (has_fb) {
        empty_since_.reset();
        return false;
      }
      if (!empty_since_) {
        empty_since_ = now;
      }
      return now - *empty_since_ >= delay_;
    }

    /**
     * @brief How long the plane has had no framebuffer.
     *
     * @param now The current time.
     * @return The time since the plane lost its framebuffer, or zero when it has one.
     */
    std::chrono::steady_clock::duration empty_for(std::chrono::steady_clock::time_point now) const {
      return empty_since_ ? now - *empty_since_ : std::chrono::steady_clock::duration::zero();
    }

  private:
    std::chrono::steady_clock::duration delay_;  ///< How long an empty plane is tolerated.
    std::optional<std::chrono::steady_clock::time_point> empty_since_;  ///< When the plane lost its framebuffer.
  };
}  // namespace platf::kms
