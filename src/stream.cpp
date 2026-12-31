/**
 * @file src/stream.cpp
 * @brief Definitions for the streaming protocols.
 */

// standard includes
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <utility>

// lib includes
#include <boost/endian/arithmetic.hpp>
#include <openssl/err.h>
#include <rs.h>

// Keep this separate so clang-format preserves the include order.
#include "compat/moonlight.h"

// local includes
#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"
#include "process.h"
#include "stream.h"
#include "sync.h"
#include "system_tray.h"
#include "thread_safe.h"
#include "utility.h"

constexpr int IDX_START_A = 0;  ///< Control-stream message index for the first stream-start packet.
constexpr int IDX_START_B = 1;  ///< Control-stream message index for the second stream-start packet.
constexpr int IDX_INVALIDATE_REF_FRAMES = 2;  ///< Control-stream message index for invalidate ref frames.
constexpr int IDX_LOSS_STATS = 3;  ///< Control-stream message index for loss stats.
constexpr int IDX_INPUT_DATA = 5;  ///< Control-stream message index for input data.
constexpr int IDX_RUMBLE_DATA = 6;  ///< Control-stream message index for rumble data.
constexpr int IDX_TERMINATION = 7;  ///< Control-stream message index for termination.
constexpr int IDX_PERIODIC_PING = 8;  ///< Control-stream message index for periodic ping.
constexpr int IDX_REQUEST_IDR_FRAME = 9;  ///< Control-stream message index for request idr frame.
constexpr int IDX_ENCRYPTED = 10;  ///< Control-stream message index for encrypted.
constexpr int IDX_HDR_MODE = 11;  ///< Control-stream message index for hdr mode.
constexpr int IDX_RUMBLE_TRIGGER_DATA = 12;  ///< Control-stream message index for rumble trigger data.
constexpr int IDX_SET_MOTION_EVENT = 13;  ///< Control-stream message index for set motion event.
constexpr int IDX_SET_RGB_LED = 14;  ///< Control-stream message index for set rgb led.
constexpr int IDX_SET_ADAPTIVE_TRIGGERS = 15;  ///< Control-stream message index for set adaptive triggers.
constexpr int IDX_SET_PLAYER_LEDS = 16;  ///< Control-stream message index for set player indicator LEDs.

static const std::array<short, 17> packetTypes = {
  0x0305,  // Start A
  0x0307,  // Start B
  0x0301,  // Invalidate reference frames
  0x0201,  // Loss Stats
  0x0204,  // Frame Stats (unused)
  0x0206,  // Input data
  0x010b,  // Rumble data
  0x0109,  // Termination
  0x0200,  // Periodic Ping
  0x0302,  // IDR frame
  0x0001,  // fully encrypted
  0x010e,  // HDR mode
  0x5500,  // Rumble triggers (Sunshine protocol extension)
  0x5501,  // Set motion event (Sunshine protocol extension)
  0x5502,  // Set RGB LED (Sunshine protocol extension)
  0x5503,  // Set Adaptive triggers (Sunshine protocol extension)
  0x5504,  // Set player indicator LEDs (Sunshine protocol extension)
};

namespace asio = boost::asio;
namespace sys = boost::system;

using asio::ip::tcp;
using asio::ip::udp;

using namespace std::literals;

namespace stream {

  /**
   * @brief Enumerates supported socket options.
   */
  enum class socket_e : int {
    video,  ///< Video
    audio  ///< Audio
  };

#pragma pack(push, 1)

  /**
   * @brief Packed short video frame header sent before video payload bytes.
   */
  struct video_short_frame_header_t {
    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    std::uint8_t headerType;  ///< Always 0x01 for short headers.

    // Sunshine extension
    // Frame processing latency, in 1/10 ms units
    //     zero when the frame is repeated or there is no backend implementation
    boost::endian::little_uint16_at frame_processing_latency;  ///< Frame processing latency.

    // Currently known values:
    // 1 = Normal P-frame
    // 2 = IDR-frame
    // 4 = P-frame with intra-refresh blocks
    // 5 = P-frame after reference frame invalidation
    std::uint8_t frameType;  ///< Frame type.

    // Length of the final packet payload for codecs that cannot handle
    // zero padding, such as AV1 (Sunshine extension).
    boost::endian::little_uint16_at lastPayloadLen;  ///< Last payload len.

    std::array<std::uint8_t, 2> unknown;  ///< Reserved bytes with no known client-visible meaning.
  };

  static_assert(
    sizeof(video_short_frame_header_t) == 8,
    "Short frame header must be 8 bytes"
  );

  /**
   * @brief Packed RTP and video headers for an unencrypted video packet.
   */
  struct video_packet_raw_t {
    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
    std::array<char, 4> reserved;  ///< Reserved protocol padding bytes.

    NV_VIDEO_PACKET packet;  ///< GameStream video packet header.
  };

  /**
   * @brief AES-GCM prefix written before encrypted video packet payloads.
   */
  struct video_packet_enc_prefix_t {
    /**
     * @brief IV.
     */
    std::array<std::uint8_t, 12> iv;  // 12-byte IV is ideal for AES-GCM
    std::uint32_t frameNumber;  ///< Frame number.
    std::array<std::uint8_t, 16> tag;  ///< Authentication tag appended to the encrypted payload.
  };

  /**
   * @brief Packed RTP header for an audio packet.
   */
  struct audio_packet_t {
    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
  };

  /**
   * @brief Packed control-channel header used before control payloads.
   */
  struct control_header_v2 {
    std::uint16_t type;  ///< Control message type.
    std::uint16_t payloadLength;  ///< Payload length.

    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }
  };

  /**
   * @brief Control-channel termination message payload.
   */
  struct control_terminate_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint32_t ec;  ///< Error code reported by the termination message.
  };

  /**
   * @brief Control payload that sets controller rumble motors.
   */
  struct control_rumble_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint32_t useless;  ///< Reserved field kept for protocol compatibility.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t lowfreq;  ///< Low-frequency rumble motor intensity.
    std::uint16_t highfreq;  ///< High-frequency rumble motor intensity.
  };

  /**
   * @brief Control payload that sets trigger rumble motors.
   */
  struct control_rumble_triggers_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t left;  ///< Left trigger or motor intensity.
    std::uint16_t right;  ///< Right trigger or motor intensity.
  };

  /**
   * @brief Control payload that enables or disables motion reports.
   */
  struct control_set_motion_event_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint16_t reportrate;  ///< Requested motion report rate.
    std::uint8_t type;  ///< Protocol or controller type discriminator.
  };

  /**
   * @brief Control payload that sets controller RGB LED color.
   */
  struct control_set_rgb_led_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint8_t r;  ///< Red LED channel.
    std::uint8_t g;  ///< Green LED channel.
    std::uint8_t b;  ///< Blue LED channel.
  };

  /**
   * @brief Control payload that sets controller player indicator LEDs.
   */
  struct control_set_player_leds_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    std::uint8_t solid;  ///< Four-bit mask of solid player indicators.
    std::uint8_t flashing;  ///< Four-bit mask of flashing player indicators.
  };

  /**
   * @brief Control payload that configures DualSense adaptive triggers.
   */
  struct control_adaptive_triggers_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint16_t id;  ///< Controller identifier associated with this message.
    /**
     * 0x04 - Right trigger
     * 0x08 - Left trigger
     */
    std::uint8_t event_flags;
    std::uint8_t type_left;  ///< Adaptive-trigger mode for the left trigger.
    std::uint8_t type_right;  ///< Adaptive-trigger mode for the right trigger.
    std::array<std::uint8_t, DS_EFFECT_PAYLOAD_SIZE> left;  ///< Left adaptive-trigger effect payload.
    std::array<std::uint8_t, DS_EFFECT_PAYLOAD_SIZE> right;  ///< Right adaptive-trigger effect payload.
  };

  /**
   * @brief Control payload that toggles HDR mode and carries metadata.
   */
  struct control_hdr_mode_t {
    control_header_v2 header;  ///< Control message header preceding this payload.

    std::uint8_t enabled;  ///< Nonzero when HDR should be enabled.

    // Sunshine protocol extension
    SS_HDR_METADATA metadata;  ///< HDR10 metadata sent with the control message.
  };

  /**
   * @brief Packed encrypted control-channel envelope.
   */
  struct control_encrypted_t {
    std::uint16_t encryptedHeaderType;  ///< Always LE 0x0001.
    std::uint16_t length;  ///< Size of seq, tag, secondary header, and data.

    // seq is accepted as an arbitrary value in Moonlight
    std::uint32_t seq;  ///< Monotonically increasing sequence number used as the AES-GCM IV.

    /**
     * @brief Return a pointer to the protocol payload following the packet header.
     *
     * @return Parsed or serialized payload data.
     */
    uint8_t *payload() {
      return (uint8_t *) (this + 1);
    }

    // encrypted control_header_v2 and payload data follow
  };

  /**
   * @brief Pointer to a packed encrypted control-channel envelope.
   */
  using control_encrypted_p = control_encrypted_t *;

  /**
   * @brief Packed RTP and FEC headers for an audio recovery packet.
   */
  struct audio_fec_packet_t {
    RTP_PACKET rtp;  ///< RTP header that prefixes this payload.
    AUDIO_FEC_HEADER fecHeader;  ///< Audio forward-error-correction header.
  };

