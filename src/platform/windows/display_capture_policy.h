/**
 * @file src/platform/windows/display_capture_policy.h
 * @brief Output eligibility for Windows capture backends.
 */
#pragma once

#include <string_view>

namespace platf::dxgi {
  /**
   * @brief Check whether an attached output is eligible for the configured capture backend.
   * @param attached Whether the output is attached to the desktop.
   * @param capture The configured capture backend.
   * @param probe Callable that tests Desktop Duplication support.
   * @return Whether to consider the output for capture.
   */
  template<class Probe>
  constexpr bool is_capture_output_eligible(bool attached, std::string_view capture, Probe probe) {
    return attached && (capture == "wgc" || probe());
  }
}  // namespace platf::dxgi
