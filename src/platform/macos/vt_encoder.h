/**
 * @file src/platform/macos/vt_encoder.h
 * @brief Declarations for the native VideoToolbox encoder on macOS.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <memory>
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
   * @brief Convert one encoded sample buffer from AVCC framing to an Annex-B elementary stream.
   *
   * On IDR frames the parameter sets held out-of-band in the format description are emitted
   * first (H.264: SPS, PPS; HEVC: VPS, SPS, PPS), because Moonlight identifies IDR frames by
   * the leading parameter-set NAL and decodes each packet as a self-contained frame.
   *
   * @param sample_buffer Encoded sample buffer delivered by the compression session.
   * @param idr Whether the sample buffer holds a sync (IDR) frame.
   * @param out Vector that receives the Annex-B bytes; left unchanged when conversion fails.
   * @return True when the complete frame was converted.
   */
  bool append_annexb(CMSampleBufferRef sample_buffer, bool idr, std::vector<uint8_t> &out);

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
   * @brief Create a native VideoToolbox encode device bound to the capture display.
   *
   * @param pix_fmt Sunshine pixel format to capture and encode.
   * @param resolution_fn Callback that resizes the capture output.
   * @param pixel_format_fn Callback that selects the capture pixel format; invoked before capture starts.
   * @return Constructed encode device object, or null on failure.
   */
  std::unique_ptr<vt_encode_device_t> make_encode_device(pix_fmt_e pix_fmt, resolution_fn_t resolution_fn, const pixel_format_fn_t &pixel_format_fn);
}  // namespace platf::vt
