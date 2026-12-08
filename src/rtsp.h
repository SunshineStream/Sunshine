/**
 * @file src/rtsp.h
 * @brief Declarations for RTSP streaming.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

// local includes
#include "crypto.h"
#include "thread_safe.h"

namespace rtsp_stream {
  /**
   * @brief Describe the codecs advertised by a host, independently of client identity.
   *
   * @param codec_modes Validated ServerCodecModeSupport capability bits.
   * @return GameStream DESCRIBE codec attributes; these do not change RTP packetization.
   */
  std::string describe_video_codecs(uint32_t codec_modes);

  constexpr auto RTSP_SETUP_PORT = 21;  ///< GameStream base-port offset used for the RTSP setup listener.

#pragma pack(push, 1)

  /**
   * @brief Encrypted RTSP message header used by GameStream.
   */
  struct encrypted_rtsp_header_t {
    // We set the MSB in encrypted RTSP messages to allow format-agnostic
    // parsing code to be able to tell encrypted from plaintext messages.
    static constexpr std::uint32_t ENCRYPTED_MESSAGE_TYPE_BIT = 0x80000000;  ///< Protocol or platform constant for encrypted message type bit.

    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    /**
     * @brief Decode the RTSP interleaved-frame payload length.
     *
     * @return Payload byte count with the encrypted-message flag masked out.
     */
    std::uint32_t payload_length() const {
      return util::endian::big<std::uint32_t>(typeAndLength) & ~ENCRYPTED_MESSAGE_TYPE_BIT;
    }

    /**
     * @brief Inspect the encrypted-message flag without modifying the wire header.
     *
     * @return True when the encrypted-message flag is set.
     */
    bool is_encrypted() const {
      return !!(util::endian::big<std::uint32_t>(typeAndLength) & ENCRYPTED_MESSAGE_TYPE_BIT);
    }

    // This field is the length of the payload + ENCRYPTED_MESSAGE_TYPE_BIT in big-endian
    std::uint32_t typeAndLength;  ///< Type and length.

    // This field is the number used to initialize the bottom 4 bytes of the AES IV in big-endian
    std::uint32_t sequenceNumber;  ///< Sequence number.

    // This field is the AES GCM authentication tag
    std::array<std::uint8_t, 16> tag;  ///< Authentication tag appended to the encrypted payload.
  };

