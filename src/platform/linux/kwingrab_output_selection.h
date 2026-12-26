/**
 * @file src/platform/linux/kwingrab_output_selection.h
 * @brief Selection of the KWin output to capture.
 */
#pragma once

// standard includes
#include <algorithm>
#include <string_view>

namespace kwin {
  /**
   * @brief Find the output to capture.
   *
   * @param outputs Map from output objects to pointers to their parameters.
   * @param name Name of the wanted output, or empty for any output.
   * @param exact Whether another output is no replacement for the wanted one.
   * @return Iterator to the wanted output or to its replacement, or the end if there is none.
   */
  template<class Outputs>
  auto find_output(const Outputs &outputs, std::string_view name, bool exact) {
    const auto wanted = std::ranges::find_if(outputs, [name](const auto &output) {
      return !name.empty() && output.second->name == name;
    });
    return wanted == outputs.end() && (name.empty() || !exact) ? outputs.begin() : wanted;
  }
}  // namespace kwin
