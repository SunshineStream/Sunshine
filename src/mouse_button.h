/**
 * @file src/mouse_button.h
 * @brief Dispatch platform button events and text-focus transitions in the same order.
 */
#pragma once

#include "text_context.h"

#include <utility>

extern "C" {
#include <moonlight-common-c/src/Limelight.h>
}

namespace input {
  /**
   * @brief Delay an absolute left release so an intervening right click can cancel the gesture.
   * @param button Moonlight button number.
   * @param release Whether the client released the button.
   * @param delay_left Whether absolute pointer input enables the left release delay.
   * @param right_click Whether to synthesize the entire right click during a delayed release.
   * @param emit Deliver a button transition to the platform.
   * @param defer Schedule the actual left release on the input dispatcher.
   * @param track Report a transition to the connection that supplied the input.
   */
  inline void dispatch_mouse_button(int button, bool release, bool delay_left, bool right_click, auto emit, auto defer, auto track) {
    using enum text_context::action_e;
    if (button == BUTTON_LEFT && release) {
      auto release_left = [emit, track]() mutable {
        emit(BUTTON_LEFT, true);
        track(up);
      };
      if (delay_left) {
        defer(std::move(release_left));
      } else {
        release_left();
      }
      return;
    }
    if (button == BUTTON_LEFT) {
      track(down);
    } else if (button == BUTTON_RIGHT && !release) {
      track(cancel);
    }
    emit(button, release);
    if (right_click) {
      emit(BUTTON_RIGHT, true);
    }
  }
}  // namespace input
