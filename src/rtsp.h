/**
 * @file src/rtsp.h
 * @brief Declarations for RTSP streaming.
 */
#pragma once

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

// lib includes
#include <boost/asio/steady_timer.hpp>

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
    std::optional<int> gcmap;  ///< Active controller mask, including zero, when supplied by the client.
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
    bool handshake_ended {};  ///< Only the RTSP loop can accept or expire ANNOUNCE.
    std::shared_ptr<std::atomic_bool> desktop_expired;  ///< Shared only with the process created by this launch.
    std::function<void()> on_abandoned;  ///< Undo display setup when a handshake expires before streaming.

    /**
     * @brief Let the next process poll reap this Desktop without blocking the RTSP loop.
     */
    void expire_pending_desktop() const {
      if (desktop_expired) {
        desktop_expired->store(true);
      }
    }

    /**
     * @brief A control connection can arrive after streaming starts. Its timeout must not undo the stream.
     */
    void stream_started() {
      handshake_ended = true;
      desktop_expired.reset();
      on_abandoned = {};
    }
  };

  /**
   * @brief The single launch or resume waiting for its control connection.
   * @note The RTSP server keeps this object alive until its event loop has stopped.
   */
  class pending_launch_t {
  public:
    /**
     * @brief Run launch timeouts on the RTSP event loop.
     * @param io_context Event loop that dispatches the timer.
     */
    explicit pending_launch_t(boost::asio::io_context &io_context):
        timer {io_context} {
    }

    /**
     * @brief Exclusive ownership of display preparation, released automatically on failure.
     */
    class reservation_t {
    public:
      /**
       * @brief Publish this attempt to the RTSP loop and start its handshake deadline.
       * @param launch Prepared session, shared with accepted sockets.
       * @param timeout Handshake timeout.
       */
      void raise(std::shared_ptr<launch_session_t> launch, std::chrono::milliseconds timeout);

    private:
      friend class pending_launch_t;

      explicit reservation_t(pending_launch_t &slot):
          slot {slot} {
      }

      pending_launch_t &slot;  ///< Server that issued the reservation.
    };

    /**
     * @brief Reserve before inspecting process state or preparing displays.
     * @return A handle, or null while setup, a handshake or its cleanup owns the slot.
     */
    [[nodiscard]] std::shared_ptr<reservation_t> reserve();

    /**
     * @brief Expire only the matching handshake on the RTSP event loop.
     * @param id ID captured when the timer was armed.
     * @return Deferred cleanup holding the slot, or an empty function when no undo is needed.
     */
    [[nodiscard]] std::function<void()> expire(uint32_t id);

    /**
     * @brief Keep the current launch alive for an accepted RTSP socket.
     * @return Pending session, or an empty pointer if no launch is pending.
     */
    std::shared_ptr<launch_session_t> current();

    /**
     * @brief Remove only the matching launch without waiting for another one.
     * @param id Session that connected or timed out.
     * @return Removed session, or an empty pointer if it is no longer pending.
     */
    std::shared_ptr<launch_session_t> clear(uint32_t id);

  private:
    /**
     * @brief Remove the current handshake under the caller's lock.
     * @param id ID of the handshake to remove.
     * @return Matching session or null.
     */
    std::shared_ptr<launch_session_t> take_locked(uint32_t id);

    /**
     * @brief Hand the unoccupied slot to setup or cleanup under the caller's lock.
     * @return Sole owner of this reservation.
     */
    std::shared_ptr<reservation_t> reserve_locked();

    std::weak_ptr<reservation_t> owner;  ///< Setup or cleanup owns the slot without holding the mutex during I/O.
    std::mutex mutex;  ///< Serializes session changes and operations on the shared timer.
    std::shared_ptr<launch_session_t> session;  ///< Launch shared by the RTSP handshake sockets.
    boost::asio::steady_timer timer;  ///< Expiration of the current handshake.
  };

  /**
   * @brief Claim the shared launch slot before any display or application changes.
   * @return Reservation, or null if a launch is already in progress.
   */
  [[nodiscard]] std::shared_ptr<pending_launch_t::reservation_t> reserve_launch();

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
   * @brief Terminates all running streaming sessions.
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
