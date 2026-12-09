/**
 * @file src/platform/windows/text_context.h
 * @brief Lifetime and input hooks for the user-desktop UI Automation worker.
 */
#pragma once

#include "src/text_context.h"

namespace text_context::windows {
  /**
   * @brief Subscribe an encrypted control connection and start observation on first use.
   *
   * @param id Connection that negotiated text context.
   */
  void start(session_id id);
  /**
   * @brief Forget all connection state and stop observing when the last subscriber disconnects.
   *
   * @param id Connection that negotiated text context.
   */
  void stop(session_id id);
  /**
   * @brief Record a pointer transition without calling a UI Automation provider on the input thread.
   *
   * @param id Connection that negotiated text context.
   * @param key Touch contact or mouse pointer identifier.
   * @param action Input transition.
   * @param x Horizontal position in physical desktop pixels.
   * @param y Vertical position in physical desktop pixels.
   * @param capture Physical desktop bounds of the captured display.
   */
  void pointer(session_id id, std::uint64_t key, action_e action, int x, int y, rect_t capture);
  /**
   * @brief Consume queued state transitions only for this connection.
   *
   * @param id Connection that negotiated text context.
   * @return Focus updates in publication order.
   */
  std::vector<packet_t> drain(session_id id);
}  // namespace text_context::windows
