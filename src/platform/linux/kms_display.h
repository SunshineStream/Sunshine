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
    bool transform_known {false};  ///< Whether the viewport's transform is the one the compositor reports for this monitor.
  };

  /**
   * @brief DRM card and its monitor descriptors indexed by CRTC ID.
   */
  struct card_descriptor_t {
    std::string path;  ///< DRM card device path.
    std::map<std::uint32_t, monitor_t> crtc_to_monitor;  ///< Monitors associated with the card.
  };

  /**
   * @brief Give the KMS monitor behind a compositor output that output's name and geometry.
   *
   * The compositor's connector name is matched by type and index, which can repeat across DRM
   * cards. The monitor whose mode is also the output's is preferred, and only when there is
   * exactly one such monitor does it take the output's transform: the transform turns the
   * stream, and a picture turned for another screen's rotation is worse than one left as
   * scanned out. Without one, the first monitor of that name takes the rest, as a guess.
   *
   * @param cards DRM cards whose monitors are searched.
   * @param type DRM connector type parsed from the compositor's output name.
   * @param index Index within the connector type parsed from the compositor's output name.
   * @param output Geometry the compositor reports for the output.
   * @return The monitor that took the geometry, or nullptr when no monitor has that name.
   */
  inline monitor_t *apply_compositor_output(std::span<card_descriptor_t> cards, std::uint32_t type, std::uint32_t index, const touch_port_t &output) {
    monitor_t *first = nullptr;
    monitor_t *same_mode = nullptr;
    int same_mode_count = 0;
    for (auto &card : cards) {
      for (auto &[_, monitor] : card.crtc_to_monitor) {
        if (monitor.index != index || monitor.type != type) {
          continue;
        }
        if (!first) {
          first = &monitor;
        }
        if (monitor.viewport.width != output.width || monitor.viewport.height != output.height) {
          continue;
        }
        if (!same_mode) {
          same_mode = &monitor;
        }
        ++same_mode_count;
      }
    }

    const bool unique = same_mode_count == 1;
    auto *monitor = unique ? same_mode : first;
    if (!monitor) {
      return nullptr;
    }

    monitor->viewport.output_name = output.output_name;
    monitor->viewport.offset_x = output.offset_x;
    monitor->viewport.offset_y = output.offset_y;
    monitor->viewport.logical_width = output.logical_width;
    monitor->viewport.logical_height = output.logical_height;
    if (unique) {
      monitor->viewport.transform = output.transform;
      monitor->transform_known = true;
    }
    return monitor;
  }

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
    std::vector<std::string> active_connectors;  ///< Names of lit connectors on all cards, including those excluded for this backend.
    desktop_geometry_t desktop;  ///< Desktop that absolute input is mapped across.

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
     * @brief Identify a connector independently of card order and client visibility.
     * @param output Display in this enumeration.
     * @return Connector name qualified by its DRM device path when available.
     */
    std::string capture_target(const output_t &output) const {
      if (output.card_index >= cards.size() || cards[output.card_index].path.empty()) {
        return output.name;
      }
      return cards[output.card_index].path + "/" + output.name;
    }

    /**
     * @brief Check a named switch against the enumeration shared by both KMS capture paths.
     *
     * @param name Native display name or card-qualified capture target.
     * @param expected_selector Connector selected by the worker, or empty for legacy fallback.
     * @return False for a missing card-qualified target, otherwise true if fallback is allowed or the connector is unambiguous.
     */
    bool accepts_selection(std::string_view name, std::string_view expected_selector) const {
      if (name.starts_with('/')) {
        const auto index = display_index(name);
        if (!index.has_value()) {
          return false;
        }
        name = outputs[*index].name;
      }
      return expected_selector.empty() ||
             (name == expected_selector && std::ranges::count(outputs, name, &output_t::name) == 1 &&
              std::ranges::count(active_connectors, name) < 2);
    }

    /**
     * @brief Keep native hotkey positions while hiding ambiguous connectors from clients.
     * @return Native names and client selectors in the same capture order.
     */
    capture_outputs_t capture_outputs() const {
      capture_outputs_t result;
      for (const auto &output : outputs) {
        result.names.push_back(output.name);
        result.targets.push_back(capture_target(output));
        result.selectors.push_back(accepts_selection(output.name, output.name) ? output.name : std::string {});
      }
      return result;
    }

    /**
     * @brief Map a capture target, connector name or legacy numeric display name to a capture index.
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

      const auto position = name.starts_with('/') ?
                              std::ranges::find(outputs, name, [this](const output_t &output) {
                                return capture_target(output);
                              }) :
                              std::ranges::find(outputs, name, &output_t::name);
      if (position == outputs.end()) {
        return std::nullopt;
      }
      return static_cast<std::size_t>(position - outputs.begin());
    }
  };
}  // namespace platf::kms
