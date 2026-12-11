/**
 * @file src/platform/macos/vt_encoder.h
 * @brief Declarations for the native VideoToolbox encoder on macOS.
 */
#pragma once

// standard includes
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

// platform includes
#include <CoreMedia/CoreMedia.h>

// local includes
#include "src/platform/common.h"

namespace platf::vt {
  /**
   * @brief Callback that resizes the capture output to the encoder resolution.
   */
  using resolution_fn_t = std::function<void(int width, int height)>;

  /**
   * @brief Callback that selects the capture pixel format.
   */
  using pixel_format_fn_t = std::function<void(int pixel_format)>;

  /**
   * @brief Decide whether to request low-latency rate control before standard rate control.
   *
   * A session without low-latency rate control is always tried next, so encoders that reject
   * it still get a session. On Apple silicon, low-latency rate control selects a separate
   * video-conferencing encoder that takes about 22 ms per 3840x2160 frame (M3 Pro), capping
   * 4K streams near 45 fps, while the standard encoder set up by rate_control() takes about
   * 12 ms with a narrower spread, so Apple silicon uses standard rate control. FFmpeg only
   * enabled low-latency rate control for H.264 on Intel, which keeps it.
   *
   * @param codec CoreMedia codec type of the session.
   * @param arm64 Whether the host is Apple silicon.
   * @return True when low-latency rate control should be tried first.
   */
  bool try_low_latency(CMVideoCodecType codec, bool arm64);

  /**
   * @brief Rate-control settings for a compression session.
   */
  struct rate_control_t {
    int timescale;  ///< CMTime timescale for frame indices; the session's declared frames per second.
    int expected_frame_rate;  ///< Value of `kVTCompressionPropertyKey_ExpectedFrameRate`.
    std::int64_t average_bit_rate;  ///< Value of `kVTCompressionPropertyKey_AverageBitRate` in bits per second.
    std::int64_t data_rate_limit;  ///< Bytes allowed per second of session time, or 0 for no `DataRateLimits`.
    int max_frames_in_flight;  ///< Most frames submitted to the session before waiting for output.
  };

  /**
   * @brief Compute the rate-control settings for a compression session.
   *
   * The standard encoder on Apple silicon chooses its clock from the declared frame rate and
   * resolution. Declared at the stream rate, it runs slow enough that 1440p60 encodes take
   * 15-50 ms. Declaring twice the stream rate keeps it at full speed, so the session's
   * timeline runs at twice the stream rate: frame indices are stamped at double rate and the
   * bitrate is doubled to match, which leaves the real bitrate at the client's request.
   * `DataRateLimits` at 1.5 times the average, the ratio Apple's live-streaming sample uses,
   * narrows the spread of encode times. Intel and low-latency sessions keep the stream rate.
   *
   * @param codec CoreMedia codec type of the session.
   * @param arm64 Whether the host is Apple silicon.
   * @param low_latency Whether the session uses low-latency rate control.
   * @param width Encoded width in pixels.
   * @param height Encoded height in pixels.
   * @param framerate Negotiated stream frame rate.
   * @param bitrate_kbps Target bitrate of the stream in kilobits per second.
   * @return Settings to apply to the session.
   */
  rate_control_t rate_control(CMVideoCodecType codec, bool arm64, bool low_latency, int width, int height, int framerate, int bitrate_kbps);

  /**
   * @brief Map the `vt_coder` setting to an H.264 entropy mode.
   *
   * @param coder Value of `config::video.vt.vt_coder` (1 = CABAC, 2 = CAVLC, anything else = auto).
   * @return Entropy mode to set, or null to leave the encoder default.
   */
  CFStringRef h264_entropy_mode(int coder);

