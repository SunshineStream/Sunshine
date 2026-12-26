/**
 * @file src/platform/macos/virtual_display.h
 * @brief Declarations for the macOS helpers Sunshine's virtual display needs.
 *
 * libvirtualdisplay creates and removes the display; these cover what it can't do for the process.
 */
#pragma once

// standard includes
#include <functional>
#include <optional>

// platform includes
#include <CoreGraphics/CoreGraphics.h>

namespace platf::virtual_display {
  /**
   * @brief Run the main thread's event loop as an app until `should_stop` returns true.
   *
   * CoreGraphics only updates a process's view of the displays (their modes, for one) from window server events
   * delivered to the main run loop of an app. Without this, a display added after the process first used
   * CoreGraphics lists no modes, so the virtual display's mode can't be selected. The tray runs such a loop
   * already; call this on the main thread when it doesn't run.
   *
   * @param should_stop Checked about twice a second.
   */
  void run_main_event_loop(const std::function<bool()> &should_stop);

  /**
   * @brief Where a display falls in the order Wine numbers monitors: the main display first, then the
   *        other online displays in CoreGraphics' order.
   * @param display_id Display to look for.
   * @return Its zero-based index, or an empty optional if it isn't online.
   */
  std::optional<int> display_index(CGDirectDisplayID display_id);
}  // namespace platf::virtual_display
