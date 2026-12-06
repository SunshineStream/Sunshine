/**
 * @file src/audio.h
 * @brief Declarations for audio capture and encoding.
 */
#pragma once

// local includes
#include "platform/common.h"
#include "thread_safe.h"
#include "utility.h"

#include <array>
#include <bitset>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace stream {
  struct session_t;
}

namespace audio {
  /**
   * @brief Supported Opus channel layouts advertised to Moonlight clients.
   */
  enum stream_config_e : int {
    STEREO,  ///< Stereo
    HIGH_STEREO,  ///< High stereo
    SURROUND51,  ///< Surround 5.1
    HIGH_SURROUND51,  ///< High surround 5.1
    SURROUND71,  ///< Surround 7.1
    HIGH_SURROUND71,  ///< High surround 7.1
    MAX_STREAM_CONFIG  ///< Maximum audio stream configuration
  };

  /**
   * @brief Static Opus encoder layout for one advertised audio mode.
   */
  struct opus_stream_config_t {
    std::int32_t sampleRate;  ///< Opus sample rate in hertz.
    int channelCount;  ///< Number of audio channels in the Opus layout.
    int streams;  ///< Number of Opus streams in the layout.
    int coupledStreams;  ///< Number of stereo-coupled Opus streams.
    const std::uint8_t *mapping;  ///< Channel mapping table passed to the Opus encoder.
    int bitrate;  ///< Target bitrate in bits per second.
  };

  /**
   * @brief Custom Opus channel layout supplied by configuration.
   */
  struct stream_params_t {
    int channelCount;  ///< Number of audio channels in the Opus layout.
    int streams;  ///< Number of Opus streams in the custom layout.
    int coupledStreams;  ///< Number of stereo-coupled Opus streams.
    std::array<std::uint8_t, 8> mapping;  ///< Channel mapping table for up to eight speakers.
  };

  /**
   * @brief Opus layouts and bitrates advertised for each supported stream mode.
   */
  extern const std::array<opus_stream_config_t, MAX_STREAM_CONFIG> stream_configs;

  /**
   * @brief Audio capture and encoder settings for a stream.
   */
  struct config_t {
    /**
     * @brief Boolean audio feature flags.
     */
    enum flags_e : int {
      HIGH_QUALITY,  ///< High quality audio
      HOST_AUDIO,  ///< Host audio
      CUSTOM_SURROUND_PARAMS,  ///< Custom surround parameters
      CONTINUOUS_AUDIO,  ///< Continuous audio
      MAX_FLAGS  ///< Maximum number of flags
    };

    int packetDuration;  ///< Packet duration in milliseconds requested by the client.
    int channels;  ///< Number of audio channels requested by the client.
    int mask;  ///< Speaker mask describing the requested channel layout.

    stream_params_t customStreamParams;  ///< Custom Opus layout used when CUSTOM_SURROUND_PARAMS is enabled.

    std::bitset<MAX_FLAGS> flags;  ///< Enabled audio feature flags.
  };

  /**
   * @brief Shared audio device state used while streams are active.
   */
  struct audio_ctx_t {
    // We want to change the sink for the first stream only
    std::unique_ptr<std::atomic_bool> sink_flag;  ///< Tracks whether the capture sink was already switched.

    std::unique_ptr<platf::audio_control_t> control;  ///< Platform audio-control implementation.

    bool restore_sink;  ///< Whether Sunshine should restore the original sink when capture ends.
    platf::sink_t sink;  ///< Original sink captured before Sunshine switched devices.
  };

  /**
   * @brief Startup sink behavior resolved for one capture session.
   */
  enum class sink_action_e : std::uint8_t {
    none,  ///< Target already is the host sink; no sink call needed.
    swap_default,  ///< Swap the host default and restore it at teardown.
    capture_only,  ///< Capture without touching the host default.
  };

