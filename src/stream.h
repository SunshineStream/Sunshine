/**
 * @file src/stream.h
 * @brief Declarations for the streaming protocols.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>

// local includes
#include "audio.h"
#include "crypto.h"
#include "video.h"

namespace stream {
  constexpr auto VIDEO_STREAM_PORT = 9;  ///< GameStream base-port offset used for the video UDP stream.
  constexpr auto CONTROL_PORT = 10;  ///< GameStream base-port offset used for the control channel.
  constexpr auto AUDIO_STREAM_PORT = 11;  ///< GameStream base-port offset used for the audio UDP stream.

  struct session_t;

  /**
   * @brief Stream configuration shared by capture and network senders.
   */
  struct config_t {
    audio::config_t audio;  ///< Audio capture configuration for the stream.
    video::config_t monitor;  ///< Video capture and encoder configuration for the selected monitor.

    int packetsize;  ///< Maximum payload size for network packets.
    int minRequiredFecPackets;  ///< Minimum recovery packets required before FEC is emitted.
    int mlFeatureFlags;  ///< Moonlight feature flags negotiated for this session.
    int controlProtocolType;  ///< GameStream control protocol variant selected by the client.
    int audioQosType;  ///< Audio QoS type.
    int videoQosType;  ///< Video QoS type.

    uint32_t encryptionFlagsEnabled;  ///< Bitmask of GameStream encryption features enabled for the session.

    std::optional<int> gcmap;  ///< Optional game-controller mapping override from the launch request.
  };

  namespace session {
    /**
     * @brief Enumerates supported state options.
     */
    enum class state_e : int {
      STOPPED,  ///< The session is stopped
      STOPPING,  ///< The session is stopping
      STARTING,  ///< The session is starting
      RUNNING,  ///< The session is running
    };

    /**
     * @brief Allocate and initialize platform input state for a stream.
     *
     * @param config Configuration values to apply.
     * @param launch_session Launch session.
     * @return Allocated object or identifier, or an error value on failure.
     */
    std::shared_ptr<session_t> alloc(config_t &config, rtsp_stream::launch_session_t &launch_session);
    /**
     * @brief Start a streaming session for the supplied peer address.
     *
     * @param session Active streaming or pairing session for the request.
     * @param addr_string Addr string.
     * @return Start status.
     */
    int start(session_t &session, const std::string &addr_string);
    /**
     * @brief Stop a streaming session and prevent more packets from being queued.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void stop(session_t &session);
    /**
     * @brief Wait for worker threads owned by the session to exit.
     *
     * @param session Active streaming or pairing session for the request.
     */
    void join(session_t &session);
    /**
     * @brief Platform handle returned from stream setup.
     *
     * @param session Active streaming or pairing session for the request.
     * @return Current lifecycle state for the stream session.
     */
    state_e state(session_t &session);
    /**
     * @brief Return the paired client certificate for a stream session.
     *
     * @param session Active streaming or pairing session for the request.
     * @return PEM certificate associated with the session's client.
     */
    const std::string &client_cert(session_t &session);
    /**
     * @brief Return the number of streaming sessions that have not finished teardown.
     *
     * This is a non-blocking snapshot that is safe to call from a session teardown
     * thread, unlike rtsp_stream::session_count() which joins stopping sessions.
     *
     * @return Number of live streaming sessions.
     */
    std::uint32_t running_session_count();

    /**
     * @brief Return the number of running Input Only streaming sessions.
     *
     * This is a non-blocking snapshot that is safe to call from a session teardown
     * thread, unlike rtsp_stream::session_count() which joins stopping sessions.
     *
     * @return Number of live Input Only streaming sessions.
     */
    std::uint32_t running_input_only_session_count();

    /**
     * @brief Actions the host must perform when the last streaming session ends.
     */
    struct last_session_actions_t {
      bool revert_display_config;  ///< True when the display configuration must be reverted.
      bool terminate_gamepads;  ///< True when virtual gamepads must be terminated.
    };

    /**
     * @brief Decide what the host must do when the last streaming session ends.
     *
     * When a real app is still running, reverting the display follows the configured
     * setting and gamepads are kept for the remaining app. With nothing running, a
     * normal session reverts the display and terminates gamepads, while the Input Only
     * placeholder applied no display settings, so it must never trigger a revert.
     *
     * @param was_input_only True when only the synthetic Input Only placeholder ran.
     * @param app_running True when a real application is still running.
     * @param revert_on_disconnect Value of the display device config_revert_on_disconnect setting.
     * @return The actions to perform for the last session.
     */
    last_session_actions_t last_session_actions(bool was_input_only, bool app_running, bool revert_on_disconnect);

    /**
     * @brief Plan for the tracked app process exiting while sessions remain.
     */
    struct app_exit_plan_t {
      std::vector<std::size_t> stop;  ///< Indices of the sessions that must be stopped.
      bool keep_running;  ///< True when the broadcast must keep running for the Input Only sessions.
      bool restore_placeholder;  ///< True when the Input Only placeholder must be restored for the survivors.
    };

    /**
     * @brief Decide how to handle the tracked app exiting while sessions remain.
     *
     * An established Input Only session survives the tracked app: only the non-input-only
     * sessions are stopped, the broadcast keeps running, and the placeholder is restored so
     * the survivors can resume. Without an Input Only session every session is stopped and
     * the broadcast shuts down.
     *
     * @param session_is_input_only Input-only flag of each tracked session, in session order.
     * @return The sessions to stop, whether the broadcast survives, and whether the placeholder must be restored.
     */
    app_exit_plan_t plan_app_exit(const std::vector<bool> &session_is_input_only);

    /**
     * @brief Collect the client identities whose virtual gamepads must be released after sessions stop.
     *
     * @param stopped_ids Client identities of the sessions that were stopped.
     * @param kept_ids Client identities of the sessions that remain active.
     * @return Non-empty stopped identities absent from kept_ids, each returned once in first-seen order.
     */
    std::vector<std::string> gamepads_to_release(const std::vector<std::string> &stopped_ids, const std::vector<std::string> &kept_ids);
  }  // namespace session
}  // namespace stream
