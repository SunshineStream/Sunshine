/**
 * @file src/platform/linux/kwingrab_output_selection.h
 * @brief Strict and legacy output selection for KWin screencast capture.
 */

#pragma once

// standard includes
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kwin {
  /**
   * @brief Outcome of resolving the KWin output used for a screencast.
   */
  enum class output_selection_status_e {
    selected,  ///< An output was selected.
    required_output_missing,  ///< The required display_output has no exact match.
    no_outputs,  ///< KWin exposed no outputs.
  };

  /**
   * @brief Resolved output index and selection metadata.
   */
  struct output_selection_t {
    output_selection_status_e status = output_selection_status_e::no_outputs;  ///< Selection outcome.
    std::size_t index = 0;  ///< Index into the caller's output list; valid only when selected.
    bool used_fallback = false;  ///< True when the historical first-output fallback was used.
  };

  /**
   * @brief Select the KWin output that a screencast should capture.
   *
   * A required display_output is matched exactly and never falls back to another
   * output, even when the historical display_name names a different output.
   * Without display_output, the historical display_name match and first-output
   * fallback are preserved.
   *
   * @param output_names Output names in caller order, which determines the legacy fallback.
   * @param required_output Exact output required by the active application, when configured.
   * @param legacy_output_name Historical display_name used only without a required output.
   * @return Selection outcome; index is valid only when status is selected.
   */
  inline output_selection_t select_output(
    const std::vector<std::string_view> &output_names,
    const std::optional<std::string> &required_output,
    const std::string_view legacy_output_name
  ) {
    if (output_names.empty()) {
      return {output_selection_status_e::no_outputs, 0, false};
    }

    if (required_output.has_value()) {
      if (required_output->empty()) {
        return {output_selection_status_e::required_output_missing, 0, false};
      }
      for (std::size_t index = 0; index < output_names.size(); ++index) {
        if (output_names[index] == *required_output) {
          return {output_selection_status_e::selected, index, false};
        }
      }
      return {output_selection_status_e::required_output_missing, 0, false};
    }

    if (!legacy_output_name.empty()) {
      for (std::size_t index = 0; index < output_names.size(); ++index) {
        if (output_names[index] == legacy_output_name) {
          return {output_selection_status_e::selected, index, false};
        }
      }
    }

    // Preserve the historical fallback to the first output in the caller's order.
    return {output_selection_status_e::selected, 0, true};
  }
}  // namespace kwin
