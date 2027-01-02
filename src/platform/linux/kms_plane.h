/**
 * @file src/platform/linux/kms_plane.h
 * @brief Declarations for tracking the DRM plane captured by KMS capture.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#if defined(SUNSHINE_BUILD_DRM) || defined(DOXYGEN)
  // platform includes
  #include <xf86drmMode.h>

  // local includes
  #include "src/platform/common.h"
#endif

namespace platf::kms {
#if defined(SUNSHINE_BUILD_DRM) || defined(DOXYGEN)
  /**
   * @brief DRM property pointer released with `drmModeFreeProperty`.
   */
  using prop_t = util::safe_ptr<drmModePropertyRes, &drmModeFreeProperty>;

  /**
   * @brief DRM property descriptors paired with their current values.
   */
  using properties_t = std::vector<std::pair<prop_t, std::uint64_t>>;

  /**
   * @brief Pair each readable DRM descriptor with its own value, skipping failed lookups.
   * @param fd DRM file descriptor.
   * @param object Properties reported by the kernel, or null if the object was lost.
   * @param get_property Lookup function returning a descriptor owned by the caller.
   * @return Readable properties in their original order.
   */
  properties_t read_properties(int fd, const drmModeObjectProperties *object, decltype(drmModeGetProperty) &get_property = drmModeGetProperty);

  /**
   * @brief Find a readable property by name.
   * @param props Properties returned by DRM.
   * @param name Name to look up.
   * @return The current value, or no value for a missing or unreadable property.
   */
  std::optional<std::uint64_t> prop_value_by_name(const properties_t &props, std::string_view name);

  /**
   * @brief Select active primary planes for display enumeration.
   * @param plane Plane reported by DRM.
   * @param props Properties of this plane.
   * @return True for a primary plane attached to a CRTC with a framebuffer.
   */
  bool is_display_plane(const drmModePlane &plane, const properties_t &props);

  /**
   * @brief Identify a cursor plane compatible with the selected CRTC, even if hidden.
   * @param plane Plane reported by DRM.
   * @param props Properties of this plane.
   * @param crtc_index Index of the selected CRTC in the DRM resource list.
   * @return True if this cursor can be used on the selected CRTC.
   */
  bool is_cursor_plane(const drmModePlane &plane, const properties_t &props, int crtc_index);

  /**
   * @brief Read the active framebuffer only if the plane still belongs to the selected display.
   *
   * @param plane Current state of the selected plane, or null if the lookup failed.
   * @param crtc_id CRTC selected during enumeration.
   * @return Framebuffer ID, or zero when the plane has no frame for this display.
   */
  std::uint32_t framebuffer_id(const drmModePlane *plane, std::uint32_t crtc_id);
#endif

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

#if defined(SUNSHINE_BUILD_DRM) || defined(DOXYGEN)
    /**
     * @brief Decide whether to import a frame, skip it or select a new plane.
     *
     * @param plane Current plane, or null when the DRM lookup failed.
     * @param crtc_id CRTC selected at capture initialization.
     * @param now Time of the lookup.
     * @return The capture status for this frame.
     */
    capture_e check_framebuffer(const drmModePlane *plane, std::uint32_t crtc_id, std::chrono::steady_clock::time_point now);
#endif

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
