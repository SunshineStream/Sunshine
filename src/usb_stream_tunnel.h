/**
 * @file src/usb_stream_tunnel.h
 * @brief Declarations for the VoidLink USB wired streaming tunnel over usbmuxd.
 * @details Ported from AlkaidLab/foundation-sunshine and adapted for Linux usbmuxd Unix domain sockets.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace usb_stream_tunnel {
  namespace detail {
    struct stream_ports_state_t;
  }  // namespace detail

  /**
   * @brief Ordered GameStream service ports advertised to VoidLink over USB.
   * @details Entries map zero-based service indices: 0 HTTP, 1 HTTPS, 2 RTSP,
   *          3 legacy video UDP, 4 ENet control UDP, 5 audio UDP, 6 microphone UDP.
   */
  using ports_t = std::array<std::uint16_t, 7>;

  inline constexpr std::string_view video_launch_header = "X-SS-USB-Direct-Video";  ///< HTTPS header carrying the single-use direct-video token.
  inline constexpr std::string_view default_mux_socket_path = "/var/run/usbmuxd";  ///< Default Linux usbmuxd Unix domain socket path.
  inline constexpr std::uint16_t app_port = 41849;  ///< Loopback TCP port listened on by VoidLink on iOS/iPadOS.
  inline constexpr int mic_port_offset = 12;  ///< Port offset reserved for VoidLink's microphone port slot in the offer.

  /**
   * @brief Bounded queue bridging Sunshine's video broadcast thread and a direct USB video socket.
   */
  class video_channel {
  public:
    /**
     * @brief Enqueue a batch of length-prefixed video datagrams for USB delivery.
     * @details Drops already-queued batches and returns `false` when adding `batch`
     *          would exceed the bounded USB video queue budget.
     * @param batch Serialized video datagrams to write to the USB socket.
     * @return `true` when the batch was queued; `false` when closed, empty, or over budget.
     */
    bool enqueue(std::vector<char> batch);

    /**
     * @brief Wait up to 100 ms for the next queued video batch.
     * @param batch Receives the dequeued batch on success.
     * @return `true` when a batch was dequeued; `false` on timeout or when closed.
     */
    bool next_batch(std::vector<char> &batch);

    /**
     * @brief Account for bytes written to the USB socket for a previously dequeued batch.
     * @param bytes Number of bytes completed from the in-flight batch.
     */
    void complete_batch(std::size_t bytes);

    /**
     * @brief Report whether the USB video channel is still open.
     * @return `true` while the channel has not been closed.
     */
    bool active() const;

    /**
     * @brief Block until the client signals readiness (`'V'`) or the timeout expires.
     * @param timeout Maximum wait duration before aborting stream startup.
     * @return `true` if the client reader started while the channel remained active.
     */
    bool wait_for_reader(std::chrono::milliseconds timeout);

    /**
     * @brief Mark the client video reader as ready and wake any waiter.
     */
    void reader_started();

    /**
     * @brief Close the channel, discard queued batches, and wake all waiters.
     */
    void close();

    std::atomic_bool claimed {false};  ///< Set once an authenticated HTTPS launch/resume claims this channel.
    std::atomic_bool streaming {false};  ///< Set once an RTSP ANNOUNCE starts the one stream allowed to write to this channel.

  private:
    mutable std::mutex mutex_;  ///< Serializes access to queue state and lifecycle flags.
    std::condition_variable ready_;  ///< Signals batch arrival, reader startup, or closure.
    std::deque<std::vector<char>> queue_;  ///< Pending framed video batches awaiting USB write.
    std::size_t queued_bytes_ = 0;  ///< Total bytes currently buffered in `queue_`.
    std::size_t in_flight_bytes_ = 0;  ///< Bytes currently being written to the USB socket.
    bool closed_ = false;  ///< Whether `close()` has been called.
    bool reader_started_ = false;  ///< Whether the client has sent its `'V'` ready byte.
  };

  /**
   * @brief Move-only RAII lease indicating that Sunshine currently owns the stream control and audio UDP sockets.
   * @details While at least one lease is active, the USB tunnel accepts `OPEN` requests for services 4 (ENet control)
   *          and 5 (audio). Releasing the final lease synchronously stops active control and audio relays and waits
   *          until their local UDP sockets are closed before returning.
   */
  class stream_ports_lease {
  public:
    /**
     * @brief Construct an empty, inactive lease.
     */
    stream_ports_lease() noexcept = default;

    /**
     * @brief Release ownership if this lease is active.
     */
    ~stream_ports_lease();

    /**
     * @brief Transfer lease ownership from `other`, leaving `other` inactive.
     * @param other Source lease to move from.
     */
    stream_ports_lease(stream_ports_lease &&other) noexcept;

    /**
     * @brief Release any currently held lease and transfer ownership from `other`.
     * @param other Source lease to move from.
     * @return Reference to `*this`.
     */
    stream_ports_lease &operator=(stream_ports_lease &&other) noexcept;

    /**
     * @brief Copy construction is disabled.
     */
    stream_ports_lease(const stream_ports_lease &) = delete;

    /**
     * @brief Copy assignment is disabled.
     */
    stream_ports_lease &operator=(const stream_ports_lease &) = delete;

    /**
     * @brief Release this lease early; idempotent when already inactive.
     * @details When releasing the last active lease, stops all active control and audio relays
     *          and waits until their local sockets are closed.
     */
    void reset() noexcept;

    /**
     * @brief Report whether this handle currently owns an active stream-ports lease.
     * @return `true` if active; `false` otherwise.
     */
    explicit operator bool() const noexcept;

  private:
    /**
     * @brief Acquire a reference-counted lease marking Sunshine's control (4) and audio (5) UDP ports as active.
     * @return RAII lease that keeps services 4 and 5 relayable until reset or destroyed.
     */
    friend stream_ports_lease acquire_stream_ports();

    /**
     * @brief Construct an active lease bound to the shared ownership state.
     * @param state Shared stream-ports ownership state.
     */
    explicit stream_ports_lease(std::shared_ptr<detail::stream_ports_state_t> state) noexcept;

    std::shared_ptr<detail::stream_ports_state_t> state_;  ///< Non-null while this lease owns a reference count.
  };

  /**
   * @brief Acquire a reference-counted lease marking Sunshine's control (4) and audio (5) UDP ports as active.
   * @return RAII lease that keeps services 4 and 5 relayable until reset or destroyed.
   */
  [[nodiscard]] stream_ports_lease acquire_stream_ports();

  /**
   * @brief Consume a single-use direct-video token published by an active USB video connection.
   * @param token 36-character UUID token received in `X-SS-USB-Direct-Video`.
   * @return Claimed video channel on success, or an empty pointer if unknown, reused, or closed.
   */
  std::shared_ptr<video_channel> claim_video(std::string_view token);

