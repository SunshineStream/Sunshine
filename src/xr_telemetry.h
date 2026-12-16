/**
 * @file src/xr_telemetry.h
 * @brief Host-side receiver for XR client telemetry.
 */
#pragma once

// standard includes
#include <cstdint>
#include <memory>
#include <string_view>

// lib includes
#include <nlohmann/json.hpp>

/**
 * @brief Receive the XR client UDP telemetry channel on the host.
 *
 * Compatible XR clients (currently the Moonlight Android XR client) send an AXR1
 * datagram stream to the host:
 * raw IMU samples, the XR runtime's 6DoF head pose, hand joints, display
 * metrics, clock pings, client stats, and chunked depth frames. This module is
 * the host half of that channel. It parses the datagrams, answers clock pings
 * with the host's monotonic receive/send timestamps, and keeps a thread-safe
 * snapshot of the latest telemetry and input for host consumers.
 */
namespace xr_telemetry {
  /**
   * @brief UDP AXR1 telemetry receiver.
   *
   * One receiver owns one UDP socket and one IO thread. start() binds the
   * socket and begins receiving; stop() ends the thread and closes the socket.
   * Copying is disabled; ownership is held by a unique_ptr.
   */
  class receiver {
  public:
    /**
     * @brief Construct an idle receiver.
     */
    receiver();

    /**
     * @brief Stop the receiver and release its socket.
     */
    ~receiver();

    receiver(const receiver &) = delete;
    receiver &operator=(const receiver &) = delete;

    /**
     * @brief Bind the UDP socket and start the receive thread.
     *
     * @param bind_address IPv4 address to bind, or empty for all IPv4 interfaces.
     * @param port UDP port; 0 lets the operating system choose an ephemeral port.
     * @return True when the socket bound and the receive thread started.
     */
    bool start(std::string_view bind_address, std::uint16_t port);

    /**
     * @brief Stop the receive thread and close the socket.
     */
    void stop();

    /**
     * @brief Report whether the receiver is currently listening.
     *
     * @return True while the receive thread is running.
     */
    [[nodiscard]] bool is_running() const;

    /**
     * @brief Report the bound UDP port.
     *
     * @return The port selected by the operating system, or 0 when never bound.
     */
    [[nodiscard]] std::uint16_t port() const;

    /**
     * @brief Build a JSON snapshot of the receiver and its telemetry state.
     *
     * @return JSON object containing listening/port state, packet counters,
     * malformed counts, the latest head pose, IMU, display, hands, depth
     * counters, and the client's own stats packet.
     */
    [[nodiscard]] nlohmann::json status_json() const;

    /**
     * @brief Build a JSON snapshot of the decoded input events.
     *
     * @return JSON object with input counters and the latest key, motion and
     * controller pose events.
     */
    [[nodiscard]] nlohmann::json input_json() const;

  private:
    struct impl;  ///< Hidden receiver implementation.
    std::unique_ptr<impl> impl_;  ///< Socket, IO thread, and telemetry state.
  };

  /**
   * @brief Start the process-wide receiver used by Sunshine.
   *
   * A second call while the receiver is running is a no-op.
   *
   * @param bind_address IPv4 address to bind, or empty for all IPv4 interfaces.
   * @param port UDP port to listen on; must be non-zero.
   * @return True when the receiver is listening.
   */
  bool start(std::string_view bind_address, std::uint16_t port);

  /**
   * @brief Stop the process-wide receiver.
   */
  void stop();

  /**
   * @brief Get the process-wide receiver's JSON snapshot.
   *
   * @return A status object even when no receiver was ever started.
   */
  nlohmann::json status_json();

  /**
   * @brief Get the process-wide receiver's decoded input snapshot.
   *
   * @return A JSON object even when no receiver was ever started.
   */
  nlohmann::json input_status_json();
}  // namespace xr_telemetry