#pragma pack(pop)

  static_assert(sizeof(video_packet_raw_t) == sizeof(RTP_PACKET) + 4 + sizeof(NV_VIDEO_PACKET));
  static_assert(offsetof(video_packet_raw_t, packet) == sizeof(RTP_PACKET) + 4);
  static_assert(sizeof(video_packet_enc_prefix_t) == 32);
  static_assert(offsetof(video_packet_enc_prefix_t, frameNumber) == 12);
  static_assert(offsetof(video_packet_enc_prefix_t, tag) == 16);
  static_assert(sizeof(control_adaptive_triggers_t) == 9 + 2 * DS_EFFECT_PAYLOAD_SIZE);
  static_assert(offsetof(control_adaptive_triggers_t, left) == 9);
  static_assert(offsetof(control_adaptive_triggers_t, right) == 9 + DS_EFFECT_PAYLOAD_SIZE);

  /**
   * @brief Round a byte count up to the next PKCS#7 padding boundary.
   *
   * @param size Number of bytes or elements requested.
   * @return `size` rounded up to the next PKCS#7 block boundary.
   */
  constexpr std::size_t round_to_pkcs7_padded(std::size_t size) {
    return ((size + 15) / 16) * 16;
  }

  constexpr std::size_t MAX_AUDIO_PACKET_SIZE = 1400;  ///< Protocol or platform constant for max audio packet size.

  /**
   * @brief AES key storage used for audio packet encryption.
   */
  using audio_aes_t = std::array<char, round_to_pkcs7_padded(MAX_AUDIO_PACKET_SIZE)>;

  /**
   * @brief Audio/video session identifier carried by GameStream packets.
   */
  using av_session_id_t = std::variant<asio::ip::address, std::string>;  // IP address or SS-Ping-Payload from RTSP handshake
  /**
   * @brief Mail queue carrying encoded stream packets to sender threads.
   */
  using message_queue_t = std::shared_ptr<safe::queue_t<std::pair<udp::endpoint, std::string>>>;
  /**
   * @brief Shared queue set used to distribute packet queues to broadcast workers.
   */
  using message_queue_queue_t = std::shared_ptr<safe::queue_t<std::tuple<socket_e, av_session_id_t, message_queue_t>>>;

  // return bytes written on success
  // return -1 on error
  static inline int encode_audio(bool encrypted, const audio::buffer_t &plaintext, uint8_t *destination, crypto::aes_t &iv, crypto::cipher::cbc_t &cbc) {
    // If encryption isn't enabled
    if (!encrypted) {
      std::ranges::copy(plaintext, destination);
      return (int) plaintext.size();
    }

    return cbc.encrypt(std::string_view {(char *) std::begin(plaintext), plaintext.size()}, destination, &iv);
  }

  static inline void while_starting_do_nothing(std::atomic<session::state_e> &state) {
    while (state.load(std::memory_order_acquire) == session::state_e::STARTING) {
      std::this_thread::sleep_for(1ms);
    }
  }

  /**
   * @brief ENet control server that routes incoming control packets to stream sessions.
   */
  class control_server_t {
  public:
    /**
     * @brief Bind the underlying socket or graphics resource to its target.
     *
     * @param address_family Address family.
     * @param port TCP or UDP port number.
     * @return Network operation status.
     */
    int bind(net::af_e address_family, std::uint16_t port) {
      _host = net::host_create(address_family, _addr, port);

      return !(bool) _host;
    }

    // Get session associated with address.
    // If none are found, try to find a session not yet claimed. (It will be marked by a port of value 0
    // If none of those are found, return nullptr
    /**
     * @brief Return the session value from the backend.
     *
     * @param peer Remote endpoint associated with the socket.
     * @param connect_data Connect data.
     * @return Existing session for the peer/connect-data pair, or nullptr when none matches.
     */
    session_t *get_session(const net::peer_t peer, uint32_t connect_data);

    // Circular dependency:
    //   iterate refers to session
    //   session refers to broadcast_ctx_t
    //   broadcast_ctx_t refers to control_server_t
    // Therefore, iterate is implemented further down the source file
    /**
     * @brief Service the control socket once and dispatch the resulting ENet event to its session.
     *
     * Every event refreshes the session's inbound inactivity deadline (`pingTimeout`). A connect event also
     * configures the peer's ENet retry timeout, which is separate from that deadline. ENet's defaults are floors:
     * the minimum is the larger of ENet's default minimum (5 s) and `ping_timeout`, so a short outage does not drop
     * the client, and the maximum is the larger of ENet's default maximum (30 s) and `ping_timeout`. A
     * `ping_timeout` below the defaults therefore never ends an active session earlier than ENet would.
     *
     * @param timeout Maximum time to wait for the operation.
     */
    void iterate(std::chrono::milliseconds timeout);

    /**
     * @brief Call the handler for a given control stream message.
     * @param type The message type.
     * @param session The session the message was received on.
     * @param payload The payload of the message.
     * @param reinjected `true` if this message is being reprocessed after decryption.
     */
    void call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected);

    /**
     * @brief Register or visit handlers stored in the map.
     *
     * @param type Protocol, message, or resource type selector.
     * @param cb Callback invoked for each matching message or session.
     */
    void map(uint16_t type, std::function<void(session_t *, const std::string_view &)> cb) {
      _map_type_cb.try_emplace(type, std::move(cb));
    }

    /**
     * @brief Send the serialized response over the active socket.
     *
     * @param payload Optional payload body to include in the response.
     * @param peer Remote endpoint associated with the socket.
     * @return Network operation status.
     */
    int send(const std::string_view &payload, net::peer_t peer) {
      if (auto packet = enet_packet_create(payload.data(), payload.size(), ENET_PACKET_FLAG_RELIABLE); enet_peer_send(peer, 0, packet)) {
        enet_packet_destroy(packet);

        return -1;
      }

      return 0;
    }

    /**
     * @brief Flush pending packets to the stream socket.
     */
    void flush() {
      enet_host_flush(_host.get());
    }

    // Callbacks
    std::unordered_map<std::uint16_t, std::function<void(session_t *, const std::string_view &)>> _map_type_cb;  ///< Control-message handlers keyed by packet type.

    // All active sessions (including those still waiting for a peer to connect)
    sync_util::sync_t<std::vector<session_t *>> _sessions;  ///< Active sessions registered with the control server.

    // ENet peer to session mapping for sessions with a peer connected
    sync_util::sync_t<std::map<net::peer_t, session_t *>> _peer_to_session;  ///< Peer to session.

    ENetAddress _addr;  ///< Local ENet address used by the control channel.
    net::host_t _host;  ///< ENet host object that owns the control socket.
  };

  /**
   * @brief A bound video socket that can outlive a pending handshake or a broadcast.
   */
  struct video_listener_t {
    asio::io_context io;  ///< Executor kept alive by the socket's owners.
    udp::socket socket {io};  ///< Fixed UDP port shared by all sessions using this stream index.
    std::mutex mutex;  ///< Protects pending PINGs across concurrent launches.
    std::map<std::string, std::shared_ptr<safe::event_t<udp::endpoint>>> pending;  ///< One-shot endpoint registrations.
    std::array<char, sizeof(SS_PING) + 1> buffer;  ///< Extra byte distinguishes oversized packets.
    udp::endpoint source;  ///< Source of the pending receive.
    std::jthread receiver;  ///< Only secondary sockets need a dedicated executor.

    /** @brief Stop the secondary receiver before its buffers are destroyed. */
    ~video_listener_t() {
      io.stop();
    }

    /** @brief Deliver only exact session-ID pings to this socket's registered stream. */
    bool dispatch(const char *data, size_t size, const udp::endpoint &peer) {
      if (size != sizeof(SS_PING)) {
        return false;
      }
      SS_PING ping;
      std::memcpy(&ping, data, sizeof(ping));
      std::lock_guard lock(mutex);
      auto node = pending.extract(std::string(ping.payload, sizeof(ping.payload)));
      if (node.empty()) {
        return false;
      }
      node.mapped()->raise(peer);
      return true;
    }

    /** @brief Keep receiving while secondary streams share this port. */
    void receive() {
      socket.async_receive_from(asio::buffer(buffer), source, [this](auto ec, size_t size) {
        if (!ec) {
          dispatch(buffer.data(), size, source);
        }
        if (!io.stopped()) {
          receive();
        }
      });
    }

    /** @brief Register before ANNOUNCE responds so early client PINGs are retained. */
    void expect(const std::string &token, const std::shared_ptr<safe::event_t<udp::endpoint>> &event, bool secondary) {
      std::lock_guard lock(mutex);
      pending.emplace(token, event);
      if (secondary && !receiver.joinable()) {
        receive();
        receiver = std::jthread([this] {
          io.run();
        });
      }
    }

    /** @brief Cancel a registration after timeout or session shutdown. */
    void cancel(const std::string &token) {
      std::lock_guard lock(mutex);
      pending.erase(token);
    }
  };

  /**
   * @brief UDP broadcast socket and target address state.
   */
  struct broadcast_ctx_t {
    message_queue_queue_t message_queue_queue;  ///< Queues carrying encoded video and audio packets to sender threads.

    std::jthread recv_thread;  ///< Thread that receives incoming control-channel messages.
    std::jthread video_thread;  ///< Thread that sends encoded video packets.
    std::jthread audio_thread;  ///< Thread that sends encoded audio packets.
    std::jthread control_thread;  ///< Thread that runs the ENet control server.

    std::shared_ptr<video_listener_t> primary;  ///< Stream zero, shared with pending SETUP requests.
    std::optional<udp::socket> audio_sock;  ///< Audio receiver on the primary listener's executor.

    control_server_t control_server;  ///< ENet server for GameStream control packets.
  };

  /** @brief Independent packetizer and capture state retained during a frame send. */
  struct video_channel_t {
    std::size_t index {};  ///< Position in the negotiated stream list.
    video::config_t config;  ///< Per-output encoder configuration.
    int packetsize;  ///< Negotiated packet size.
    int minRequiredFecPackets;  ///< Minimum parity shard count.
    safe::mail_t mail;  ///< Capture mailbox for this output.
    safe::mail_raw_t::event_t<bool> shutdown_event;  ///< Stop this capture.
    std::shared_ptr<input::viewport_t> viewport;  ///< Coordinate space for absolute input.
    safe::mail_raw_t::event_t<video::hdr_info_t> hdr_queue;  ///< HDR metadata for this output.
    std::shared_ptr<video_listener_t> listener;  ///< Source port for every datagram.
    std::shared_ptr<safe::event_t<udp::endpoint>> ping;  ///< Initial v1 endpoint discovery.
    sync_util::sync_t<asio::ip::address> localAddress;  ///< Address chosen by the control connection.
    std::string ping_payload;  ///< Payload expected from video-channel ping packets.

    std::uint32_t lowseq {};  ///< Next base sequence number for video RTP packets.
    udp::endpoint peer;  ///< Client UDP endpoint for the video channel.

    std::optional<crypto::cipher::gcm_t> cipher;  ///< Optional AES-GCM cipher for encrypted video packets.
    std::shared_ptr<std::atomic_uint64_t> gcm_iv_counter;  ///< Counter incorporated into video AES-GCM initialization vectors.

    safe::mail_raw_t::event_t<bool> idr_events;  ///< Event requesting an instantaneous decoder refresh frame.
    safe::mail_raw_t::event_t<std::pair<int64_t, int64_t>> invalidate_ref_frames_events;  ///< Event carrying the reference-frame range to invalidate.

    std::unique_ptr<platf::deinit_t> qos;  ///< Lifetime guard for video-socket QoS configuration.
  };

  /** @brief Reserve small batches on the session's shared 800 Mbps pacing clock. */
  struct video_pacer_t {
    std::mutex mutex;  ///< Protects the next transmission deadline.
    std::chrono::steady_clock::time_point next {};  ///< Earliest start of the next batch.

    /** @brief Allocate a slot without holding the mutex while sleeping or transmitting. */
    auto reserve(std::size_t bytes, std::chrono::steady_clock::time_point now) {
      std::lock_guard lock(mutex);
      auto due = std::max(now, next);
      next = due + std::chrono::nanoseconds(bytes * 10);
      return due;
    }
  };

  /**
   * @brief Runtime state for one audio/video streaming session.
   */
  struct session_t {
    config_t config;  ///< Stream or encoder configuration captured for the worker.

    safe::mail_t mail;  ///< Mailbox used to distribute packets and lifecycle events.

    std::shared_ptr<input::input_t> input;  ///< Platform input device state for this stream.

    video_pacer_t pacer;  ///< Aggregate pacing for this session's independent senders.
    message_queue_t audio_pings;  ///< Wake audio discovery when a selected video fails.
    std::jthread audioThread;  ///< Audio thread.
    std::vector<std::jthread> video_threads;  ///< One capture worker per selected output.

    std::chrono::steady_clock::time_point pingTimeout;  ///< Deadline for receiving the next client ping.

    safe::shared_t<broadcast_ctx_t>::ptr_t broadcast_ref;  ///< Shared broadcast context retained while the session is active.

    boost::asio::ip::address localAddress;  ///< Local address.

    std::vector<std::shared_ptr<video_channel_t>> videos;  ///< In client selection order.

    /** @brief Wake all workers, including streams still waiting for their first packet. */
    void stop_workers() {
      shutdown_event->raise(true);
      if (audio_pings) {
        audio_pings->stop();
      }
      for (auto &channel : videos) {
        channel->shutdown_event->raise(true);
        if (channel->ping) {
          channel->ping->stop();
        }
      }
    }

    struct {
      crypto::cipher::cbc_t cipher;  ///< AES-CBC cipher used for audio-packet encryption.
      std::string ping_payload;  ///< Payload expected from audio-channel ping packets.

      std::uint16_t sequenceNumber;  ///< Next RTP sequence number for an audio packet.
      std::uint32_t avRiKeyId;  ///< Base audio encryption key identifier decoded from the first four IV bytes in big-endian order.
      std::uint32_t timestamp;  ///< RTP timestamp for the next audio packet.
      udp::endpoint peer;  ///< Client UDP endpoint for the audio channel.

      util::buffer_t<char> shards;  ///< Backing storage for audio data and parity shards.
      util::buffer_t<uint8_t *> shards_p;  ///< Pointer table passed to the audio Reed-Solomon encoder.

      audio_fec_packet_t fec_packet;  ///< Reusable packet header for audio forward-error-correction shards.
      std::unique_ptr<platf::deinit_t> qos;  ///< Lifetime guard for audio-socket QoS configuration.
    } audio;  ///< Audio capture configuration for the stream..

    struct {
      crypto::cipher::gcm_t cipher;  ///< AES-GCM cipher for the encrypted control channel.
      crypto::aes_t legacy_input_enc_iv;  ///< Input IV used when full control-stream encryption is unavailable.
      crypto::aes_t incoming_iv;  ///< Initialization vector for incoming control messages.
      crypto::aes_t outgoing_iv;  ///< Initialization vector for outgoing control messages.

      std::uint32_t connect_data;  ///< Session identifier used by clients supporting `ML_FF_SESSION_ID_V1`.
      std::string expected_peer_address;  ///< Expected address for legacy clients without `ML_FF_SESSION_ID_V1`.

      net::peer_t peer;  ///< Connected ENet peer for the control channel.
      std::uint32_t seq;  ///< Sequence number for the next encrypted control message.

      platf::feedback_queue_t feedback_queue;  ///< Queue of controller feedback awaiting control-channel delivery.

    } control;  ///< Runtime state for the encrypted GameStream control channel.

    std::uint32_t launch_session_id;  ///< RTSP launch-session ID associated with this stream.
    std::string client_cert;  ///< PEM certificate for the paired client owning the stream.
    std::string input_session_id;  ///< Stable client identity used to retain input devices across resume.

    safe::mail_raw_t::event_t<bool> shutdown_event;  ///< Event raised when the stream should shut down.
    safe::signal_t controlEnd;  ///< Signal raised when the control channel exits.

    std::atomic<session::state_e> state;  ///< Current lifecycle state observed by stream workers.
  };

  constexpr std::uint16_t video_control = 0x5600;  ///< Private multi-video control envelope.

  /** @brief Route only client-to-host video messages after control stream authentication. */
  static void route_video_control(session_t &session, std::string_view payload, bool decrypted) {
    if (session.config.tracks.empty() || payload.size() < 4 || payload[1] != 0) {
      return;
    }
    const auto index = static_cast<std::uint8_t>(payload[0]);
    if (index >= session.videos.size()) {
      return;
    }
    auto &channel = *session.videos[index];
    std::uint16_t type;
    std::memcpy(&type, payload.data() + 2, sizeof(type));
    payload.remove_prefix(4);
    switch (util::endian::little(type)) {
      case 0x0302:
        if (payload.size() == 2) {
          channel.idr_events->raise(true);
        }
        break;
      case SS_RFI_REQUEST_PTYPE:
        if (payload.size() == sizeof(SS_RFI_REQUEST)) {
          SS_RFI_REQUEST request;
          std::memcpy(&request, payload.data(), sizeof(request));
          channel.invalidate_ref_frames_events->raise(std::make_pair<std::int64_t, std::int64_t>(util::endian::little(request.firstFrameIndex), util::endian::little(request.lastFrameIndex)));
        }
        break;
      case 0x0206:
        if (decrypted) {
          input::passthrough_multivideo(session.input, {payload.begin(), payload.end()}, session.mail, channel.viewport);
        }
        break;
      case SS_LTR_FRAME_ACK_PTYPE:
        if (payload.size() == sizeof(SS_LTR_FRAME_ACK)) {
          BOOST_LOG(verbose) << "LTR acknowledgement for stream " << channel.index;
        }
        break;
      case SS_FRAME_FEC_PTYPE:
        if (payload.size() == sizeof(SS_FRAME_FEC_STATUS)) {
          BOOST_LOG(verbose) << "Frame FEC status for stream " << channel.index;
        }
        break;
      case 0x0201:
        if (payload.size() == 32) {
          BOOST_LOG(verbose) << "Loss statistics for stream " << channel.index;
        }
        break;
    }
  }

  /**
   * First part of cipher must be struct of type control_encrypted_t
   *
   * returns empty string_view on failure
   * returns string_view pointing to payload data
   */
  template<std::size_t max_payload_size>
  static inline std::string_view encode_control(session_t *session, const std::string_view &plaintext, std::array<std::uint8_t, max_payload_size> &tagged_cipher) {
    static_assert(
      max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size),
      "max_payload_size >= sizeof(control_encrypted_t) + sizeof(crypto::cipher::tag_size)"
    );

    if (session->config.controlProtocolType != 13) {
      return plaintext;
    }

    auto seq = session->control.seq++;

    auto &iv = session->control.outgoing_iv;
    if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
      // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
      // Section 8.2.1. The sequence number is our "invocation" field and the 'CH' in the
      // high bytes is the "fixed" field. Because each client provides their own unique
      // key, our values in the fixed field need only uniquely identify each independent
      // use of the client's key with AES-GCM in our code.
      //
      // The sequence number is 32 bits long which allows for 2^32 control stream messages
      // to be sent to each client before the IV repeats.
      iv.resize(12);
      std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
      iv[10] = 'H';  // Host originated
      iv[11] = 'C';  // Control stream
    } else {
      // Nvidia's old style encryption uses a 16-byte IV
      iv.resize(16);

      iv[0] = (std::uint8_t) seq;
    }

    auto packet = (control_encrypted_p) tagged_cipher.data();

    auto bytes = session->control.cipher.encrypt(plaintext, packet->payload(), &iv);
    if (bytes <= 0) {
      BOOST_LOG(error) << "Couldn't encrypt control data"sv;
      return {};
    }

    std::uint16_t packet_length = bytes + crypto::cipher::tag_size + sizeof(control_encrypted_t::seq);

    packet->encryptedHeaderType = util::endian::little(0x0001);
    packet->length = util::endian::little(packet_length);
    packet->seq = util::endian::little(seq);

    return std::string_view {(char *) tagged_cipher.data(), packet_length + sizeof(control_encrypted_t) - sizeof(control_encrypted_t::seq)};
  }

  /**
   * @brief Start periodic mDNS and service-discovery broadcasts.
   *
   * @param ctx Native context object used by the operation or callback.
   * @return 0 on success; nonzero when broadcast setup fails.
   */
  int start_broadcast(broadcast_ctx_t &ctx);
  /**
   * @brief Stop broadcast processing.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void end_broadcast(broadcast_ctx_t &ctx);

  static auto broadcast = safe::make_shared<broadcast_ctx_t>(start_broadcast, end_broadcast);

  /**
   * @brief Parse a control message from an ENet packet.
   *
   * @param packet ENet packet containing the control message type and payload.
   * @return The message type and payload view, or `std::nullopt` when the packet lacks a complete type.
   */
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet) {
    if (packet.data == nullptr || packet.dataLength < sizeof(std::uint16_t)) {
      return std::nullopt;
    }

    std::uint16_t type;
    std::memcpy(&type, packet.data, sizeof(type));

    return std::pair {
      type,
      std::string_view {
        reinterpret_cast<const char *>(packet.data) + sizeof(type),
        packet.dataLength - sizeof(type),
      },
    };
  }

  session_t *control_server_t::get_session(const net::peer_t peer, uint32_t connect_data) {
    {
      // Fast path - look up existing session by peer
      auto lg = _peer_to_session.lock();
      auto it = _peer_to_session->find(peer);
      if (it != _peer_to_session->end()) {
        return it->second;
      }
    }

    // Slow path - process new session
    TUPLE_2D(peer_port, peer_addr, platf::from_sockaddr_ex((sockaddr *) &peer->address.address));
    auto lg = _sessions.lock();
    for (auto pos = std::begin(*_sessions); pos != std::end(*_sessions); ++pos) {
      auto session_p = *pos;

      // Skip sessions that are already established
      if (session_p->control.peer) {
        continue;
      }

      // Identify the connection by the unique connect data if the client supports it.
      // Only fall back to IP address matching for clients without session ID support.
      if (session_p->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) {
        if (session_p->control.connect_data != connect_data) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by connect data match [v2]"sv;
        }
      } else {
        if (session_p->control.expected_peer_address != peer_addr) {
          continue;
        } else {
          BOOST_LOG(debug) << "Initialized new control stream session by IP address match [v1]"sv;
        }
      }

      // Once the control stream connection is established, RTSP session state can be torn down
      rtsp_stream::launch_session_clear(session_p->launch_session_id);

      session_p->control.peer = peer;

      // Use the local address from the control connection as the source address
      // for other communications to the client. This is necessary to ensure
      // proper routing on multi-homed hosts.
      auto local_address = platf::from_sockaddr((sockaddr *) &peer->localAddress.address);
      try {
        session_p->localAddress = boost::asio::ip::make_address(local_address);
        for (auto &channel : session_p->videos) {
          auto lock = channel->localAddress.lock();
          *channel->localAddress = session_p->localAddress;
        }
      } catch (const boost::system::system_error &e) {
        BOOST_LOG(error) << "boost::system::system_error in address parsing: " << e.what() << " (code: " << e.code() << ")"sv;
        throw;
      }

      BOOST_LOG(debug) << "Control local address ["sv << local_address << ']';
      BOOST_LOG(debug) << "Control peer address ["sv << peer_addr << ':' << peer_port << ']';

      // Insert this into the map for O(1) lookups in the future
      auto ptslg = _peer_to_session.lock();
      _peer_to_session->emplace(peer, session_p);
      return session_p;
    }

    return nullptr;
  }

  /**
   * @brief Call the handler for a given control stream message.
   * @param type The message type.
   * @param session The session the message was received on.
   * @param payload The payload of the message.
   * @param reinjected `true` if this message is being reprocessed after decryption.
   */
  void control_server_t::call(std::uint16_t type, session_t *session, const std::string_view &payload, bool reinjected) {
    // If we are using the encrypted control stream protocol, drop any messages that come off the wire unencrypted
    if (session->config.controlProtocolType == 13 && !reinjected && type != packetTypes[IDX_ENCRYPTED]) {
      BOOST_LOG(error) << "Dropping unencrypted message on encrypted control stream: "sv << util::hex(type).to_string_view();
      return;
    }

    if (type == video_control) {
      route_video_control(*session, payload, reinjected);
      return;
    }
    if (!session->config.tracks.empty() && (type == packetTypes[IDX_REQUEST_IDR_FRAME] || type == packetTypes[IDX_INVALIDATE_REF_FRAMES] || type == packetTypes[IDX_LOSS_STATS])) {
      return;
    }
    auto cb = _map_type_cb.find(type);
    if (cb == std::end(_map_type_cb)) {
      BOOST_LOG(debug)
        << "type [Unknown] { "sv << util::hex(type).to_string_view() << " }"sv << std::endl
        << "---data---"sv << std::endl
        << util::hex_vec(payload) << std::endl
        << "---end data---"sv;
    } else {
      cb->second(session, payload);
    }
  }

  void control_server_t::iterate(std::chrono::milliseconds timeout) {
    ENetEvent event;
    auto res = enet_host_service(_host.get(), &event, (enet_uint32) timeout.count());

    if (res > 0) {
      auto session = get_session(event.peer, event.data);
      if (!session) {
        BOOST_LOG(warning) << "Rejected connection from ["sv << platf::from_sockaddr((sockaddr *) &event.peer->address.address) << "]: it's not properly set up"sv;
        enet_peer_disconnect_now(event.peer, 0);

        return;
      }

      session->pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      switch (event.type) {
        case ENET_EVENT_TYPE_RECEIVE:
          {
            net::packet_t packet {event.packet};
            auto message = parse_control_packet(*packet);
            if (message) {
              call(message->first, session, message->second, false);
            }
          }
          break;
        case ENET_EVENT_TYPE_CONNECT:
          {
            BOOST_LOG(info) << "CLIENT CONNECTED"sv;
            // Without this the peer keeps ENet's default timeout (5 s minimum), so a short network outage
            // drops the client even though the session itself tolerates ping_timeout. Extend ENet's retry
            // window when the session's inactivity timeout needs more time; never shorten ENet's defaults.
            const auto ping_timeout = static_cast<enet_uint32>(config::stream.ping_timeout.count());
            enet_peer_timeout(
              event.peer,
              0,
              std::max<enet_uint32>(ENET_PEER_TIMEOUT_MINIMUM, ping_timeout),
              std::max<enet_uint32>(ENET_PEER_TIMEOUT_MAXIMUM, ping_timeout)
            );
          }
          break;
        case ENET_EVENT_TYPE_DISCONNECT:
          BOOST_LOG(info) << "CLIENT DISCONNECTED"sv;
          // No more clients to send video data to ^_^
          if (session->state == session::state_e::RUNNING) {
            session::stop(*session);
          }
          break;
        case ENET_EVENT_TYPE_NONE:
          break;
      }
    }
  }

  namespace fec {
    /**
     * @brief Limit data shards so data and parity fit in an 8-bit Reed-Solomon block.
     *
     * @param percentage Recovery-shard percentage between 0 and 100.
     * @return Maximum data shards with room for the requested parity shards.
     */
    int max_data_shards(int percentage) {
      // The 8-bit Reed-Solomon encoder allows 255 data and parity shards combined.
      // The max number of data shards per block is found by solving this system of equations for D:
      // D = 255 - P
      // P = D * F
      // which results in the solution:
      // D = 255 / (1 + F)
      // multiplied by 100 since F is the percentage as an integer:
      // D = (255 * 100) / (100 + F)
      return (RS8_DATA_SHARDS_MAX * 100) / (100 + percentage);
    }

    /**
     * @brief Owning pointer for a Reed-Solomon encoder instance.
     */
    using rs_t = util::safe_ptr<reed_solomon, [](reed_solomon *rs) {
      reed_solomon_release(rs);
    }>;

    /**
     * @brief Reed-Solomon FEC encoder state for video packets.
     */
    struct fec_t {
      size_t data_shards;  ///< Number of original packet shards in each FEC block.
      size_t nr_shards;  ///< Total data and recovery shards generated for each FEC block.
      size_t percentage;  ///< Recovery-shard percentage requested for the stream.

      size_t blocksize;  ///< Bytes reserved for the payload portion of each shard.
      size_t prefixsize;  ///< Bytes reserved before each shard payload for protocol headers.
      util::buffer_t<char> shards;  ///< Contiguous backing storage for all encoded FEC shards.
      util::buffer_t<char> headers;  ///< Backing storage for the RTP/FEC headers attached to shards.
      util::buffer_t<uint8_t *> shards_p;  ///< Pointer table passed to the Reed-Solomon encoder.

      std::vector<platf::buffer_descriptor_t> payload_buffers;  ///< Platform send descriptors for FEC payload buffers.

      /**
       * @brief Return the FEC shard data pointer for a packet-group element.
       *
       * @param el Packet-group element index.
       * @return Pointer to the shard bytes for the requested element.
       */
      char *data(size_t el) {
        return (char *) shards_p[el];
      }

      /**
       * @brief Return the FEC prefix bytes for the current packet group.
       *
       * @param el Packet-group element index.
       * @return Pointer to the element's prefix bytes, or nullptr when no prefix is used.
       */
      char *prefix(size_t el) {
        return prefixsize ? &headers[el * prefixsize] : nullptr;
      }

      /**
       * @brief Return the serialized size of the current object.
       *
       * @return Number of elements currently stored.
       */
      size_t size() const {
        return nr_shards;
      }
    };

    static fec_t encode(const std::string_view &payload, size_t blocksize, size_t fecpercentage, size_t minparityshards, size_t prefixsize) {
      auto payload_size = payload.size();

      auto pad = payload_size % blocksize != 0;

      auto aligned_data_shards = payload_size / blocksize;
      auto data_shards = aligned_data_shards + (pad ? 1 : 0);
      auto parity_shards = (data_shards * fecpercentage + 99) / 100;

      // increase the FEC percentage for this frame if the parity shard minimum is not met
      if (parity_shards < minparityshards && fecpercentage != 0) {
        parity_shards = minparityshards;
        fecpercentage = (100 * parity_shards) / data_shards;

        BOOST_LOG(verbose) << "Increasing FEC percentage to "sv << fecpercentage << " to meet parity shard minimum"sv << std::endl;
      }

      auto nr_shards = data_shards + parity_shards;

      // If we need to store a zero-padded data shard, allocate that first to
      // to keep the shards in order and reduce buffer fragmentation
      auto parity_shard_offset = pad ? 1 : 0;
      util::buffer_t<char> shards {(parity_shard_offset + parity_shards) * blocksize};
      util::buffer_t<uint8_t *> shards_p {nr_shards};
      std::vector<platf::buffer_descriptor_t> payload_buffers;
      payload_buffers.reserve(2);

      // Point into the payload buffer for all except the final padded data shard
      auto next = std::begin(payload);
      for (auto x = 0; x < aligned_data_shards; ++x) {
        shards_p[x] = (uint8_t *) next;
        next += blocksize;
      }
      payload_buffers.emplace_back(std::begin(payload), aligned_data_shards * blocksize);

      // If the last data shard needs to be zero-padded, we must use the shards buffer
      if (pad) {
        shards_p[aligned_data_shards] = (uint8_t *) &shards[0];

        // GCC doesn't figure out that std::copy_n() can be replaced with memcpy() here
        // and ends up compiling a horribly slow element-by-element copy loop, so we
        // help it by using memcpy()/memset() directly.
        auto copy_len = std::min<size_t>(blocksize, std::end(payload) - next);
        std::memcpy(shards_p[aligned_data_shards], next, copy_len);
        if (copy_len < blocksize) {
          // Zero any additional space after the end of the payload
          std::memset(shards_p[aligned_data_shards] + copy_len, 0, blocksize - copy_len);
        }
      }

      // Add a payload buffer describing the shard buffer
      payload_buffers.emplace_back(std::begin(shards), shards.size());

      if (fecpercentage != 0) {
        // Point into our allocated buffer for the parity shards
        for (auto x = 0; x < parity_shards; ++x) {
          shards_p[data_shards + x] = (uint8_t *) &shards[(parity_shard_offset + x) * blocksize];
        }

        // packets = parity_shards + data_shards
        rs_t rs {reed_solomon_new((int) data_shards, (int) parity_shards)};

        reed_solomon_encode(rs.get(), shards_p.begin(), (int) nr_shards, (int) blocksize);
      }

      return {
        data_shards,
        nr_shards,
        fecpercentage,
        blocksize,
        prefixsize,
        std::move(shards),
        util::buffer_t<char> {nr_shards * prefixsize},
        std::move(shards_p),
        std::move(payload_buffers),
      };
    }
  }  // namespace fec

  /**
   * @brief Combines two buffers and inserts new buffers at each slice boundary of the result.
   * @param insert_size The number of bytes to insert.
   * @param slice_size The number of bytes between insertions.
   * @param data1 The first data buffer.
   * @param data2 The second data buffer.
   *
   * @return Combined buffer with insert padding written at each slice boundary.
   */
  std::vector<uint8_t> concat_and_insert(uint64_t insert_size, uint64_t slice_size, const std::string_view &data1, const std::string_view &data2) {
    auto data_size = data1.size() + data2.size();
    auto pad = data_size % slice_size != 0;
    auto elements = data_size / slice_size + (pad ? 1 : 0);

    std::vector<uint8_t> result;
    result.resize(elements * insert_size + data_size);

    auto next = std::begin(data1);
    auto end = std::end(data1);
    for (auto x = 0; x < elements; ++x) {
      void *p = &result[x * (insert_size + slice_size)];

      // For the last iteration, only copy to the end of the data
      if (x == elements - 1) {
        slice_size = data_size - (x * slice_size);
      }

      // Test if this slice will extend into the next buffer
      if (next + slice_size > end) {
        // Copy the first portion from the first buffer
        auto copy_len = end - next;
        std::copy(next, end, (char *) p + insert_size);

        // Copy the remaining portion from the second buffer
        next = std::begin(data2);
        end = std::end(data2);
        std::copy(next, next + (slice_size - copy_len), (char *) p + copy_len + insert_size);
        next += slice_size - copy_len;
      } else {
        std::copy(next, next + slice_size, (char *) p + insert_size);
        next += slice_size;
      }
    }

    return result;
  }

  /**
   * @brief Replace a byte sequence in an encoded packet.
   *
   * @param original Original text value used when reporting a parsing failure.
   * @param old Byte sequence to replace in encoded packets.
   * @param _new Replacement byte sequence inserted into encoded packets.
   * @return Copy of the original buffer with each matching byte sequence replaced.
   */
  std::vector<uint8_t> replace(const std::string_view &original, const std::string_view &old, const std::string_view &_new) {
    std::vector<uint8_t> replaced;
    replaced.reserve(original.size() + _new.size() - old.size());

    auto begin = std::begin(original);
    auto end = std::end(original);
    auto next = std::search(begin, end, std::begin(old), std::end(old));

    std::copy(begin, next, std::back_inserter(replaced));
    if (next != end) {
      std::ranges::copy(_new, std::back_inserter(replaced));
      std::copy(next + old.size(), end, std::back_inserter(replaced));
    }

    return replaced;
  }

  /**
   * @brief Pass gamepad feedback data back to the client.
   * @param session The session object.
   * @param msg The message to pass.
   * @return 0 on success.
   */
  int send_feedback_msg(session_t *session, platf::gamepad_feedback_msg_t &msg) {
    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send gamepad feedback data, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    std::string payload;
    if (msg.type == platf::gamepad_feedback_e::rumble) {
      control_rumble_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble;

      plaintext.useless = 0xC0FFEE;
      plaintext.id = util::endian::little(msg.id);
      plaintext.lowfreq = util::endian::little(data.lowfreq);
      plaintext.highfreq = util::endian::little(data.highfreq);

      BOOST_LOG(verbose) << "Rumble: "sv << msg.id << " :: "sv << util::hex(data.lowfreq).to_string_view() << " :: "sv << util::hex(data.highfreq).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::rumble_triggers) {
      control_rumble_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_RUMBLE_TRIGGER_DATA];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rumble_triggers;

      plaintext.id = util::endian::little(msg.id);
      plaintext.left = util::endian::little(data.left_trigger);
      plaintext.right = util::endian::little(data.right_trigger);

      BOOST_LOG(verbose) << "Rumble triggers: "sv << msg.id << " :: "sv << util::hex(data.left_trigger).to_string_view() << " :: "sv << util::hex(data.right_trigger).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_motion_event_state) {
      control_set_motion_event_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_MOTION_EVENT];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.motion_event_state;

      plaintext.id = util::endian::little(msg.id);
      plaintext.reportrate = util::endian::little(data.report_rate);
      plaintext.type = data.motion_type;

      BOOST_LOG(verbose) << "Motion event state: "sv << msg.id << " :: "sv << util::hex(data.report_rate).to_string_view() << " :: "sv << util::hex(data.motion_type).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_rgb_led) {
      control_set_rgb_led_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_RGB_LED];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.rgb_led;

      plaintext.id = util::endian::little(msg.id);
      plaintext.r = data.r;
      plaintext.g = data.g;
      plaintext.b = data.b;

      BOOST_LOG(verbose) << "RGB: "sv << msg.id << " :: "sv << util::hex(data.r).to_string_view() << util::hex(data.g).to_string_view() << util::hex(data.b).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_player_leds) {
      control_set_player_leds_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_PLAYER_LEDS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      auto &data = msg.data.player_leds;

      plaintext.id = util::endian::little(msg.id);
      plaintext.solid = data.solid;
      plaintext.flashing = data.flashing;

      BOOST_LOG(verbose) << "Player LEDs: "sv << msg.id << " :: solid "sv << util::hex(data.solid).to_string_view() << " :: flashing "sv << util::hex(data.flashing).to_string_view();
      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else if (msg.type == platf::gamepad_feedback_e::set_adaptive_triggers) {
      control_adaptive_triggers_t plaintext;
      plaintext.header.type = packetTypes[IDX_SET_ADAPTIVE_TRIGGERS];
      plaintext.header.payloadLength = sizeof(plaintext) - sizeof(control_header_v2);

      plaintext.id = util::endian::little(msg.id);
      plaintext.event_flags = msg.data.adaptive_triggers.event_flags;
      plaintext.type_left = msg.data.adaptive_triggers.type_left;
      std::ranges::copy(msg.data.adaptive_triggers.left, plaintext.left.begin());
      plaintext.type_right = msg.data.adaptive_triggers.type_right;
      std::ranges::copy(msg.data.adaptive_triggers.right, plaintext.right.begin());

      std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
        encrypted_payload;

      payload = encode_control(session, util::view(plaintext), encrypted_payload);
    } else {
      BOOST_LOG(error) << "Unknown gamepad feedback message type"sv;
      return -1;
    }

    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send gamepad feedback to ["sv << addr << ':' << port << ']';

      return -1;
    }

    return 0;
  }

  /**
   * @brief Send the selected HDR mode to the connected client over the control channel.
   *
   * @param session Active streaming or pairing session for the request.
   * @param hdr_info HDR info.
   * @return 0 when the control message is queued; nonzero when no control peer is ready.
   */
  int send_hdr_mode(session_t *session, std::uint8_t index, video::hdr_info_t hdr_info) {
    if (!session->control.peer) {
      BOOST_LOG(warning) << "Couldn't send HDR mode, still waiting for PING from Moonlight"sv;
      // Still waiting for PING from Moonlight
      return -1;
    }

    control_hdr_mode_t plaintext {};
    plaintext.header.type = packetTypes[IDX_HDR_MODE];
    plaintext.header.payloadLength = sizeof(control_hdr_mode_t) - sizeof(control_header_v2);

    plaintext.enabled = hdr_info->enabled;
    plaintext.metadata = hdr_info->metadata;

    std::array<char, sizeof(plaintext) + 4> wrapped {};
    auto message = util::view(plaintext);
    if (!session->config.tracks.empty()) {
      control_header_v2 header {util::endian::little(video_control), util::endian::little<std::uint16_t>(sizeof(plaintext))};
      std::memcpy(wrapped.data(), &header, sizeof(header));
      wrapped[4] = static_cast<char>(index);
      const auto type = util::endian::little(plaintext.header.type);
      std::memcpy(wrapped.data() + 6, &type, sizeof(type));
      std::memcpy(wrapped.data() + 8, plaintext.header.payload(), plaintext.header.payloadLength);
      message = std::string_view {wrapped.data(), wrapped.size()};
    }
    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(wrapped)) + crypto::cipher::tag_size>
      encrypted_payload;
    auto payload = encode_control(session, message, encrypted_payload);
    if (session->broadcast_ref->control_server.send(payload, session->control.peer)) {
      TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
      BOOST_LOG(warning) << "Couldn't send HDR mode to ["sv << addr << ':' << port << ']';

      return -1;
    }

    BOOST_LOG(debug) << "Sent HDR mode: " << hdr_info->enabled;
    return 0;
  }

  /**
   * @brief Run the broadcast control-channel worker thread.
   *
   * @param server RTSP server instance handling the request.
   */
  void controlBroadcastThread(control_server_t *server) {
    server->map(packetTypes[IDX_PERIODIC_PING], [](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_PERIODIC_PING]"sv;
    });

    server->map(packetTypes[IDX_START_A], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_A]"sv;
    });

    server->map(packetTypes[IDX_START_B], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_START_B]"sv;
    });

    server->map(packetTypes[IDX_LOSS_STATS], [&](session_t *session, const std::string_view &payload) {
      auto stats = (int32_t *) payload.data();
      auto count = stats[0];
      std::chrono::milliseconds t {stats[1]};

      auto lastGoodFrame = stats[3];

      BOOST_LOG(verbose)
        << "type [IDX_LOSS_STATS]"sv << std::endl
        << "---begin stats---" << std::endl
        << "loss count since last report [" << count << ']' << std::endl
        << "time in milli since last report [" << t.count() << ']' << std::endl
        << "last good frame [" << lastGoodFrame << ']' << std::endl
        << "---end stats---";
    });

    server->map(packetTypes[IDX_REQUEST_IDR_FRAME], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_REQUEST_IDR_FRAME]"sv;

      session->videos.front()->idr_events->raise(true);
    });

    server->map(packetTypes[IDX_INVALIDATE_REF_FRAMES], [&](session_t *session, const std::string_view &payload) {
      auto frames = (std::int64_t *) payload.data();
      auto firstFrame = frames[0];
      auto lastFrame = frames[1];

      BOOST_LOG(debug)
        << "type [IDX_INVALIDATE_REF_FRAMES]"sv << std::endl
        << "firstFrame [" << firstFrame << ']' << std::endl
        << "lastFrame [" << lastFrame << ']';

      session->videos.front()->invalidate_ref_frames_events->raise(std::make_pair(firstFrame, lastFrame));
    });

    server->map(packetTypes[IDX_INPUT_DATA], [&](session_t *session, const std::string_view &payload) {
      BOOST_LOG(debug) << "type [IDX_INPUT_DATA]"sv;

      auto tagged_cipher_length = util::endian::big(*(int32_t *) payload.data());
      std::string_view tagged_cipher {payload.data() + sizeof(tagged_cipher_length), (size_t) tagged_cipher_length};

      std::vector<uint8_t> plaintext;

      auto &cipher = session->control.cipher;
      auto &iv = session->control.legacy_input_enc_iv;
      if (cipher.decrypt(tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      if (tagged_cipher_length >= 16 + iv.size()) {
        std::copy(payload.end() - 16, payload.end(), std::begin(iv));
      }

      if (session->config.tracks.empty()) {
        input::passthrough(session->input, std::move(plaintext), session->mail);
      } else {
        input::passthrough_multivideo(session->input, std::move(plaintext), session->mail, {});
      }
    });

    server->map(packetTypes[IDX_ENCRYPTED], [server](session_t *session, const std::string_view &payload) {
      BOOST_LOG(verbose) << "type [IDX_ENCRYPTED]"sv;

      auto header = (control_encrypted_p) (payload.data() - 2);

      auto length = util::endian::little(header->length);
      auto seq = util::endian::little(header->seq);

      if (length < (16 + 4 + 4)) {
        BOOST_LOG(warning) << "Control: Runt packet"sv;
        return;
      }

      auto tagged_cipher_length = length - 4;
      std::string_view tagged_cipher {(char *) header->payload(), (size_t) tagged_cipher_length};

      auto &cipher = session->control.cipher;
      auto &iv = session->control.incoming_iv;
      if (session->config.encryptionFlagsEnabled & SS_ENC_CONTROL_V2) {
        // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
        // Section 8.2.1. The sequence number is our "invocation" field and the 'CC' in the
        // high bytes is the "fixed" field. Because each client provides their own unique
        // key, our values in the fixed field need only uniquely identify each independent
        // use of the client's key with AES-GCM in our code.
        //
        // The sequence number is 32 bits long which allows for 2^32 control stream messages
        // to be received from each client before the IV repeats.
        iv.resize(12);
        std::copy_n((uint8_t *) &seq, sizeof(seq), std::begin(iv));
        iv[10] = 'C';  // Client originated
        iv[11] = 'C';  // Control stream
      } else {
        // Nvidia's old style encryption uses a 16-byte IV
        iv.resize(16);

        iv[0] = (std::uint8_t) seq;
      }

      std::vector<uint8_t> plaintext;
      if (cipher.decrypt(tagged_cipher, plaintext, &iv)) {
        // something went wrong :(

        BOOST_LOG(error) << "Failed to verify tag"sv;

        session::stop(*session);
        return;
      }

      if (plaintext.size() < sizeof(control_header_v2)) {
        return;
      }
      control_header_v2 inner;
      std::memcpy(&inner, plaintext.data(), sizeof(inner));
      const auto type = util::endian::little(inner.type);
      if (type == video_control && util::endian::little(inner.payloadLength) != plaintext.size() - sizeof(inner)) {
        return;
      }
      std::string_view next_payload {(char *) plaintext.data() + 4, plaintext.size() - 4};

      if (type == packetTypes[IDX_ENCRYPTED]) {
        BOOST_LOG(error) << "Bad packet type [IDX_ENCRYPTED] found"sv;
        session::stop(*session);
        return;
      }

      // IDX_INPUT_DATA callback will attempt to decrypt unencrypted data, therefore we need pass it directly
      if (type == packetTypes[IDX_INPUT_DATA]) {
        plaintext.erase(std::begin(plaintext), std::begin(plaintext) + 4);
        if (session->config.tracks.empty()) {
          input::passthrough(session->input, std::move(plaintext), session->mail);
        } else {
          input::passthrough_multivideo(session->input, std::move(plaintext), session->mail, {});
        }
      } else {
        server->call(type, session, next_payload, true);
      }
    });

    // This thread handles latency-sensitive control messages
    platf::set_thread_name("stream::controlBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    // Check for both the full shutdown event and the shutdown event for this
    // broadcast to ensure we can inform connected clients of our graceful
    // termination when we shut down.
    auto shutdown_event = mail::man->event<bool>(mail::shutdown);
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    while (!shutdown_event->peek() && !broadcast_shutdown_event->peek()) {
      bool has_session_awaiting_peer = false;

      {
        auto lg = server->_sessions.lock();

        auto now = std::chrono::steady_clock::now();

        KITTY_WHILE_LOOP(auto pos = std::begin(*server->_sessions), pos != std::end(*server->_sessions), {
          // Don't perform additional session processing if we're shutting down
          if (shutdown_event->peek() || broadcast_shutdown_event->peek()) {
            break;
          }

          auto session = *pos;

          if (now > session->pingTimeout) {
            auto address = session->control.peer ? platf::from_sockaddr((sockaddr *) &session->control.peer->address.address) : session->control.expected_peer_address;
            BOOST_LOG(info) << address << ": Ping Timeout"sv;
            session::stop(*session);
          }

          if (session->state.load(std::memory_order_acquire) == session::state_e::STOPPING) {
            pos = server->_sessions->erase(pos);

            if (session->control.peer) {
              {
                auto ptslg = server->_peer_to_session.lock();
                server->_peer_to_session->erase(session->control.peer);
              }

              enet_peer_disconnect_now(session->control.peer, 0);
            }

            session->controlEnd.raise(true);
            continue;
          }

          // Remember if we have a session that's waiting for a peer to connect to the
          // control stream. This ensures the clients are properly notified even when
          // the app terminates before they finish connecting.
          if (!session->control.peer) {
            has_session_awaiting_peer = true;
          } else {
            auto &feedback_queue = session->control.feedback_queue;
            while (feedback_queue->peek()) {
              auto feedback_msg = feedback_queue->pop();

              send_feedback_msg(session, *feedback_msg);
            }

            for (size_t index = 0; index < session->videos.size(); ++index) {
              auto &hdr_queue = session->videos[index]->hdr_queue;
              if (auto hdr_info = hdr_queue->try_pop()) {
                send_hdr_mode(session, static_cast<std::uint8_t>(index), std::move(hdr_info));
              }
            }
          }

          ++pos;
        })
      }

      // Don't break until any pending sessions either expire or connect
      if (proc::proc.running() == 0 && !has_session_awaiting_peer) {
        BOOST_LOG(info) << "Process terminated"sv;
        break;
      }

      server->iterate(150ms);
    }

    // Let all remaining connections know the server is shutting down
    // reason: graceful termination
    std::uint32_t reason = 0x80030023;

    control_terminate_t plaintext;
    plaintext.header.type = packetTypes[IDX_TERMINATION];
    plaintext.header.payloadLength = sizeof(plaintext.ec);
    plaintext.ec = util::endian::big<uint32_t>(reason);

    std::array<std::uint8_t, sizeof(control_encrypted_t) + crypto::cipher::round_to_pkcs7_padded(sizeof(plaintext)) + crypto::cipher::tag_size>
      encrypted_payload;

    auto lg = server->_sessions.lock();
    for (auto pos = std::begin(*server->_sessions); pos != std::end(*server->_sessions); ++pos) {
      auto session = *pos;

      // We may not have gotten far enough to have an ENet connection yet
      if (session->control.peer) {
        auto payload = encode_control(session, util::view(plaintext), encrypted_payload);

        if (server->send(payload, session->control.peer)) {
          TUPLE_2D(port, addr, platf::from_sockaddr_ex((sockaddr *) &session->control.peer->address.address));
          BOOST_LOG(warning) << "Couldn't send termination code to ["sv << addr << ':' << port << ']';
        }
      }

      session->stop_workers();
      session->controlEnd.raise(true);
    }

    server->flush();
  }

  /**
   * @brief Receive thread data.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void recvThread(broadcast_ctx_t &ctx) {
    std::map<av_session_id_t, message_queue_t> peer_to_video_session;
    std::map<av_session_id_t, message_queue_t> peer_to_audio_session;

    auto &video_sock = ctx.primary->socket;
    auto &audio_sock = *ctx.audio_sock;

    auto &message_queue_queue = ctx.message_queue_queue;
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    auto &io = ctx.primary->io;
    if (io.stopped()) {
      io.restart();
    }

    // Pending audio and video receives must not write into the same endpoint.
    std::array<udp::endpoint, 2> peers;

    std::array<std::array<char, 2048>, 2> buf;
    std::array<std::function<void(const boost::system::error_code, size_t)>, 2> recv_func;

    platf::set_thread_name("stream::recv");

    auto populate_peer_to_session = [&]() {
      while (message_queue_queue->peek()) {
        auto message_queue_opt = message_queue_queue->pop();
        TUPLE_3D_REF(socket_type, session_id, message_queue, *message_queue_opt);

        switch (socket_type) {
          case socket_e::video:
            if (message_queue) {
              peer_to_video_session.try_emplace(session_id, message_queue);
            } else {
              peer_to_video_session.erase(session_id);
            }
            break;
          case socket_e::audio:
            if (message_queue) {
              peer_to_audio_session.try_emplace(session_id, message_queue);
            } else {
              peer_to_audio_session.erase(session_id);
            }
            break;
        }
      }
    };

    auto recv_func_init = [&](udp::socket &sock, int buf_elem, std::map<av_session_id_t, message_queue_t> &peer_to_session) {
      recv_func[buf_elem] = [&, buf_elem](const boost::system::error_code &ec, size_t bytes) {
        if (broadcast_shutdown_event->peek()) {
          return;
        }
        auto &peer = peers[buf_elem];
        auto fg = util::fail_guard([&sock, &buf, &peer, &recv_func, &buf_elem]() {
          sock.async_receive_from(asio::buffer(buf[buf_elem]), peer, 0, recv_func[buf_elem]);
        });

        auto type_str = buf_elem ? "AUDIO"sv : "VIDEO"sv;
        BOOST_LOG(verbose) << "Recv: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;

        populate_peer_to_session();

        // No data, yet no error
        if (ec == boost::system::errc::connection_refused || ec == boost::system::errc::connection_reset) {
          return;
        }

        if (ec || !bytes) {
          BOOST_LOG(error) << "Couldn't receive data from udp socket: "sv << ec.message();
          return;
        }

        if (!buf_elem && ctx.primary->dispatch(buf[buf_elem].data(), bytes, peer)) {
          return;
        }
        if (bytes == 4) {
          // For legacy PING packets, find the matching session by address.
          auto it = peer_to_session.find(peer.address());
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        } else if (bytes >= sizeof(SS_PING)) {
          auto ping = (PSS_PING) buf[buf_elem].data();

          // For new PING packets that include a client identifier, search by payload.
          auto it = peer_to_session.find(std::string {ping->payload, sizeof(ping->payload)});
          if (it != std::end(peer_to_session)) {
            BOOST_LOG(debug) << "RAISE: "sv << peer.address().to_string() << ':' << peer.port() << " :: " << type_str;
            it->second->raise(peer, std::string {buf[buf_elem].data(), bytes});
          }
        }
      };
    };

    recv_func_init(video_sock, 0, peer_to_video_session);
    recv_func_init(audio_sock, 1, peer_to_audio_session);

    video_sock.async_receive_from(asio::buffer(buf[0]), peers[0], 0, recv_func[0]);
    audio_sock.async_receive_from(asio::buffer(buf[1]), peers[1], 0, recv_func[1]);

    while (!broadcast_shutdown_event->peek()) {
      io.run();
    }

    // A pending SETUP may retain this listener. Drain callbacks before their buffers leave scope.
    boost::system::error_code ignored;
    video_sock.cancel(ignored);
    audio_sock.cancel(ignored);
    io.restart();
    io.run();
  }

#ifdef SUNSHINE_TESTS
  /** @brief Exercise encrypted control dispatch without creating capture workers. */
  bool test_video_control_routes() {
    session_t session {};
    session.config.tracks.resize(2);
    session.config.controlProtocolType = 13;
    for (int i = 0; i < 2; ++i) {
      auto channel = std::make_shared<video_channel_t>();
      channel->mail = std::make_shared<safe::mail_raw_t>();
      channel->idr_events = channel->mail->event<bool>(mail::idr);
      channel->invalidate_ref_frames_events = channel->mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
      session.videos.push_back(channel);
    }
    control_server_t server;
    const auto request = "\x01\x00\x02\x03\x00\x00"sv;
    server.call(video_control, &session, request, false);
    for (auto invalid : {request.substr(0, 3), request.substr(0, 5), "\x02\x00\x02\x03\x00\x00"sv, "\x01\x01\x02\x03\x00\x00"sv, "\x01\x00\x00\x56\x00\x00"sv}) {
      server.call(video_control, &session, invalid, true);
    }
    auto &first = *session.videos.front();
    auto &second = *session.videos.back();
    if (first.idr_events->peek() || second.idr_events->peek()) {
      return false;
    }
    server.call(video_control, &session, request, true);
    SS_RFI_REQUEST frames {};
    frames.firstFrameIndex = util::endian::little<std::uint32_t>(7);
    frames.lastFrameIndex = util::endian::little<std::uint32_t>(11);
    auto rfi = "\x00\x00\x01\x03"s;
    rfi.append(util::view(frames));
    server.call(video_control, &session, rfi, true);
    const auto range = first.invalidate_ref_frames_events->try_pop();
    return !first.idr_events->peek() && second.idr_events->peek() && range && range->first == 7 &&
           range->second == 11 && !second.invalidate_ref_frames_events->peek();
  }

  /** @brief Check token isolation, one-shot delivery and UDP reply ports over loopback. */
  bool test_video_ping_routes() {
    const auto host = asio::ip::address_v4::loopback();
    asio::io_context io;
    udp::socket client {io, udp::endpoint {host, 0}};
    udp::socket other {io, udp::endpoint {host, 0}};
    video_listener_t a, b;
    const std::string first = "0123456789ABCDEF";
    const std::string second = "FEDCBA9876543210";
    const auto packet = first + std::string(4, '\0');
    auto one = std::make_shared<safe::event_t<udp::endpoint>>();
    auto two = std::make_shared<safe::event_t<udp::endpoint>>();
    a.socket = udp::socket {a.io, udp::endpoint {host, 0}};
    b.socket = udp::socket {b.io, udp::endpoint {host, 0}};
    a.expect(first, one, true);
    b.expect(second, two, true);
    other.send_to(asio::buffer(packet), b.socket.local_endpoint());
    other.send_to(asio::buffer("PING", 4), a.socket.local_endpoint());
    other.send_to(asio::buffer(packet + "x"), a.socket.local_endpoint());
    client.send_to(asio::buffer(packet), a.socket.local_endpoint());
    client.send_to(asio::buffer(second + std::string(4, '\0')), b.socket.local_endpoint());
    if (one->pop(1s) != client.local_endpoint() || two->pop(1s) != client.local_endpoint() || a.dispatch(packet.data(), packet.size(), other.local_endpoint())) {
      return false;
    }
    a.expect(first, one, true);
    a.cancel(first);
    if (a.dispatch(packet.data(), packet.size(), other.local_endpoint())) {
      return false;
    }
    for (auto *listener : {&a, &b}) {
      listener->socket.send_to(asio::buffer("RTP", 3), client.local_endpoint());
      udp::endpoint source;
      std::array<char, 3> reply {};
      client.non_blocking(true);
      boost::system::error_code ec;
      const auto deadline = std::chrono::steady_clock::now() + 1s;
      do {
        client.receive_from(asio::buffer(reply), source, 0, ec);
      } while (ec == asio::error::would_block && std::chrono::steady_clock::now() < deadline);
      if (ec || source != listener->socket.local_endpoint()) {
        return false;
      }
    }
    return true;
  }

  /**
   * @brief Exercise one round of concurrent loopback audio and video receives.
   * @param listener Video listener retained by a second launch.
   * @param session_id_pings Use session-ID pings instead of legacy address-based pings.
   * @return True when every ping retains its sending channel's endpoint and payload.
   */
  static bool test_receive_ping_round(const std::shared_ptr<video_listener_t> &listener, bool session_id_pings) {
    broadcast_ctx_t ctx;
    const auto loopback = asio::ip::address_v4::loopback();
    ctx.primary = listener;
    ctx.audio_sock.emplace(ctx.primary->io, udp::endpoint {loopback, 0});
    ctx.message_queue_queue = std::make_shared<message_queue_queue_t::element_type>(4);

    udp::socket video_sender {ctx.primary->io, udp::endpoint {loopback, 0}};
    udp::socket audio_sender {ctx.primary->io, udp::endpoint {loopback, 0}};
    const std::array expected {video_sender.local_endpoint(), audio_sender.local_endpoint()};
    const std::string token {"abcdefghijklmnop"};
    const auto packet = session_id_pings ? token + std::string(4, '\0') : "PING"s;
    std::array<message_queue_t, 2> queues;
    for (std::size_t channel = 0; channel < queues.size(); ++channel) {
      queues[channel] = std::make_shared<message_queue_t::element_type>(4);
      const auto id = session_id_pings ? av_session_id_t {token} : av_session_id_t {asio::ip::address {loopback}};
      ctx.message_queue_queue->raise(static_cast<socket_e>(channel), id, queues[channel]);
    }

    // Queued packets exercise both initial receives and callback rearming before the next handler runs.
    for (int packet_index = 0; packet_index < 2; ++packet_index) {
      video_sender.send_to(asio::buffer(packet), ctx.primary->socket.local_endpoint());
      audio_sender.send_to(asio::buffer(packet), ctx.audio_sock->local_endpoint());
    }

    auto shutdown = mail::man->event<bool>(mail::broadcast_shutdown);
    shutdown->reset();
    auto reset_shutdown = util::fail_guard([&shutdown]() {
      shutdown->reset();
    });
    bool matched = true;
    std::jthread observer {[&]() {
      for (std::size_t channel = 0; channel < queues.size(); ++channel) {
        for (int packet_index = 0; packet_index < 2; ++packet_index) {
          auto received = queues[channel]->pop(1s);
          if (!received || received->first != expected[channel] || received->second != packet) {
            matched = false;
          }
        }
      }
      shutdown->raise(true);
      ctx.primary->io.stop();
    }};
    recvThread(ctx);
    observer.join();
    return matched;
  }

  /**
   * @brief Reuse one bound listener across consecutive receive workers.
   * @param session_id_pings Use token-based rather than address-based PING routing.
   * @return True if each worker received only its own audio and video messages.
   */
  bool test_receive_ping_endpoints(bool session_id_pings) {
    auto listener = std::make_shared<video_listener_t>();
    listener->socket.open(udp::v4());
    listener->socket.bind(udp::endpoint {asio::ip::address_v4::loopback(), 0});
    return test_receive_ping_round(listener, session_id_pings) && test_receive_ping_round(listener, session_id_pings);
  }

  /**
   * @brief Accept a loopback ENet client on a test control server and read the retry timeout it configured.
   *
   * Registers one session with session-ID matching, binds the control server to an ephemeral loopback port and
   * services a local ENet client with the matching connect data until `control_server_t::iterate()` accepts it.
   *
   * @return Minimum and maximum ENet retry timeout of the accepted server peer in milliseconds, or `std::nullopt`
   *         when no peer was accepted within two seconds.
   */
  std::optional<std::pair<std::uint32_t, std::uint32_t>> test_accepted_peer_timeout() {
    constexpr std::uint32_t connect_data = 0x5E551D01;

    auto session = std::make_unique<session_t>();
    session->config.mlFeatureFlags = ML_FF_SESSION_ID_V1;
    session->control.connect_data = connect_data;

    control_server_t server;
    if (server.bind(net::af_e::IPV4, 0)) {
      return std::nullopt;
    }
    {
      auto lg = server._sessions.lock();
      server._sessions->push_back(session.get());
    }

    net::host_t client {enet_host_create(AF_INET, nullptr, 1, 1, 0, 0)};
    if (!client) {
      return std::nullopt;
    }
    // Keep the bound IPv4 address and port and replace only the wildcard host with loopback.
    ENetAddress address = server._host->address;
    reinterpret_cast<sockaddr_in *>(&address.address)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!enet_host_connect(client.get(), &address, 1, connect_data)) {
      return std::nullopt;
    }

    std::optional<std::pair<std::uint32_t, std::uint32_t>> timeout;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!timeout && std::chrono::steady_clock::now() < deadline) {
      ENetEvent event;
      enet_host_service(client.get(), &event, 10);
      server.iterate(10ms);
      if (session->control.peer) {
        timeout = std::pair {session->control.peer->timeoutMinimum, session->control.peer->timeoutMaximum};
      }
    }

    auto lg = server._peer_to_session.lock();
    server._peer_to_session->clear();
    return timeout;
  }
