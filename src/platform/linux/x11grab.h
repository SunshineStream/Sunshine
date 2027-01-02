/**
 * @file src/platform/linux/x11grab.h
 * @brief Declarations for x11 capture.
 */
#pragma once

// standard includes
#include <optional>
#include <string>
#include <vector>

// local includes
#include "src/platform/common.h"
#include "src/utility.h"

// X11 Display
extern "C" struct _XDisplay;

namespace egl {
  class cursor_t;
}

namespace platf::x11 {
  /**
   * @brief Preserve RandR output order for capture but offer only active outputs in the Web UI.
   */
  struct output_names_t {
    std::vector<std::string> all;  ///< All connectors, including inactive ones, for numeric selections.
    std::vector<std::string> selectors;  ///< RandR names with inactive slots left blank for client selection.
    std::vector<std::string> active;  ///< Outputs with a CRTC assigned.

    /**
     * @brief Record a connector from the current RandR probe.
     * @param name RandR output name.
     * @param enabled Whether a CRTC drives this output.
     */
    void add(const char *name, bool enabled) {
      all.emplace_back(name);
      selectors.emplace_back(enabled ? name : "");
      if (enabled) {
        active.emplace_back(name);
      }
    }

    /**
     * @brief Return the original capture list and optionally update the Web UI cache.
     * @param update_cache False for a fallback probe when a preferred backend already provided names.
     * @return All RandR output names in their original order.
     */
    std::vector<std::string> take_names(bool update_cache) &&;
  };

  /**
   * @brief Enumerate X11 capture and Web UI display names in one RandR probe.
   * @return Both lists, empty if the probe fails.
   */
  output_names_t query_outputs();

  struct cursor_ctx_raw_t;
  /**
   * @brief Release cursor context resources.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void freeCursorCtx(cursor_ctx_raw_t *ctx);
  /**
   * @brief Release display resources.
   *
   * @param xdisplay X11 display connection.
   */
  void freeDisplay(_XDisplay *xdisplay);

  /**
   * @brief XFixes cursor image pointer released with `XFree`.
   */
  using cursor_ctx_t = util::safe_ptr<cursor_ctx_raw_t, &freeCursorCtx>;
  /**
   * @brief X11 display pointer released with `XCloseDisplay`.
   */
  using xdisplay_t = util::safe_ptr<_XDisplay, &freeDisplay>;

  /**
   * @brief X11 cursor image and positioning state used during capture.
   */
  class cursor_t {
  public:
    /**
     * @brief Allocate the underlying object and wrap it in the owning handle.
     *
     * @return Created backend object, or null when creation fails.
     */
    static std::optional<cursor_t> make();

    /**
     * @brief Run the capture loop for this backend.
     *
     * @param img Image or frame object to read from or populate.
     */
    void capture(egl::cursor_t &img);

    /**
     * Capture and blend the cursor into the image
     *
     * img <-- destination image
     * offsetX, offsetY <--- Top left corner of the virtual screen
     * @param img Image or frame object to read from or populate.
     * @param offsetX Offset x.
     * @param offsetY Offset y.
     */
    void blend(img_t &img, int offsetX, int offsetY);

    cursor_ctx_t ctx;  ///< X11 cursor context used to track and blend cursor images.
  };

  /**
   * @brief Open and initialize the display connection used for capture.
   *
   * @return Constructed display object.
   */
  xdisplay_t make_display();

#ifdef SUNSHINE_TESTS
  /**
   * @brief Make RandR queries return NULL, as they do when an X request fails.
   *
   * @param screen_resources_failures Number of upcoming screen resources queries that fail; negative fails all of them.
   * @param fail_crtc_info Whether CRTC info queries fail.
   * @return 0 on success, or nonzero when the X11 libraries could not be loaded.
   */
  int fail_randr_for_testing(int screen_resources_failures, bool fail_crtc_info);
#endif
}  // namespace platf::x11