  /**
   * @brief Stable name of a capture startup action, for logging.
   *
   * @param action Resolved sink action to name.
   * @return Action name without the enum prefix.
   */
  [[nodiscard]] constexpr std::string_view sink_action_name(sink_action_e action) noexcept {
    using enum sink_action_e;
    switch (action) {
      case none:
        return "none";
      case swap_default:
        return "swap_default";
      case capture_only:
        return "capture_only";
    }
    return "unknown";
  }

  /**
   * @brief Inputs for resolving the capture startup plan.
   */
  struct capture_routing_input_t {
    bool keep_default_requested = false;  ///< Value of config::audio.keep_default_sink.
    bool platform_supports_keep_default = false;  ///< Value of platf::audio_control_t::supports_keep_default_sink().
    bool host_audio_enabled = false;  ///< Whether host playback stays enabled (Moonlight HOST_AUDIO flag).
    int channel_count = 2;  ///< Stream channel count selecting the virtual sink layout.
    std::string host_sink;  ///< Saved host default sink name.
    std::string config_sink;  ///< Configured audio_sink value, possibly empty.
    std::optional<platf::sink_t::null_t> null_sinks;  ///< Virtual sink names reported by the backend, when any.
  };

  /**
   * @brief Capture startup plan: which sink to select and whether to swap the host default.
   */
  struct capture_routing_t {
    sink_action_e action = sink_action_e::none;  ///< Whether startup swaps, captures, or does nothing.
    std::string target;  ///< Sink name to pass to select_sink().
  };

  /**
   * @brief Resolve the capture startup plan from session inputs.
   *
   * Pure function: no I/O, no global state. Encodes the historical sink
   * selection (virtual sink when host playback is muted and no sink is
   * configured) together with the swap-vs-capture policy. The capture-only path
   * targets the configured sink, or the saved host sink when nothing is
   * configured: without a swap, applications stay on the host default, so
   * capturing the virtual sink's monitor would yield silence.
   *
   * @param input Session inputs describing the user request and backend capability.
   * @return Startup plan with matching swap, restore, and target behavior.
   */
  [[nodiscard]] inline capture_routing_t resolve_capture_routing(const capture_routing_input_t &input) {
    // Order of priority: explicit audio sink, virtual sink, host.
    std::string selected {input.host_sink};
    if (!input.config_sink.empty()) {
      selected = input.config_sink;
    }

    // Prefer the virtual sink if host playback is disabled or there's no other sink.
    // An explicit audio_sink pin always wins: the user chose that target on purpose.
    if (input.config_sink.empty() && input.null_sinks && (!input.host_audio_enabled || selected.empty())) {
      switch (input.channel_count) {
        case 2:
          selected = input.null_sinks->stereo;
          break;
        case 6:
          selected = input.null_sinks->surround51;
          break;
        case 8:
          selected = input.null_sinks->surround71;
          break;
        default:
          break;
      }
    }

    if (const bool keep_default = input.keep_default_requested && input.platform_supports_keep_default;
        keep_default) {
      capture_routing_t routing {};
      routing.action = sink_action_e::capture_only;
      routing.target = input.config_sink.empty() ? input.host_sink : input.config_sink;
      return routing;
    }

    if (input.host_sink != selected) {
      capture_routing_t routing {};
      routing.action = sink_action_e::swap_default;
      routing.target = selected;
      return routing;
    }

    capture_routing_t routing {};
    routing.action = sink_action_e::none;
    routing.target = selected;
    return routing;
  }

  /**
   * @brief Resolve which sink the availability probe should check.
   *
   * Pure function: no I/O, no global state. Keep-default sessions capture the
   * configured sink, so the probe checks that endpoint rather than the host
   * default recorded at startup. All other sessions probe the host sink, or
   * the configured sink when no host sink was recorded.
   *
   * @param keep_default_requested Value of config::audio.keep_default_sink.
   * @param backend_supports_keep_default Value of platf::audio_control_t::supports_keep_default_sink().
   * @param host_sink Saved host default sink name, possibly empty.
   * @param config_sink Configured audio_sink value, possibly empty.
   * @return Sink name the availability probe should check, possibly empty.
   */
  [[nodiscard]] constexpr std::string_view resolve_availability_probe_sink(
    bool keep_default_requested,
    bool backend_supports_keep_default,
    std::string_view host_sink,
    std::string_view config_sink
  ) noexcept {
    if (keep_default_requested && backend_supports_keep_default && !config_sink.empty()) {
      return config_sink;
    }
    return host_sink.empty() ? config_sink : host_sink;
  }