  /**
   * @brief HDR10 static SEI payloads retained from compression session setup as a fallback.
   *
   * Some VideoToolbox encoders accept mastering display and content light properties without
   * copying them onto output `CMFormatDescription` extensions; these pre-encoded payloads allow
   * `append_annexb()` to still emit spec-compliant `PREFIX_SEI_NUT` units on IDR frames.
   */
  struct hdr_sei_fallback_t {
    std::optional<std::array<std::uint8_t, 24>> mdcv;  ///< 24-byte mastering display colour volume payload (SEI type 137).
    std::optional<std::array<std::uint8_t, 4>> clli;  ///< 4-byte content light level info payload (SEI type 144).
  };

  /**
   * @brief Convert one encoded sample buffer from AVCC framing to an Annex-B elementary stream.
   *
   * On IDR frames the parameter sets held out-of-band in the format description are emitted
   * first (H.264: SPS, PPS; HEVC: VPS, SPS, PPS), because Moonlight identifies IDR frames by
   * the leading parameter-set NAL and decodes each packet as a self-contained frame.
   *
   * @param sample_buffer Encoded sample buffer delivered by the compression session.
   * @param idr Whether the sample buffer holds a sync (IDR) frame.
   * @param out Vector that receives the Annex-B bytes; left unchanged when conversion fails.
   * @param hdr_sei_fallback Optional HDR10 SEI payloads used on HEVC IDR frames when absent from both the bitstream and `CMFormatDescription`.
   * @return True when the complete frame was converted.
   */
  bool append_annexb(CMSampleBufferRef sample_buffer, bool idr, std::vector<uint8_t> &out, const hdr_sei_fallback_t *hdr_sei_fallback = nullptr);

  /**
   * @brief Compute the frame rate to declare to a VideoToolbox compression session.
   *
   * Low-latency H.264 sessions drop every frame when the declared rate exceeds what H.264
   * level 5.2 (the highest level the hardware encoder offers) allows at the session's
   * resolution, so H.264 rates are capped at that limit. Frames are still submitted at the
   * negotiated rate; only the rate-control hint changes. Other codecs are not capped.
   *
   * @param codec CoreMedia codec type of the session.
   * @param width Encoded width in pixels.
   * @param height Encoded height in pixels.
   * @param framerate Negotiated stream frame rate.
   * @return Frame rate to set as `kVTCompressionPropertyKey_ExpectedFrameRate`.
   */
  int expected_frame_rate(CMVideoCodecType codec, int width, int height, int framerate);

  /**
   * @brief Encode Mastering Display Color Volume SEI payload (ISO/IEC 23008-2 D.2.28) in GBR big-endian layout.
   *
   * @param metadata Static HDR metadata from the captured display (primaries in RGB order).
   * @return 24-byte big-endian payload suitable for `kVTCompressionPropertyKey_MasteringDisplayColorVolume`.
   */
  std::array<std::uint8_t, 24> encode_mastering_display_color_volume(const SS_HDR_METADATA &metadata);

  /**
   * @brief Encode Content Light Level Info SEI payload in big-endian layout when non-zero.
   *
   * @param metadata Static HDR metadata from the captured display.
   * @return 4-byte big-endian payload for `kVTCompressionPropertyKey_ContentLightLevelInfo`, or `std::nullopt` when both light levels are zero.
   */
  std::optional<std::array<std::uint8_t, 4>> encode_content_light_level_info(const SS_HDR_METADATA &metadata);

  /**
   * @brief Create a native VideoToolbox encode device bound to the capture display.
   *
   * @param pix_fmt Sunshine pixel format to capture and encode.
   * @param resolution_fn Callback that resizes the capture output.
   * @param pixel_format_fn Callback that selects the capture pixel format; invoked before capture starts.
   * @return Constructed encode device object, or null on failure.
   */
  std::unique_ptr<vt_encode_device_t> make_encode_device(pix_fmt_e pix_fmt, resolution_fn_t resolution_fn, const pixel_format_fn_t &pixel_format_fn);

