/**
 * @file src/platform/linux/kms_display.h
 * @brief Display enumeration data for one KMS capture backend.
 */
#pragma once

// standard includes
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "display_geometry.h"

namespace platf::kms {
  /**
   * @brief Connector identity and geometry for one KMS monitor.
   */
  struct monitor_t {
    std::uint32_t type;  ///< DRM connector type.
    std::uint32_t index;  ///< Index within the connector type.
    std::uint32_t monitor_index;  ///< Index in the capture backend's display list.
    touch_port_t viewport;  ///< Monitor geometry for capture and absolute input.
  };

  /**
   * @brief DRM card and its monitor descriptors indexed by CRTC ID.
   */
  struct card_descriptor_t {
    std::string path;  ///< DRM card device path.
    std::map<std::uint32_t, monitor_t> crtc_to_monitor;  ///< Monitors associated with the card.
  };

  /**
   * @brief A display discovered on a particular card and plane.
   */
  struct output_t {
    std::string name;  ///< DRM connector name.
    std::size_t card_index;  ///< Index into this enumeration's card descriptors.
    std::uint32_t plane_id;  ///< ID of the DRM plane that was scanning out this output.
    std::uint32_t crtc_id;  ///< CRTC the plane was attached to during enumeration.
  };

  /**
   * @brief Display names, card descriptors, and desktop geometry enumerated together for one memory type.
   */
  struct display_enumeration_t {
    std::vector<output_t> outputs;  ///< Displays in capture order.
    std::vector<card_descriptor_t> cards;  ///< DRM cards in capture order.
    desktop_geometry_t desktop;  ///< Desktop that absolute input is mapped across.

    /**
     * @brief Put the compositor's primary connector first for both probing and stream startup.
     * @param name Primary output name, which may be on a GPU unavailable to this backend.
     */
    void prefer_output(std::string_view name) {
      const auto preferred = std::ranges::find(outputs, name, &output_t::name);
      if (preferred == outputs.end() || preferred == outputs.begin()) {
        return;
      }

      std::rotate(outputs.begin(), preferred, preferred + 1);
      for (std::size_t i = 0; i < outputs.size(); ++i) {
        const auto &output = outputs[i];
        cards.at(output.card_index).crtc_to_monitor.at(output.crtc_id).monitor_index = static_cast<std::uint32_t>(i);
      }
    }

    /**
     * @brief Build the absolute input desktop from the compositor layout when it shares an output with KMS, or from the enumerated outputs otherwise.
     *
     * The compositor maps absolute input across all of its outputs, including outputs on cards skipped for this memory type.
     * An enumerated output only has logical dimensions once it was correlated with the compositor, so an unrelated Wayland session keeps the KMS bounds.
     *
     * @param compositor_viewports Output geometry reported by the compositor.
     */
    void build_desktop(std::span<const touch_port_t> compositor_viewports) {
      bool has_correlated_output = false;
      for (const auto &card : cards) {
        for (const auto &[_, monitor] : card.crtc_to_monitor) {
          const auto &viewport = monitor.viewport;
          desktop.add(viewport);
          if (viewport.width > 0 && viewport.height > 0 && viewport.logical_width > 0 && viewport.logical_height > 0) {
            has_correlated_output = true;
          }
        }
      }
      if (!has_correlated_output) {
        return;
      }

      desktop_geometry_t compositor_desktop;
      for (const auto &viewport : compositor_viewports) {
        compositor_desktop.add(viewport);
      }
      if (compositor_desktop.bounds().width > 0 && compositor_desktop.bounds().height > 0) {
        desktop = compositor_desktop;
      }
    }

    /**
     * @brief Map a connector name or a legacy numeric display name to a capture index.
     *
     * @param name Display name from the stream or host configuration.
     * @return Display index, zero for the default name, or no value for an unknown connector.
     */
    std::optional<std::size_t> display_index(std::string_view name) const {
      if (name.empty()) {
        return 0;
      }

      std::size_t index;
      const auto [end, parse_error] = std::from_chars(name.data(), name.data() + name.size(), index);
      if (end == name.data() + name.size() && parse_error == std::errc {}) {
        return index;
      }

      auto position = std::ranges::find(outputs, name, &output_t::name);
      if (position == outputs.end()) {
        return std::nullopt;
      }
      return static_cast<std::size_t>(position - outputs.begin());
    }
  };
}  // namespace platf::kms
