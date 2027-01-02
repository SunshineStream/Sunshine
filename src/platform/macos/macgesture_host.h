/**
 * @file src/platform/macos/macgesture_host.h
 * @brief Sunshine policy for native macOS gestures: who may use them and where they are delivered.
 */
#pragma once

// local includes
#include "macgesture_receive.h"
#include "src/config.h"

namespace mac_gesture {
#ifdef SUNSHINE_TESTS
  namespace testing {
    /**
     * @brief Host facilities replaced in test builds.
     *
     * The defaults deny posting and discard events, so a test can neither read the privacy database nor
     * send input to the machine running it.
     */
    struct host_t {
      bool (*can_post)() = []() {
        return false;
      };  ///< Stand-in for the event posting permission.
      const dock_hid::bridge &(*hid)() = dock_hid::api;  ///< Accessor for the private HID functions.
      receiver::sink_t sink = [](CGEventRef) {
        // Discard the event.
      };  ///< Consumer of replayed events.
    };

    inline host_t host;  ///< Facilities used by every receiver in the test process.
  }  // namespace testing
#endif

  /**
   * @brief Check whether this host advertises and accepts gestures.
   *
   * @return True when the user enabled gestures and mouse input, and macOS allows and supports replay.
   */
  inline bool accepting() {
    const bool configured = config::input.mouse && config::input.mac_gestures;
#ifdef SUNSHINE_TESTS
    return enabled(configured, testing::host.can_post, testing::host.hid);
#else
    return enabled(configured);
#endif
  }

  /**
   * @brief Deliver a replayed event to the local session.
   *
   * @param event Event prepared by a receiver.
   */
  inline void deliver(CGEventRef event) {
#ifdef SUNSHINE_TESTS
    testing::host.sink(event);
#else
    post(event);
#endif
  }
}  // namespace mac_gesture