#pragma pack(pop)

  static_assert(sizeof(encrypted_rtsp_header_t) == 24);
  static_assert(offsetof(encrypted_rtsp_header_t, tag) == 8);

  /**
   * @brief RTSP launch session state shared with stream setup.
   */
  struct launch_session_t {
    uint32_t id;  ///< RTSP launch-session identifier assigned before stream startup.

    crypto::aes_t gcm_key;  ///< AES-GCM key negotiated for encrypted RTSP messages.
    crypto::aes_t iv;  ///< Initial RTSP AES-GCM IV supplied by the client.

    std::string av_ping_payload;  ///< AV ping payload.
    uint32_t control_connect_data;  ///< Client-provided token used when connecting the control channel.

    bool host_audio;  ///< Whether host audio should be played locally.
    std::string unique_id;  ///< Moonlight client unique identifier for this launch request.
    int width;  ///< Frame or display width in pixels.
    int height;  ///< Frame or display height in pixels.
    int fps;  ///< Requested video frame rate.
    int gcmap;  ///< Game controller mapping requested by the client.
    int appid;  ///< Application ID requested for launch or resume.
    int surround_info;  ///< Encoded GameStream surround-sound capability flags.
    std::string surround_params;  ///< Client-provided surround-sound layout parameters.
    bool continuous_audio;  ///< Whether audio packets continue during silence.
    bool enable_hdr;  ///< Whether HDR streaming is requested.
    bool enable_sops;  ///< Whether sequence output protection is requested.
    std::string client_name;  ///< Friendly client name from initial pairing.

    std::optional<crypto::cipher::gcm_t> rtsp_cipher;  ///< AES-GCM cipher used once encrypted RTSP is negotiated.
    std::string rtsp_url_scheme;  ///< URL scheme selected by the RTSP SETUP flow.
    uint32_t rtsp_iv_counter;  ///< Counter value mixed into encrypted RTSP IVs.
    std::string client_cert;  ///< PEM certificate for the paired Moonlight client.

    /**
     * @brief Undoes what this launch or resume changed, such as the display configuration, if it expires before its
     *        stream starts. Empty when it changed nothing a stream depends on.
     */
    std::function<void()> on_abandoned;
  };

  /**
   * @brief The one launch or resume that may be between its HTTP request and the start of its stream.
   * @details A launch or resume reserves the slot before it touches the display, so a second one can't change the
   *          display under a client that's still connecting. Raising the attempt's launch session turns the
   *          reservation into the pending session, which the RTSP handshake then starts. Thread-safe.
   */
  class launch_slot_t {
  public:
    /**
     * @brief Reserve the slot for a new attempt.
     * @return Whether the slot was free: no other attempt holds a reservation or a pending session.
     */
    [[nodiscard]] bool reserve();

    /**
     * @brief Give up a reservation without raising a session, after a failed launch or resume.
     */
    void unreserve();

    /**
     * @brief Turn the reservation into the pending session the RTSP handshake starts.
     * @param launch_session The attempt's session.
     */
    void raise(std::shared_ptr<launch_session_t> launch_session);

    /**
     * @brief Get the pending session.
     * @return The pending session, or nullptr when there is none.
     */
    [[nodiscard]] std::shared_ptr<launch_session_t> pending() const;

    /**
     * @brief Check whether a session is still the pending one.
     * @param launch_session_id The session's ID.
     * @return False once it was taken, e.g. because it expired.
     */
    [[nodiscard]] bool is_pending(uint32_t launch_session_id) const;

    /**
     * @brief Take the pending session, if it's the given one.
     * @param launch_session_id The session's ID.
     * @return The session, or nullptr when another one or none is pending.
     */
    std::shared_ptr<launch_session_t> take(uint32_t launch_session_id);

    /**
     * @brief Take whichever session is pending.
     * @return The session, or nullptr when there is none.
     */
    std::shared_ptr<launch_session_t> take();

  private:
    mutable std::mutex mutex_;
    bool reserved_ {false};
    std::shared_ptr<launch_session_t> pending_;
  };

  /**
   * @brief A reservation of the launch slot, held by a launch or resume until it raises its session.
   * @details Releases the reservation when destroyed without having been raised.
   */
  class launch_reservation_t {
  public:
    launch_reservation_t() = default;

    /**
     * @brief Hold a reservation already made on a slot.
     * @param slot The slot that was reserved.
     */
    explicit launch_reservation_t(launch_slot_t &slot);

    launch_reservation_t(const launch_reservation_t &) = delete;
    launch_reservation_t &operator=(const launch_reservation_t &) = delete;

    /**
     * @brief Take over another reservation.
     * @param other The reservation to take over; it no longer holds one.
     */
    launch_reservation_t(launch_reservation_t &&other) noexcept;

    /**
     * @brief Take over another reservation, releasing any this one holds.
     * @param other The reservation to take over; it no longer holds one.
     * @return This reservation.
     */
    launch_reservation_t &operator=(launch_reservation_t &&other) noexcept;

    ~launch_reservation_t();

    /**
     * @brief Check whether this holds a reservation.
     * @return True if the slot was reserved and not yet raised or released.
     */
    explicit operator bool() const;

    /**
     * @brief Raise the attempt's session, which the RTSP handshake then starts.
     * @param launch_session The attempt's session.
     */
    void raise(std::shared_ptr<launch_session_t> launch_session);

  private:
    launch_slot_t *slot_ {nullptr};
  };

  /**
   * @brief Reserve the launch slot before a launch or resume touches the display.
   * @return A reservation that converts to true, or to false when another attempt holds the slot.
   */
  [[nodiscard]] launch_reservation_t reserve_launch();

  /**
   * @brief Queue a launch session until the RTSP client connects.
   * @details The session expires if the client doesn't start its stream within the ping timeout. An expired session
   *          is dropped, its handshake is refused, and its `on_abandoned` runs if no stream started.
   *
   * @param reservation The attempt's reservation.
   * @param launch_session Session state prepared by the GameStream launch handler.
   */
  void launch_session_raise(launch_reservation_t reservation, std::shared_ptr<launch_session_t> launch_session);

  /**
   * @brief Clear state for the specified launch session.
   * @param launch_session_id The ID of the session to clear.
   */
  void launch_session_clear(uint32_t launch_session_id);

  /**
   * @brief Get the number of active sessions.
   * @return Count of active sessions.
   */
  int session_count();

  /**
   * @brief Terminates all running streaming sessions, and drops a pending launch session.
   */
  void terminate_sessions();
  /**
   * @brief Terminate active sessions associated with a client certificate.
   *
   * @param cert Certificate data or object used by the operation.
   */
  void terminate_sessions_by_cert(std::string_view cert);

  /**
   * @brief Runs the RTSP server loop.
   */
  void start();
}  // namespace rtsp_stream