#ifdef SUNSHINE_TESTS
  namespace test_support {
    /**
     * @brief Publish `channel` under `token` as an `OPEN <id> 7` worker does, with a chosen expiry.
     * @param token Launch token.
     * @param channel Channel the token claims.
     * @param expires Time after which the token cannot be claimed.
     */
    void offer_video(std::string token, std::shared_ptr<video_channel> channel, std::chrono::steady_clock::time_point expires);

    /**
     * @brief Report whether at least one `stream_ports_lease` is currently active.
     * @return `true` when services 4 and 5 are currently open for USB relaying.
     */
    bool stream_ports_active();
  }  // namespace test_support
#endif

  /**
   * @brief Append one 2-byte big-endian length-prefixed video datagram to a batch buffer.
   * @param batch Destination byte vector receiving the framed datagram.
   * @param prefix Optional encryption header prepended before `payload`.
   * @param payload Video shard payload bytes.
   * @return `true` when appended; `false` if `payload` is empty or the combined size exceeds UDP max.
   */
  bool append_video_datagram(std::vector<char> &batch, std::string_view prefix, std::string_view payload);

  /**
   * @brief Discover iOS/iPadOS USB devices via usbmuxd and serve VoidLink tunnel sessions until stopped.
   * @param stop Stop token signaling tunnel shutdown.
   * @param host_id Sunshine host UUID advertised in the USB offer.
   * @param host_name Sunshine host display name advertised in the USB offer.
   * @param local_address Local IP address where Sunshine's GameStream services listen.
   * @param ports Ordered GameStream service ports advertised in the offer and relayed locally.
   * @param make_session Generator returning fresh 36-character UUID strings for sessions and video tokens.
   * @param mux_socket_path Unix domain socket path for `usbmuxd` (injectable for tests).
   */
  void run(
    std::stop_token stop,
    std::string host_id,
    std::string host_name,
    std::string local_address,
    ports_t ports,
    std::function<std::string()> make_session,
    std::string mux_socket_path = std::string {default_mux_socket_path}
  );
}  // namespace usb_stream_tunnel