#endif

  /**
   * @brief Run the broadcast video sender thread.
   */
  void videoBroadcastThread(safe::mail_t source, video_pacer_t *pacer) {
    auto shutdown_event = source->event<bool>(pacer ? mail::shutdown : mail::broadcast_shutdown);
    auto packets = source->queue<video::packet_t>(mail::video_packets);
    auto video_epoch = std::chrono::steady_clock::now();

    // Video traffic is sent on this thread
    platf::set_thread_name("stream::videoBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    logging::min_max_avg_periodic_logger<double> frame_processing_latency_logger(debug, "Frame processing latency", "ms");

    logging::time_delta_periodic_logger frame_send_batch_latency_logger(debug, "Network: each send_batch() latency");
    logging::time_delta_periodic_logger frame_fec_latency_logger(debug, "Network: each FEC block latency");
    logging::time_delta_periodic_logger frame_network_latency_logger(debug, "Network: frame's overall network latency");

    crypto::aes_t iv(12);

    auto timer = platf::create_high_precision_timer();
    if (!timer || !*timer) {
      BOOST_LOG(error) << "Failed to create timer, aborting video broadcast thread";
      shutdown_event->raise(true);
      return;
    }

    auto ratecontrol_next_frame_start = std::chrono::steady_clock::now();

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      frame_network_latency_logger.first_point_now();

      auto channel = packet->channel_data.lock();
      if (!channel || channel->shutdown_event->peek()) {
        continue;
      }
      auto &sock = channel->listener->socket;
      asio::ip::address local_address;
      {
        auto lock = channel->localAddress.lock();
        local_address = *channel->localAddress;
      }
      auto lowseq = channel->lowseq;

      std::string_view payload {(char *) packet->data(), packet->data_size()};
      std::vector<uint8_t> payload_with_replacements;

      // Apply replacements on the packet payload before performing any other operations.
      // We need to know the final frame size to calculate the last packet size, and we
      // must avoid matching replacements against the frame header or any other non-video
      // part of the payload.
      if (packet->is_idr() && packet->replacements) {
        for (auto &replacement : *packet->replacements) {
          auto frame_old = replacement.old;
          auto frame_new = replacement._new;

          payload_with_replacements = replace(payload, frame_old, frame_new);
          payload = {(char *) payload_with_replacements.data(), payload_with_replacements.size()};
        }
      }

      video_short_frame_header_t frame_header = {};
      frame_header.headerType = 0x01;  // Short header type
      frame_header.frameType = packet->is_idr()                     ? 2 :
                               packet->after_ref_frame_invalidation ? 5 :
                                                                      1;
      frame_header.lastPayloadLen = (payload.size() + sizeof(frame_header)) % (channel->packetsize - sizeof(NV_VIDEO_PACKET));
      if (frame_header.lastPayloadLen == 0) {
        frame_header.lastPayloadLen = channel->packetsize - sizeof(NV_VIDEO_PACKET);
      }

      if (packet->frame_timestamp) {
        auto duration_to_latency = [](const std::chrono::steady_clock::duration &duration) {
          const auto duration_us = std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
          return (uint16_t) std::clamp<decltype(duration_us)>((duration_us + 50) / 100, 0, std::numeric_limits<uint16_t>::max());
        };

        uint16_t latency = duration_to_latency(std::chrono::steady_clock::now() - *packet->frame_timestamp);
        frame_header.frame_processing_latency = latency;
        frame_processing_latency_logger.collect_and_log(latency / 10.);
      } else {
        frame_header.frame_processing_latency = 0;
      }

      auto fecPercentage = config::stream.fec_percentage;

      // Insert space for packet headers
      auto blocksize = channel->packetsize + MAX_RTP_HEADER_SIZE;
      auto payload_blocksize = blocksize - sizeof(video_packet_raw_t);
      auto payload_new = concat_and_insert(sizeof(video_packet_raw_t), payload_blocksize, std::string_view {(char *) &frame_header, sizeof(frame_header)}, payload);

      payload = std::string_view {(char *) payload_new.data(), payload_new.size()};

      // There are 2 bits for FEC block count for a maximum of 4 FEC blocks
      constexpr auto MAX_FEC_BLOCKS = 4;

      auto max_data_shards_per_fec_block = fec::max_data_shards(fecPercentage);

      // Compute the number of FEC blocks needed for this frame using the block size and max shards
      auto max_data_per_fec_block = max_data_shards_per_fec_block * blocksize;
      auto fec_blocks_needed = (payload.size() + (max_data_per_fec_block - 1)) / max_data_per_fec_block;

      // If the number of FEC blocks needed exceeds the protocol limit, turn off FEC for this frame.
      // For normal FEC percentages, this should only happen for enormous frames (over 800 packets at 20%).
      if (fec_blocks_needed > MAX_FEC_BLOCKS) {
        BOOST_LOG(warning) << "Skipping FEC for abnormally large encoded frame (needed "sv << fec_blocks_needed << " FEC blocks)"sv;
        fecPercentage = 0;
        fec_blocks_needed = MAX_FEC_BLOCKS;
      }

      std::array<std::string_view, MAX_FEC_BLOCKS> fec_blocks;
      auto fec_blocks_begin = std::begin(fec_blocks);
      auto fec_blocks_end = std::begin(fec_blocks) + fec_blocks_needed;

      BOOST_LOG(verbose) << "Generating "sv << fec_blocks_needed << " FEC blocks"sv;

      // Align individual FEC blocks to blocksize
      auto unaligned_size = payload.size() / fec_blocks_needed;
      auto aligned_size = ((unaligned_size + (blocksize - 1)) / blocksize) * blocksize;

      // If we exceed the 10-bit FEC packet index (which means our frame exceeded 4096 packets),
      // the frame will be unrecoverable. Log an error for this case.
      if (aligned_size / blocksize >= 1024) {
        BOOST_LOG(error) << "Encoder produced a frame too large to send! Is the encoder broken? (needed "sv << (aligned_size / blocksize) << " packets)"sv;
      }

      // Split the data into aligned FEC blocks
      for (int x = 0; x < fec_blocks_needed; ++x) {
        if (x == fec_blocks_needed - 1) {
          // The last block must extend to the end of the payload
          fec_blocks[x] = payload.substr(x * aligned_size);
        } else {
          // Earlier blocks just extend to the next block offset
          fec_blocks[x] = payload.substr(x * aligned_size, aligned_size);
        }
      }

      try {
        // Use around 80% of 1Gbps          1Gbps            percent    ms     packet      byte
        size_t ratecontrol_packets_in_1ms = std::giga::num * 80 / 100 / 1000 / blocksize / 8;

        // Send less than 64K in a single batch.
        // On Windows, batches above 64K seem to bypass SO_SNDBUF regardless of its size,
        // appear in "Other I/O" and begin waiting for interrupts.
        // This gives inconsistent performance so we'd rather avoid it.
        size_t send_batch_size = 64 * 1024 / blocksize;
        // Also don't exceed 64 packets, which can happen when Moonlight requests
        // unusually small packet size.
        // Generic Segmentation Offload on Linux can't do more than 64.
        send_batch_size = std::min<size_t>(pacer ? 8 : 64, send_batch_size);

        // Don't ignore the last ratecontrol group of the previous frame
        auto ratecontrol_frame_start = std::max(ratecontrol_next_frame_start, std::chrono::steady_clock::now());

        size_t ratecontrol_frame_packets_sent = 0;
        size_t ratecontrol_group_packets_sent = 0;

        auto blockIndex = 0;
        std::for_each(fec_blocks_begin, fec_blocks_end, [&](std::string_view &current_payload) {
          auto payload_packets = (current_payload.size() + (blocksize - 1)) / blocksize;

          for (int x = 0; x < payload_packets; ++x) {
            auto *inspect = (video_packet_raw_t *) &current_payload[x * blocksize];

            inspect->packet.frameIndex = (uint32_t) packet->frame_index();
            inspect->packet.streamPacketIndex = ((uint32_t) lowseq + x) << 8;

            // Match multiFecFlags with Moonlight
            inspect->packet.multiFecFlags = 0x10;
            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);

            inspect->packet.flags = FLAG_CONTAINS_PIC_DATA;
            if (x == 0) {
              inspect->packet.flags |= FLAG_SOF;
            }
            if (x == payload_packets - 1) {
              inspect->packet.flags |= FLAG_EOF;
            }
          }

          frame_fec_latency_logger.first_point_now();
          // If video encryption is enabled, we allocate space for the encryption header before each shard
          auto shards = fec::encode(current_payload, blocksize, fecPercentage, channel->minRequiredFecPackets, channel->cipher ? sizeof(video_packet_enc_prefix_t) : 0);
          frame_fec_latency_logger.second_point_now_and_log();

          auto peer_address = channel->peer.address();
          auto batch_info = platf::batched_send_info_t {
            shards.headers.begin(),
            shards.prefixsize,
            shards.payload_buffers,
            shards.blocksize,
            0,
            0,
            (uintptr_t) sock.native_handle(),
            peer_address,
            channel->peer.port(),
            local_address,
          };

          size_t next_shard_to_send = 0;

          // RTP video timestamps use a 90 KHz clock and the frame_timestamp from when the frame was captured
          // When a timestamp isn't available (duplicate frames), the timestamp from rate control is used instead.
          bool frame_is_dupe = false;
          if (!packet->frame_timestamp) {
            packet->frame_timestamp = ratecontrol_next_frame_start;
            frame_is_dupe = true;
          }
          using rtp_tick = std::chrono::duration<uint32_t, std::ratio<1, 90000>>;
          uint32_t timestamp = std::chrono::round<rtp_tick>(*packet->frame_timestamp - video_epoch).count();

          // set FEC info now that we know for sure what our percentage will be for this frame
          for (auto x = 0; x < shards.size(); ++x) {
            auto *inspect = (video_packet_raw_t *) shards.data(x);

            inspect->packet.fecInfo =
              (uint32_t) (x << 12 |
                          shards.data_shards << 22 |
                          shards.percentage << 4);

            inspect->rtp.header = 0x80 | FLAG_EXTENSION;
            inspect->rtp.sequenceNumber = util::endian::big<uint16_t>(lowseq + x);
            inspect->rtp.timestamp = util::endian::big<uint32_t>(timestamp);

            inspect->packet.multiFecBlocks = (blockIndex << 4) | ((fec_blocks_needed - 1) << 6);
            inspect->packet.frameIndex = (uint32_t) packet->frame_index();

            // Encrypt this shard if video encryption is enabled
            if (channel->cipher) {
              // We use the deterministic IV construction algorithm specified in NIST SP 800-38D
              // Section 8.2.1. The sequence number is our "invocation" field and the 'V' in the
              // high bytes is the "fixed" field. Because each client provides their own unique
              // key, our values in the fixed field need only uniquely identify each independent
              // use of the client's key with AES-GCM in our code.
              //
              // The IV counter is 64 bits long which allows for 2^64 encrypted video packets
              // to be sent to each client before the IV repeats.
              const auto counter = channel->gcm_iv_counter->fetch_add(1, std::memory_order_relaxed);
              std::memcpy(std::data(iv), &counter, sizeof(counter));
              iv[11] = 'V';  // Video stream

              // Encrypt the target buffer in place
              auto *prefix = (video_packet_enc_prefix_t *) shards.prefix(x);
              prefix->frameNumber = (std::uint32_t) packet->frame_index();
              std::copy(std::begin(iv), std::end(iv), prefix->iv.begin());
              channel->cipher->encrypt(std::string_view {(char *) inspect, (size_t) blocksize}, prefix->tag.data(), (uint8_t *) inspect, &iv);
            }

            if (x - next_shard_to_send + 1 >= send_batch_size || x + 1 == shards.size()) {
              // Do pacing within the frame.
              // Also trigger pacing before the first send_batch() of the frame
              // to account for the last send_batch() of the previous frame.
              if (pacer) {
                if (shutdown_event->peek()) {
                  return;
                }
                const auto bytes = (x - next_shard_to_send + 1) * (shards.blocksize + shards.prefixsize);
                const auto due = pacer->reserve(bytes, std::chrono::steady_clock::now());
                const auto now = std::chrono::steady_clock::now();
                if (now < due) {
                  timer->sleep_for(due - now);
                }
              } else if (ratecontrol_group_packets_sent >= ratecontrol_packets_in_1ms || ratecontrol_frame_packets_sent == 0) {
                auto due = ratecontrol_frame_start +
                           std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                             ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

                auto now = std::chrono::steady_clock::now();
                if (now < due) {
                  timer->sleep_for(due - now);
                }

                ratecontrol_group_packets_sent = 0;
              }

              size_t current_batch_size = x - next_shard_to_send + 1;
              batch_info.block_offset = next_shard_to_send;
              batch_info.block_count = current_batch_size;

              frame_send_batch_latency_logger.first_point_now();
              // Use a batched send if it's supported on this platform
              if (!platf::send_batch(batch_info)) {
                // Batched send is not available, so send each packet individually
                BOOST_LOG(verbose) << "Falling back to unbatched send"sv;
                for (auto y = 0; y < current_batch_size; y++) {
                  auto send_info = platf::send_info_t {
                    shards.prefix(next_shard_to_send + y),
                    shards.prefixsize,
                    shards.data(next_shard_to_send + y),
                    shards.blocksize,
                    (uintptr_t) sock.native_handle(),
                    peer_address,
                    channel->peer.port(),
                    local_address,
                  };

                  platf::send(send_info);
                }
              }
              frame_send_batch_latency_logger.second_point_now_and_log();

              ratecontrol_group_packets_sent += current_batch_size;
              ratecontrol_frame_packets_sent += current_batch_size;
              next_shard_to_send = x + 1;
            }
          }

          // remember this in case the next frame comes immediately
          ratecontrol_next_frame_start = ratecontrol_frame_start +
                                         std::chrono::duration_cast<std::chrono::nanoseconds>(1ms) *
                                           ratecontrol_frame_packets_sent / ratecontrol_packets_in_1ms;

          frame_network_latency_logger.second_point_now_and_log();

          BOOST_LOG(verbose) << "Sent Frame seq ["sv << packet->frame_index() << "] pts ["sv << timestamp
                             << "] shards ["sv << shards.size() << "/"sv << shards.percentage << "%]"sv
                             << (frame_is_dupe ? " Dupe" : "")
                             << (packet->is_idr() ? " Key" : "")
                             << (packet->after_ref_frame_invalidation ? " RFI" : "");

          ++blockIndex;
          lowseq += shards.size();
        });

        channel->lowseq = lowseq;
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast video failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

#ifdef SUNSHINE_TESTS
  /** @brief Run two real packetizers with synthetic frames and verify their wire headers. */
  bool test_video_senders(bool encrypted) {
    const auto loopback = asio::ip::address_v4::loopback();
    asio::io_context io;
    udp::socket client {io, udp::endpoint {loopback, 0}};
    client.non_blocking(true);
    rtsp_stream::launch_session_t launch {};
    launch.iv.resize(16);
    launch.gcm_key.resize(16);
    config_t settings {};
    settings.packetsize = 1024;
    settings.encryptionFlagsEnabled = encrypted ? SS_ENC_VIDEO : 0;
    for (int i = 0; i < 2; ++i) {
      auto listener = std::make_shared<video_listener_t>();
      listener->socket = udp::socket {listener->io, udp::endpoint {loopback, 0}};
      settings.tracks.push_back({std::make_shared<video_setup_t>(i, listener, std::string(16, 'A' + i)), {}});
    }
    auto runtime = session::alloc(settings, launch);
    std::vector<std::jthread> senders;
    std::vector<safe::mail_raw_t::queue_t<video::packet_t>> queues;
    auto cleanup = util::fail_guard([&] {
      runtime->stop_workers();
      for (auto &queue : queues) {
        queue->stop();
      }
      senders.clear();
    });
    for (auto &channel : runtime->videos) {
      channel->peer = client.local_endpoint();
      *channel->localAddress = loopback;
      queues.push_back(channel->mail->queue<video::packet_t>(mail::video_packets));
      senders.emplace_back(videoBroadcastThread, channel->mail, &runtime->pacer);
    }
    for (int index = 0; index < 2; ++index) {
      auto frame = std::make_unique<video::packet_raw_generic>(std::vector<std::uint8_t>(100, 1), 10 + index, true);
      frame->channel_data = runtime->videos[index];
      queues[index]->raise(std::move(frame));
    }
    unsigned received = 0;
    std::set<std::array<std::uint8_t, 12>> ivs;
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (received != 3 && std::chrono::steady_clock::now() < deadline) {
      std::array<char, 2048> bytes {};
      udp::endpoint source;
      boost::system::error_code ec;
      auto size = client.receive_from(asio::buffer(bytes), source, 0, ec);
      if (ec == asio::error::would_block) {
        std::this_thread::sleep_for(1ms);
        continue;
      }
      if (ec || size < sizeof(video_packet_raw_t)) {
        return false;
      }
      const int index = source == runtime->videos[0]->listener->socket.local_endpoint() ? 0 : 1;
      if (source != runtime->videos[index]->listener->socket.local_endpoint()) {
        return false;
      }
      if (encrypted) {
        video_packet_enc_prefix_t prefix;
        std::memcpy(&prefix, bytes.data(), sizeof(prefix));
        if (prefix.frameNumber != 10 + index || !ivs.insert(prefix.iv).second) {
          return false;
        }
      } else {
        video_packet_raw_t header;
        std::memcpy(&header, bytes.data(), sizeof(header));
        if (!(received & (1u << index)) && (header.rtp.sequenceNumber != 0 || header.packet.frameIndex != 10 + index)) {
          return false;
        }
      }
      received |= 1u << index;
    }
    return received == 3;
  }
#endif

  /**
   * @brief Run the broadcast audio sender thread.
   *
   * @param sock Socket used to read or write the protocol message.
   */
  void audioBroadcastThread(udp::socket &sock) {
    auto shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);
    auto packets = mail::man->queue<audio::packet_t>(mail::audio_packets, audio::max_queued_packets);

    audio_packet_t audio_packet;
    fec::rs_t rs {reed_solomon_new(RTPA_DATA_SHARDS, RTPA_FEC_SHARDS)};
    crypto::aes_t iv(16);

    // For unknown reasons, the RS parity matrix computed by our RS implementation
    // doesn't match the one Nvidia uses for audio data. I'm not exactly sure why,
    // but we can simply replace it with the matrix generated by OpenFEC which
    // works correctly. This is possible because the data and FEC shard count is
    // constant and known in advance.
    constexpr std::array<unsigned char, 8> parity {0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c};
    memcpy(rs.get()->p, parity.data(), parity.size());

    audio_packet.rtp.header = 0x80;
    audio_packet.rtp.packetType = 97;
    audio_packet.rtp.ssrc = 0;

    // Audio traffic is sent on this thread
    platf::set_thread_name("stream::audioBroadcast");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    while (auto packet = packets->pop()) {
      if (shutdown_event->peek()) {
        break;
      }

      TUPLE_2D_REF(channel_data, packet_data, *packet);
      auto *session = channel_data;

      auto sequenceNumber = session->audio.sequenceNumber;
      auto timestamp = session->audio.timestamp;

      *(std::uint32_t *) iv.data() = util::endian::big<std::uint32_t>(session->audio.avRiKeyId + sequenceNumber);

      auto &shards_p = session->audio.shards_p;

      auto bytes = encode_audio(session->config.encryptionFlagsEnabled & SS_ENC_AUDIO, packet_data, shards_p[sequenceNumber % RTPA_DATA_SHARDS], iv, session->audio.cipher);
      if (bytes < 0) {
        BOOST_LOG(error) << "Couldn't encode audio packet"sv;
        break;
      }

      BOOST_LOG(verbose) << "Audio [seq "sv << sequenceNumber << ", pts "sv << timestamp << "] ::  send..."sv;

      audio_packet.rtp.sequenceNumber = util::endian::big(sequenceNumber);
      audio_packet.rtp.timestamp = util::endian::big(timestamp);

      session->audio.sequenceNumber++;
      session->audio.timestamp += session->config.audio.packetDuration;

      auto peer_address = session->audio.peer.address();
      try {
        auto send_info = platf::send_info_t {
          (const char *) &audio_packet,
          sizeof(audio_packet),
          (const char *) shards_p[sequenceNumber % RTPA_DATA_SHARDS],
          (size_t) bytes,
          (uintptr_t) sock.native_handle(),
          peer_address,
          session->audio.peer.port(),
          session->localAddress,
        };
        platf::send(send_info);

        auto &fec_packet = session->audio.fec_packet;
        // initialize the FEC header at the beginning of the FEC block
        if (sequenceNumber % RTPA_DATA_SHARDS == 0) {
          fec_packet.fecHeader.baseSequenceNumber = util::endian::big(sequenceNumber);
          fec_packet.fecHeader.baseTimestamp = util::endian::big(timestamp);
        }

        // generate parity shards at the end of the FEC block
        if ((sequenceNumber + 1) % RTPA_DATA_SHARDS == 0) {
          reed_solomon_encode(rs.get(), shards_p.begin(), RTPA_TOTAL_SHARDS, bytes);

          for (auto x = 0; x < RTPA_FEC_SHARDS; ++x) {
            fec_packet.rtp.sequenceNumber = util::endian::big<std::uint16_t>(sequenceNumber + x + 1);
            fec_packet.fecHeader.fecShardIndex = x;

            auto fec_send_info = platf::send_info_t {
              (const char *) &fec_packet,
              sizeof(fec_packet),
              (const char *) shards_p[RTPA_DATA_SHARDS + x],
              (size_t) bytes,
              (uintptr_t) sock.native_handle(),
              peer_address,
              session->audio.peer.port(),
              session->localAddress,
            };
            platf::send(fec_send_info);
            BOOST_LOG(verbose) << "Audio FEC ["sv << (sequenceNumber & ~(RTPA_DATA_SHARDS - 1)) << ' ' << x << "] ::  send..."sv;
          }
        }
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Broadcast audio failed "sv << e.what();
        std::this_thread::sleep_for(100ms);
      }
    }

    shutdown_event->raise(true);
  }

  int bind_video_socket(udp::socket &socket, const asio::ip::address &address, int stream_index) {
    const auto port = net::map_port_video(stream_index);
    if (!port || socket.is_open()) {
      BOOST_LOG(error) << "Invalid video socket or stream index ["sv << stream_index << ']';
      return -1;
    }

    const udp::endpoint endpoint {address, *port};
    udp::socket sender {socket.get_executor()};
    boost::system::error_code ec;
    sender.open(endpoint.protocol(), ec);
    if (ec) {
      BOOST_LOG(error) << "Couldn't open video socket for stream ["sv << stream_index << "]: "sv << ec.message();
      return -1;
    }

    sender.set_option(asio::socket_base::send_buffer_size(1024 * 1024), ec);
    if (ec) {
      BOOST_LOG(error) << "Failed to set video socket send buffer size (SO_SNDBUF): "sv << ec.message();
    }
    sender.bind(endpoint, ec);
    if (ec) {
      BOOST_LOG(error) << "Couldn't bind video stream ["sv << stream_index << "] to port ["sv << *port << "]: "sv << ec.message();
      return -1;
    }
    socket = std::move(sender);
    return 0;
  }

  std::shared_ptr<video_listener_t> acquire_video_listener(int stream_index) {
    static std::mutex mutex;
    static std::array<std::weak_ptr<video_listener_t>, net::MAX_VIDEO_STREAMS> listeners;
    if (!net::map_port_video(stream_index)) {
      return {};
    }
    std::lock_guard lock {mutex};
    auto &slot = listeners[stream_index];
    if (auto existing = slot.lock()) {
      return existing;
    }
    const auto family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
    boost::system::error_code ec;
    const auto address = asio::ip::make_address(net::get_bind_address(family), ec);
    if (ec) {
      BOOST_LOG(error) << "Invalid video bind address: "sv << ec.message();
      return {};
    }
    auto listener = std::make_shared<video_listener_t>();
    if (bind_video_socket(listener->socket, address, stream_index)) {
      return {};
    }
    slot = listener;
    return listener;
  }

  /**
   * @brief Bind the GameStream UDP and control sockets used for a streaming session.
   */
  int start_broadcast(broadcast_ctx_t &ctx) {
    auto address_family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
    auto protocol = address_family == net::IPV4 ? udp::v4() : udp::v6();
    auto control_port = net::map_port(CONTROL_PORT);
    auto audio_port = net::map_port(AUDIO_STREAM_PORT);

    if (ctx.control_server.bind(address_family, control_port)) {
      BOOST_LOG(error) << "Couldn't bind Control server to port ["sv << control_port << "], likely another process already bound to the port"sv;

      return -1;
    }

    boost::system::error_code ec;
    auto bind_addr_str = net::get_bind_address(address_family);
    const auto bind_addr = boost::asio::ip::make_address(bind_addr_str, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Invalid bind address: "sv << bind_addr_str << " - " << ec.message();
      return -1;
    }

    ctx.primary = acquire_video_listener(0);
    if (!ctx.primary) {
      return -1;
    }

    ctx.audio_sock.emplace(ctx.primary->io);
    ctx.audio_sock->open(protocol, ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't open socket for Audio server: "sv << ec.message();

      return -1;
    }

    ctx.audio_sock->bind(udp::endpoint(bind_addr, audio_port), ec);
    if (ec) {
      BOOST_LOG(fatal) << "Couldn't bind Audio server to port ["sv << audio_port << "]: "sv << ec.message();

      return -1;
    }

    ctx.message_queue_queue = std::make_shared<message_queue_queue_t::element_type>(30);

    ctx.video_thread = std::jthread {videoBroadcastThread, mail::man, nullptr};
    ctx.audio_thread = std::jthread {audioBroadcastThread, std::ref(*ctx.audio_sock)};
    ctx.control_thread = std::jthread {controlBroadcastThread, &ctx.control_server};

    ctx.recv_thread = std::jthread {recvThread, std::ref(ctx)};

    return 0;
  }

  /**
   * @brief Stop broadcast processing.
   */
  void end_broadcast(broadcast_ctx_t &ctx) {
    auto broadcast_shutdown_event = mail::man->event<bool>(mail::broadcast_shutdown);

    broadcast_shutdown_event->raise(true);

    auto video_packets = mail::man->queue<video::packet_t>(mail::video_packets);
    auto audio_packets = mail::man->queue<audio::packet_t>(mail::audio_packets, audio::max_queued_packets);

    // Minimize delay stopping video/audio threads
    video_packets->stop();
    audio_packets->stop();

    ctx.message_queue_queue->stop();
    ctx.primary->io.stop();

    video_packets.reset();
    audio_packets.reset();

    BOOST_LOG(debug) << "Waiting for main listening thread to end..."sv;
    ctx.recv_thread.join();
    BOOST_LOG(debug) << "Waiting for main video thread to end..."sv;
    ctx.video_thread.join();
    BOOST_LOG(debug) << "Waiting for main audio thread to end..."sv;
    ctx.audio_thread.join();
    BOOST_LOG(debug) << "Waiting for main control thread to end..."sv;
    ctx.control_thread.join();
    BOOST_LOG(debug) << "All broadcasting threads ended"sv;

    broadcast_shutdown_event->reset();
  }

  /**
   * @brief Receive ping data.
   *
   * @param session Active streaming or pairing session for the request.
   * @param ref Reference frame metadata used by the encoder.
   * @param type Protocol, message, or resource type selector.
   * @param expected_payload Expected payload.
   * @param peer Remote endpoint associated with the socket.
   * @param timeout Maximum time to wait for the operation.
   * @return Network operation status.
   */
  int recv_ping(session_t *session, decltype(broadcast)::ptr_t ref, socket_e type, std::string_view expected_payload, udp::endpoint &peer, std::chrono::milliseconds timeout) {
    auto messages = type == socket_e::audio ? session->audio_pings : std::make_shared<message_queue_t::element_type>(30);
    av_session_id_t session_id = std::string {expected_payload};

    // Only allow matches on the peer address for legacy clients
    if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
      ref->message_queue_queue->raise(type, peer.address(), messages);
    }
    ref->message_queue_queue->raise(type, session_id, messages);

    auto fg = util::fail_guard([&]() {
      messages->stop();

      // remove message queue from session
      if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1)) {
        ref->message_queue_queue->raise(type, peer.address(), nullptr);
      }
      ref->message_queue_queue->raise(type, session_id, nullptr);
    });

    auto start_time = std::chrono::steady_clock::now();
    auto current_time = start_time;

    while (current_time - start_time < config::stream.ping_timeout) {
      auto delta_time = current_time - start_time;

      auto msg_opt = messages->pop(config::stream.ping_timeout - delta_time);
      if (!msg_opt) {
        break;
      }

      TUPLE_2D_REF(recv_peer, msg, *msg_opt);
      if (msg.contains(expected_payload)) {
        // Match the new PING payload format
        BOOST_LOG(debug) << "Received ping [v2] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else if (!(session->config.mlFeatureFlags & ML_FF_SESSION_ID_V1) && msg == "PING"sv) {
        // Match the legacy fixed PING payload only if the new type is not supported
        BOOST_LOG(debug) << "Received ping [v1] from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
      } else {
        BOOST_LOG(debug) << "Received non-ping from "sv << recv_peer.address() << ':' << recv_peer.port() << " ["sv << util::hex_vec(msg) << ']';
        current_time = std::chrono::steady_clock::now();
        continue;
      }

      // Update connection details.
      peer = recv_peer;
      return 0;
    }

    BOOST_LOG(error) << "Initial Ping Timeout"sv;
    return -1;
  }

  /**
   * @brief Run the session video capture and encode thread.
   *
   * @param session Active streaming or pairing session for the request.
   */
  void videoThread(session_t *session, std::shared_ptr<video_channel_t> channel) {
    platf::set_thread_name("session::video");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    if (channel->ping) {
      auto peer = channel->ping->pop(config::stream.ping_timeout);
      channel->listener->cancel(channel->ping_payload);
      if (!peer) {
        if (!channel->shutdown_event->peek()) {
          BOOST_LOG(error) << "Initial PING timeout for video stream " << channel->index;
        }
        return;
      }
      channel->peer = *peer;
    } else if (recv_ping(session, broadcast.ref(), socket_e::video, channel->ping_payload, channel->peer, config::stream.ping_timeout) < 0) {
      return;
    }
    if (channel->shutdown_event->peek()) {
      return;
    }

    // Enable local prioritization and QoS tagging on video traffic if requested by the client
    auto address = channel->peer.address();
    channel->qos = platf::enable_socket_qos(channel->listener->socket.native_handle(), address, channel->peer.port(), platf::qos_data_type_e::video, config::stream.dscp_tagging && session->config.videoQosType != 0);

    BOOST_LOG(debug) << "Start capturing Video"sv;
    std::jthread sender;
    safe::mail_raw_t::queue_t<video::packet_t> packets;
    if (channel->ping) {
      packets = channel->mail->queue<video::packet_t>(mail::video_packets);
      sender = std::jthread {videoBroadcastThread, channel->mail, &session->pacer};
    }
    auto stop_sender = util::fail_guard([&] {
      if (packets) {
        packets->stop();
      }
    });
    video::capture(channel->mail, channel->config, channel);
    if (channel->ping && session->state.load() == session::state_e::RUNNING) {
      BOOST_LOG(error) << "Capture ended for video stream " << channel->index << ", closing the session";
    }
  }

  /**
   * @brief Run the session audio capture and encode thread.
   *
   * @param session Active streaming or pairing session for the request.
   */
  void audioThread(session_t *session) {
    platf::set_thread_name("session::audio");
    auto fg = util::fail_guard([&]() {
      session::stop(*session);
    });

    while_starting_do_nothing(session->state);

    auto ref = broadcast.ref();
    auto error = recv_ping(session, ref, socket_e::audio, session->audio.ping_payload, session->audio.peer, config::stream.ping_timeout);
    if (error < 0) {
      return;
    }

    // Enable local prioritization and QoS tagging on audio traffic if requested by the client
    auto address = session->audio.peer.address();
    session->audio.qos = platf::enable_socket_qos(ref->audio_sock->native_handle(), address, session->audio.peer.port(), platf::qos_data_type_e::audio, config::stream.dscp_tagging && session->config.audioQosType != 0);

    BOOST_LOG(debug) << "Start capturing Audio"sv;
    audio::capture(session->mail, session->config.audio, session);
  }

  namespace session {
    std::atomic_uint running_sessions;  ///< Running sessions.

    /**
     * @brief Platform handle returned from stream setup.
     */
    state_e state(session_t &session) {
      return session.state.load(std::memory_order_relaxed);
    }

    /**
     * @brief Return the paired client certificate for this session.
     */
    const std::string &client_cert(session_t &session) {
      return session.client_cert;
    }

    /**
     * @brief Stop the active streaming session and prevent new packets from being queued.
     */
    void stop(session_t &session) {
      while_starting_do_nothing(session.state);
      auto expected = state_e::RUNNING;
      auto already_stopping = !session.state.compare_exchange_strong(expected, state_e::STOPPING);
      if (already_stopping) {
        return;
      }

      session.stop_workers();
    }

    /**
     * @brief Wait for worker threads owned by the session to exit.
     */
    void join(session_t &session) {
      // Current Nvidia drivers have a bug where NVENC can deadlock the encoder thread with hardware-accelerated
      // GPU scheduling enabled. If this happens, we will terminate ourselves and the service can restart.
      // The alternative is that Sunshine can never start another session until it's manually restarted.
      auto task = []() {
        BOOST_LOG(fatal) << "Hang detected! Session failed to terminate in 10 seconds."sv;
        logging::log_flush();
        lifetime::debug_trap();
      };
      auto force_kill = task_pool.pushDelayed(task, 10s).task_id;
      auto fg = util::fail_guard([&force_kill]() {
        // Cancel the kill task if we manage to return from this function
        task_pool.cancel(force_kill);
      });

      BOOST_LOG(debug) << "Waiting for video to end..."sv;
      for (auto &worker : session.video_threads) {
        worker.join();
      }
      BOOST_LOG(debug) << "Waiting for audio to end..."sv;
      session.audioThread.join();
      BOOST_LOG(debug) << "Waiting for control to end..."sv;
      session.controlEnd.view();
      // Reset input on session stop to avoid stuck repeated keys
      BOOST_LOG(debug) << "Resetting Input..."sv;
      input::reset(session.input, session.mail);

      // If this is the last session, invoke the platform callbacks
      if (--running_sessions == 0) {
        bool revert_display_config {config::video.dd.config_revert_on_disconnect};
        if (proc::proc.running()) {
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
          system_tray::update_tray_pausing(proc::proc.get_last_run_app_name());
#endif
        } else {
          // We have no app running and also no clients anymore.
          revert_display_config = true;
          input::terminate_gamepads();
        }

        if (revert_display_config) {
          display_device::revert_configuration();
        }

        platf::streaming_will_stop();
      }

      BOOST_LOG(debug) << "Session ended"sv;
    }

    /**
     * @brief Start the audio, video, and control workers for a streaming session.
     */
    int start(session_t &session, const std::string &addr_string) {
      session.broadcast_ref = broadcast.ref();
      if (!session.broadcast_ref) {
        return -1;
      }

      const auto addr = boost::asio::ip::make_address(addr_string);
      session.state.store(state_e::STARTING, std::memory_order_release);
      session.input = input::alloc(session.mail, session.input_session_id);
      session.control.expected_peer_address = addr_string;
      BOOST_LOG(debug) << "Expecting incoming session connections from "sv << addr_string;

      for (auto &channel : session.videos) {
        channel->peer.address(addr);
        if (channel->ping) {
          channel->listener->expect(channel->ping_payload, channel->ping, channel->listener != session.broadcast_ref->primary);
        } else {
          channel->listener = session.broadcast_ref->primary;
        }
      }

      session.audio.peer.address(addr);
      session.audio.peer.port(0);

      session.pingTimeout = std::chrono::steady_clock::now() + config::stream.ping_timeout;

      // Insert this session into the session list
      {
        auto lg = session.broadcast_ref->control_server._sessions.lock();
        session.broadcast_ref->control_server._sessions->push_back(&session);
      }

      session.audioThread = std::jthread {audioThread, &session};
      for (auto &channel : session.videos) {
        session.video_threads.emplace_back(videoThread, &session, channel);
      }

      // If this is the first session, invoke the platform callbacks
      if (++running_sessions == 1) {
        platf::streaming_will_start();
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1
        system_tray::update_tray_playing(proc::proc.get_last_run_app_name());
#endif
      }

      session.state.store(state_e::RUNNING, std::memory_order_release);
      return 0;
    }

    /**
     * @brief Allocate and initialize platform input state for a stream.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session) {
      auto session = std::make_shared<session_t>();

      auto mail = std::make_shared<safe::mail_raw_t>();

      session->shutdown_event = mail->event<bool>(mail::shutdown);
      session->audio_pings = std::make_shared<message_queue_t::element_type>(30);
      session->launch_session_id = launch_session.id;
      session->client_cert = launch_session.client_cert;
      session->input_session_id = launch_session.client_cert.empty() ? launch_session.unique_id : launch_session.client_cert;

      session->config = config;

      session->control.connect_data = launch_session.control_connect_data;
      session->control.feedback_queue = mail->queue<platf::gamepad_feedback_msg_t>(mail::gamepad_feedback);

      session->control.legacy_input_enc_iv = launch_session.iv;
      session->control.cipher = crypto::cipher::gcm_t {
        launch_session.gcm_key,
        false
      };

      auto counter = std::make_shared<std::atomic_uint64_t>(0);
      auto add_video = [&](const video::config_t &monitor, const std::shared_ptr<video_setup_t> &setup) {
        auto channel = std::make_shared<video_channel_t>();
        channel->index = session->videos.size();
        channel->config = monitor;
        channel->packetsize = config.packetsize;
        channel->minRequiredFecPackets = config.minRequiredFecPackets;
        channel->mail = session->videos.empty() ? mail : std::make_shared<safe::mail_raw_t>();
        channel->shutdown_event = channel->mail->event<bool>(mail::shutdown);
        channel->hdr_queue = channel->mail->event<video::hdr_info_t>(mail::hdr);
        if (setup) {
          channel->viewport = std::make_shared<input::viewport_t>();
          if (!session->videos.empty()) {
            channel->viewport->updates = channel->mail->event<input::touch_port_t>(mail::touch_port);
          }
        }
        channel->idr_events = channel->mail->event<bool>(mail::idr);
        channel->invalidate_ref_frames_events = channel->mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);
        channel->ping_payload = setup ? setup->token : launch_session.av_ping_payload;
        if (setup) {
          channel->listener = setup->listener;
          channel->ping = std::make_shared<safe::event_t<udp::endpoint>>();
        }
        if (config.encryptionFlagsEnabled & SS_ENC_VIDEO) {
          channel->cipher.emplace(launch_session.gcm_key, false);
          channel->gcm_iv_counter = counter;
        }
        session->videos.emplace_back(std::move(channel));
      };
      if (config.tracks.empty()) {
        add_video(config.monitor, nullptr);
      } else {
        for (const auto &track : config.tracks) {
          add_video(track.config, track.setup);
        }
      }

      constexpr auto max_block_size = crypto::cipher::round_to_pkcs7_padded(2048);

      util::buffer_t<char> shards {RTPA_TOTAL_SHARDS * max_block_size};
      util::buffer_t<uint8_t *> shards_p {RTPA_TOTAL_SHARDS};

      for (auto x = 0; x < RTPA_TOTAL_SHARDS; ++x) {
        shards_p[x] = (uint8_t *) &shards[x * max_block_size];
      }

      // Audio FEC spans multiple audio packets,
      // therefore its session specific
      session->audio.shards = std::move(shards);
      session->audio.shards_p = std::move(shards_p);

      session->audio.fec_packet.rtp.header = 0x80;
      session->audio.fec_packet.rtp.packetType = 127;
      session->audio.fec_packet.rtp.timestamp = 0;
      session->audio.fec_packet.rtp.ssrc = 0;

      session->audio.fec_packet.fecHeader.payloadType = 97;
      session->audio.fec_packet.fecHeader.ssrc = 0;

      session->audio.cipher = crypto::cipher::cbc_t {
        launch_session.gcm_key,
        true
      };

      session->audio.ping_payload = launch_session.av_ping_payload;
      session->audio.avRiKeyId = util::endian::big(*(std::uint32_t *) launch_session.iv.data());
      session->audio.sequenceNumber = 0;
      session->audio.timestamp = 0;

      session->control.peer = nullptr;
      session->state.store(state_e::STOPPED, std::memory_order_relaxed);

      session->mail = std::move(mail);

      return session;
    }
  }  // namespace session
}  // namespace stream