  /**
   * @brief Tracks the frames a compression session has in flight and decides which outputs reach the client.
   *
   * Every frame index gets exactly one packet, in submission order, or the session fails. Once it
   * fails, no later output is delivered: a later frame would follow a gap the client can't recover
   * from without the IDR frame a replacement session starts with.
   */
  class frame_tracker_t {
  public:
    /**
     * @brief A submitted frame waiting for its encoded output.
     */
    struct pending_frame_t {
      uint64_t frame_index;  ///< Frame index assigned by the video pipeline.
      bool force_idr;  ///< Whether the frame is submitted as an IDR request.
      vt_frame_sink_t sink;  ///< Receives the encoded frame.
      std::shared_ptr<void> retained;  ///< Keeps the captured image alive until the encoder is done with it.
    };

    /**
     * @brief Encoded output read from a successful callback.
     */
    struct output_t {
      std::vector<uint8_t> data;  ///< Annex B bitstream.
      bool idr = false;  ///< Whether the frame is an IDR frame.
      bool request_idr = false;  ///< Whether the next submission must be an IDR frame.
    };

    /**
     * @brief Reads one callback's output; returns nothing when the frame failed or was dropped.
     */
    using read_output_fn_t = std::function<std::optional<output_t>()>;

    /**
     * @brief Construct a tracker.
     *
     * @param max_frames_in_flight Most frames submitted and not yet returned by the encoder.
     */
    explicit frame_tracker_t(std::size_t max_frames_in_flight);

    /**
     * @brief Add a frame to the pending list once there is room for it.
     *
     * An IDR frame is requested here when an earlier output asked for one.
     *
     * @param frame Frame to add.
     * @param timeout Longest wait for room.
     * @return The pending frame, to pass to the encoder as its source frame refcon, or null when the
     *         session has failed or the wait timed out. Only valid until submitted() is called.
     */
    const pending_frame_t *add(pending_frame_t frame, std::chrono::milliseconds timeout);

    /**
     * @brief Record the result of handing a frame to the encoder.
     *
     * Blocks until the first frame of the session reaches its sink, so a new session reports
     * failure before it is used.
     *
     * @param frame Frame returned by add().
     * @param accepted False when the encoder rejected or dropped the frame during submission.
     * @param first_frame_timeout Longest wait for the first frame of the session.
     * @return False when this or an earlier frame failed.
     */
    bool submitted(const pending_frame_t *frame, bool accepted, std::chrono::milliseconds first_frame_timeout);

    /**
     * @brief Handle the encoder's output callback for one frame.
     *
     * The output is read and handed to the frame's sink only while the session is healthy and the
     * frame is the oldest one pending. Sinks run under the tracker's lock, so packets reach them in
     * the order the callbacks run.
     *
     * @param source_frame_refcon Source frame refcon the frame was submitted with.
     * @param read_output Reads the encoded output.
     */
    void complete(const void *source_frame_refcon, const read_output_fn_t &read_output);

    /**
     * @brief Drop all further output; called before the session is torn down.
     */
    void discard();

  private:
    /**
     * @brief Remove a frame from the pending list. Callers hold the lock.
     *
     * @param source_frame_refcon Source frame refcon the frame was submitted with.
     * @param was_oldest Set to whether the frame was the oldest one pending.
     * @return The frame, or null when it is no longer pending.
     */
    std::unique_ptr<pending_frame_t> take(const void *source_frame_refcon, bool &was_oldest);

    std::size_t max_frames_in_flight;  ///< Most frames submitted and not yet returned by the encoder.
    std::mutex mutex;  ///< Guards the state below.
    std::condition_variable cv;  ///< Signaled when a frame leaves the pending list or the state changes.
    std::deque<std::unique_ptr<pending_frame_t>> pending;  ///< Submitted frames, oldest first.
    bool failed = false;  ///< Whether a frame failed; later submissions and outputs are refused.
    bool discarding = false;  ///< Whether the session is being torn down; outputs are dropped.
    bool delivered_any = false;  ///< Whether a frame has reached its sink.
    bool need_idr = false;  ///< Whether the next submission must be an IDR frame.
  };
}  // namespace platf::vt
