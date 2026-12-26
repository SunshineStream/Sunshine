/**
 * @file src/platform/linux/portal_input.h
 * @brief Keyboard and pointer routing for headless Linux portal sessions.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <string>

// lib includes
#include <gio/gio.h>
#include <lizardbyte/common/env.h>

namespace portal::input {
  /**
   * @brief Check the input preference even in builds without portal capture.
   * @return True when Linux input must stay off the physical seat.
   */
  inline bool enabled() {
#ifdef __linux__
    return lizardbyte::common::get_env("SUNSHINE_PORTAL_INPUT") == "1";
#else
    return false;
#endif
  }

  constexpr std::uint32_t keyboard = 1;  ///< RemoteDesktop keyboard grant.
  constexpr std::uint32_t pointer = 2;  ///< RemoteDesktop pointer grant.

  /**
   * @brief Route input to the selected capture stream until its owner disconnects.
   * @param proxy RemoteDesktop proxy owned by the capture session.
   * @param handle Object path returned by CreateSession.
   * @param devices Device mask granted by Start.
   * @param node PipeWire node selected for capture.
   */
  void attach(GDBusProxy *proxy, const std::string &handle, std::uint32_t devices, std::uint32_t node);

  /**
   * @brief Stop routing events before closing the corresponding portal session.
   * @param proxy Proxy of the session being closed.
   */
  void detach(const GDBusProxy *proxy);

  /**
   * @brief Move the pointer relative to its current position.
   * @param dx Horizontal displacement.
   * @param dy Vertical displacement.
   */
  void move(int dx, int dy);

  /**
   * @brief Move to logical coordinates relative to the captured stream.
   * @param x Horizontal position.
   * @param y Vertical position.
   */
  void absolute(double x, double y);

  /**
   * @brief Forward a Moonlight mouse button transition.
   * @param button Mouse button number.
   * @param release True for button up.
   */
  void button(int button, bool release);

  /**
   * @brief Accumulate high resolution wheel deltas for one axis.
   * @param horizontal True for horizontal scrolling.
   * @param distance Signed distance in 120ths of a wheel step.
   */
  void scroll(bool horizontal, int distance);

  /**
   * @brief Send a physical key in the remote session's keyboard layout.
   * @param code Moonlight virtual key.
   * @param release True for key up.
   * @param extended True for an extended scan code.
   */
  void key(std::uint16_t code, bool release, bool extended);

  /**
   * @brief Send composed text as Unicode keysyms.
   * @param utf8 UTF-8 bytes.
   * @param size Byte count.
   */
  void text(const char *utf8, int size);

#ifdef SUNSHINE_TESTS
  /**
   * @brief Start a portal session without a PipeWire consumer on the private test bus.
   * @return Owner of the session, or an empty pointer on failure.
   */
  std::shared_ptr<void> connect_for_testing();
#endif
}  // namespace portal::input