  /**
   * @brief Select the capture sink for startup.
   *
   * Maps the resolved action onto the platform NVI shell: swap_default selects
   * via select_sink() in swap mode, capture_only selects in capture-only mode,
   * and none skips the sink call entirely because the target already is the
   * host sink.
   *
   * @param control Platform audio controller used for sink selection.
   * @param routing Startup plan resolved by resolve_capture_routing().
   * @return True when capture may proceed; false when sink selection failed and the caller must abort.
   */
  bool select_audio_capture_sink(platf::audio_control_t &control, const capture_routing_t &routing);

  /**
   * @brief Byte buffer used for encoded audio packet payloads.
   */
  using buffer_t = util::buffer_t<std::uint8_t>;
  /**
   * @brief Encoded audio packet paired with its owning stream session.
   */
  using packet_t = std::pair<stream::session_t *, buffer_t>;
  /**
   * @brief Shared mailbox reference to the global audio context.
   */
  using audio_ctx_ref_t = safe::shared_t<audio_ctx_t>::ptr_t;

  /**
   * @brief Most packets each queue between the capture, encoder, and sender threads holds.
   *
   * While a thread is stalled, the stage before it keeps producing, then hands over the backlog in a burst when
   * the stall ends. A full queue drops what it holds, so each one holds 250 ms of 5 ms packets, more than any
   * capture buffer upstream of it (the macOS ring holds about 213 ms).
   */
  constexpr std::uint32_t max_queued_packets = 50;

  /**
   * @brief Decide whether to report lost audio, at most once per `interval`.
   *
   * @param lost_ms Milliseconds of audio lost since the previous call.
   * @param cause Why it was lost, appended to the message.
   * @param now Current time.
   * @param last_report Time of the previous report; updated when one is returned.
   * @param pending_ms Audio lost since the previous report; accumulated, and reset when one is returned.
   * @param interval Shortest time between reports.
   * @return A warning to log, or `std::nullopt` when there is nothing to report yet.
   */
  std::optional<std::string> lost_audio_report(double lost_ms, std::string_view cause, std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point &last_report, double &pending_ms, std::chrono::steady_clock::duration interval = std::chrono::seconds(10));

  /**
   * @brief Capture, encode, and publish audio packets for a stream.
   *
   * @param mail Mailbox used to publish encoded audio packets.
   * @param config Audio capture and encoder settings.
   * @param channel_data Stream session that receives the encoded packets.
   */
  void capture(safe::mail_t mail, config_t config, stream::session_t *channel_data);

  /**
   * @brief Get the reference to the audio context.
   * @returns A shared pointer reference to audio context.
   * @note Aside from the configuration purposes, it can be used to extend the
   *       audio sink lifetime to capture sink earlier and restore it later.
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * @examples_end
   */
  audio_ctx_ref_t get_audio_ctx_ref();

  /**
   * @brief Check if the audio sink held by audio context is available.
   * @returns True if available (and can probably be restored), false otherwise.
   * @note Useful for delaying the release of audio context shared pointer (which
   *       tries to restore original sink).
   *
   * @examples
   * audio_ctx_ref_t audio = get_audio_ctx_ref()
   * if (audio.get()) {
   *     return is_audio_ctx_sink_available(*audio.get());
   * }
   * return false;
   * @examples_end
   * @param ctx Native context object used by the operation or callback.
   */
  bool is_audio_ctx_sink_available(const audio_ctx_t &ctx);
}  // namespace audio
