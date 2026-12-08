/**
 * @file src/platform/macos/vt_encoder.mm
 * @brief Definitions for the native VideoToolbox encoder on macOS.
 *
 * Encodes captured CVPixelBuffers directly through a VTCompressionSession. Submission returns once the frame
 * is queued, with a small number of frames in flight, and the output callback hands each encoded frame to the
 * sink submitted with it. Frame reordering is off, so frames come back in submission order with exactly one
 * output per frame index.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

// platform includes
#include <CoreMedia/CoreMedia.h>
#include <VideoToolbox/VideoToolbox.h>

// local includes
#include "src/logging.h"
#include "src/platform/macos/av_img_t.h"
#include "src/platform/macos/vt_encoder.h"
#include "src/utility.h"
#include "src/video.h"

namespace {
  using namespace std::literals;

  /**
   * @brief Captured frame kept alive while VideoToolbox encodes it.
   *
   * Capture recycles the surfaces it hands out once they are released. Members are destroyed in
   * reverse order, so the pixel buffer unlocks before the sample buffer that owns it is released.
   */
  struct retained_frame_t {
    std::shared_ptr<platf::av_sample_buf_t> sample_buffer;  ///< Sample buffer that owns the pixel buffer.
    std::shared_ptr<platf::av_pixel_buf_t> pixel_buffer;  ///< Pixel buffer being encoded.
  };

  /**
   * @brief Wrapper around a VTCompressionSession that keeps a bounded number of frames in flight.
   */
  class vt_compression_session_t {
  public:
    ~vt_compression_session_t() {
      if (session) {
        if (tracker) {
          // Frames still in flight are dropped rather than sent: the stream may already be gone, and a
          // replacement session starts on an IDR frame.
          tracker->discard();
        }
        VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        // Guarantees no output callbacks after return
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
      }
    }

    /**
     * @brief Create and configure the compression session.
     *
     * @param codec CoreMedia codec type to encode.
     * @param config Client stream configuration negotiated for this session.
     * @param colorspace Colorimetry information used for encoding.
     * @return True when the session is ready to encode.
     */
    bool init(CMVideoCodecType codec, const video::config_t &config, const video::sunshine_colorspace_t &colorspace) {
      width = config.width;
      height = config.height;

#if defined(__arm64__) || defined(__aarch64__)
      constexpr bool arm64 = true;
#else
      constexpr bool arm64 = false;
#endif
      const bool try_low_latency = platf::vt::try_low_latency(codec, arm64);
      bool low_latency = try_low_latency && create_session(codec, config, true);
      if (!low_latency && !create_session(codec, config, false)) {
        BOOST_LOG(error) << "VideoToolbox could not create a compression session"sv;
        return false;
      }
      if (try_low_latency && !low_latency) {
        BOOST_LOG(info) << "VideoToolbox low-latency rate control is unavailable; using standard rate control"sv;
      }
      BOOST_LOG(info) << "VideoToolbox session uses "sv << (low_latency ? "low-latency"sv : "standard"sv) << " rate control"sv;

      set_property(kVTCompressionPropertyKey_RealTime, config::video.vt.vt_realtime ? kCFBooleanTrue : kCFBooleanFalse, "RealTime"sv);
      set_property(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse, "AllowFrameReordering"sv);
      if (codec == kCMVideoCodecType_H264) {
        if (low_latency) {
          // Low-latency H.264 sessions mark pictures as long-term references by default; some
          // client hardware decoders mishandle that and freeze, so keep to short-term references.
          // The standard encoder does not use long-term references and rejects the property.
          set_property(kVTCompressionPropertyKey_EnableLTR, kCFBooleanFalse, "EnableLTR"sv);
        }
        if (const auto entropy_mode = platf::vt::h264_entropy_mode(config::video.vt.vt_coder)) {
          set_property(kVTCompressionPropertyKey_H264EntropyMode, entropy_mode, "H264EntropyMode"sv);
        }
      }

      CFStringRef profile;
      if (codec == kCMVideoCodecType_HEVC) {
        profile = colorspace.bit_depth == 10 ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel;
      } else {
        profile = kVTProfileLevel_H264_High_AutoLevel;
      }
      if (!set_property(kVTCompressionPropertyKey_ProfileLevel, profile, "ProfileLevel"sv) && colorspace.bit_depth == 10) {
        // 10-bit output without the Main10 profile would be broken
        return false;
      }

      // Honor the host-side bitrate ceiling, matching the avcodec path
      const int bitrate_kbps = config::video.max_bitrate > 0 ? std::min(config.bitrate, config::video.max_bitrate) : config.bitrate;
      const auto rate = platf::vt::rate_control(codec, arm64, low_latency, config.width, config.height, config.framerate, bitrate_kbps);
      timescale = rate.timescale;
      tracker = std::make_unique<platf::vt::frame_tracker_t>(rate.max_frames_in_flight);
      if (timescale != config.framerate) {
        BOOST_LOG(info) << "VideoToolbox session timeline runs at "sv << timescale << " fps for a "sv << config.framerate << " fps stream"sv;
      }
      set_int64_property(kVTCompressionPropertyKey_AverageBitRate, rate.average_bit_rate, "AverageBitRate"sv);
      // No DataRateLimits under low-latency rate control: with a hard byte window it drops frames
      // that would exceed it (e.g. full-screen changes at 4K120). Without it, AverageBitRate still
      // steers the rate and oversized frames cost quality on later frames instead of a drop.
      if (rate.data_rate_limit > 0) {
        set_data_rate_limit(rate.data_rate_limit);
      }
      if (rate.expected_frame_rate != timescale) {
        BOOST_LOG(info) << "VideoToolbox H.264 expected frame rate capped at "sv << rate.expected_frame_rate << " (level 5.2 limit for "sv
                        << config.width << 'x' << config.height << ")"sv;
      }
      set_int_property(kVTCompressionPropertyKey_ExpectedFrameRate, rate.expected_frame_rate, "ExpectedFrameRate"sv);
      set_int_property(kVTCompressionPropertyKey_MaxKeyFrameInterval, std::numeric_limits<int>::max(), "MaxKeyFrameInterval"sv);
      apply_colorspace(colorspace);

      const auto prepare_status = VTCompressionSessionPrepareToEncodeFrames(session);
      if (prepare_status != noErr) {
        BOOST_LOG(warning) << "VTCompressionSessionPrepareToEncodeFrames failed: "sv << prepare_status;
      }
      return true;
    }

    /**
     * @brief Submit one frame for encoding.
     *
     * Blocks while the session already holds as many frames as it keeps in flight, and until the
     * first frame of the session is encoded, so a new session reports failure before it is used.
     * The encoded frame reaches the sink from the output callback.
     *
     * @param sample_buffer Sample buffer that owns the pixel buffer; kept alive until the frame is encoded.
     * @param pixel_buffer Captured pixel buffer to encode; kept alive until the frame is encoded.
     * @param frame_index Monotonic frame index assigned by the video pipeline.
     * @param force_idr Whether the frame must be encoded as an IDR frame.
     * @param sink Receives the encoded frame.
     * @return False when this or an earlier frame failed to encode.
     */
    bool encode(std::shared_ptr<platf::av_sample_buf_t> sample_buffer, std::shared_ptr<platf::av_pixel_buf_t> pixel_buffer, uint64_t frame_index, bool force_idr, platf::vt_frame_sink_t sink) {
      if (!session || !tracker) {
        return false;
      }

      CVPixelBufferRef image = pixel_buffer->buf;
      if (CVPixelBufferGetWidth(image) != (size_t) width || CVPixelBufferGetHeight(image) != (size_t) height) {
        BOOST_LOG(error) << "VideoToolbox captured frame is "sv << CVPixelBufferGetWidth(image) << 'x' << CVPixelBufferGetHeight(image)
                         << " but the session expects "sv << width << 'x' << height;
        return false;
      }

      auto retained = std::make_shared<retained_frame_t>(retained_frame_t {std::move(sample_buffer), std::move(pixel_buffer)});
      const auto *frame = tracker->add({frame_index, force_idr, std::move(sink), std::move(retained)}, 1s);
      if (!frame) {
        return false;
      }

      CFDictionaryRef frame_options = nullptr;
      if (frame->force_idr) {
        CFMutableDictionaryRef options = CFDictionaryCreateMutable(kCFAllocatorDefault, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(options, kVTEncodeFrameOptionKey_ForceKeyFrame, kCFBooleanTrue);
        frame_options = options;
      }
      // The output callback may run, and free the pending frame, before this call returns.
      VTEncodeInfoFlags info_flags = 0;
      const auto encode_status = VTCompressionSessionEncodeFrame(session, image, CMTimeMake(frame_index, timescale), kCMTimeInvalid, frame_options, const_cast<platf::vt::frame_tracker_t::pending_frame_t *>(frame), &info_flags);
      if (frame_options) {
        CFRelease(frame_options);
      }

      if (encode_status != noErr) {
        BOOST_LOG(error) << "VTCompressionSessionEncodeFrame failed: "sv << encode_status;
      } else if (info_flags & kVTEncodeInfo_FrameDropped) {
        BOOST_LOG(error) << "VideoToolbox dropped a frame during submission"sv;
      }
      return tracker->submitted(frame, encode_status == noErr && !(info_flags & kVTEncodeInfo_FrameDropped), 1s);
    }

  private:
    static void output_callback(void *refcon, void *source_frame_refcon, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample_buffer) {
      auto self = static_cast<vt_compression_session_t *>(refcon);
      self->tracker->complete(source_frame_refcon, [self, status, flags, sample_buffer]() -> std::optional<platf::vt::frame_tracker_t::output_t> {
        return self->read_output(status, flags, sample_buffer);
      });
    }

    /**
     * @brief Read one callback's encoded output.
     *
     * Runs under the tracker's lock, so callbacks are serialized here.
     *
     * @param status Encode status reported to the callback.
     * @param flags Encode info flags reported to the callback.
     * @param sample_buffer Encoded sample, or null when the frame was dropped.
     * @return The output, or nothing when the frame failed or was dropped.
     */
    std::optional<platf::vt::frame_tracker_t::output_t> read_output(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample_buffer) {
      if (status != noErr) {
        BOOST_LOG(error) << "VideoToolbox encode failed: "sv << status;
        return std::nullopt;
      }
      if ((flags & kVTEncodeInfo_FrameDropped) || !sample_buffer) {
        // A dropped frame would leave a gap in the frame index sequence, which the
        // client treats as fatal, so the session is torn down and recreated instead.
        BOOST_LOG(error) << "VideoToolbox dropped a frame"sv;
        return std::nullopt;
      }

      platf::vt::frame_tracker_t::output_t output;
      output.idr = true;
      CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample_buffer, false);
      if (attachments && CFArrayGetCount(attachments) > 0) {
        auto dict = (CFDictionaryRef) CFArrayGetValueAtIndex(attachments, 0);
        auto not_sync = (CFBooleanRef) CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync);
        output.idr = !not_sync || !CFBooleanGetValue(not_sync);
      }

      // New parameter sets on a non-IDR frame would never reach the client, which only
      // receives them prepended to IDR frames.
      CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample_buffer);
      if (!output.idr && last_format && format != last_format) {
        BOOST_LOG(warning) << "VideoToolbox format description changed without a keyframe, forcing IDR"sv;
        output.request_idr = true;
      }
      last_format = format;

      if (!platf::vt::append_annexb(sample_buffer, output.idr, output.data)) {
        return std::nullopt;
      }
      frame_size_logger.collect_and_log(output.data.size() / 1000.);
      return output;
    }

    /**
     * @brief Try to create a hardware compression session.
     *
     * @param codec CoreMedia codec type to encode.
     * @param config Client stream configuration negotiated for this session.
     * @param low_latency Whether to request low-latency rate control.
     * @return True when the session was created.
     */
    bool create_session(CMVideoCodecType codec, const video::config_t &config, bool low_latency) {
      CFMutableDictionaryRef specification = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
      // VideoToolbox's software encoder is far slower than Sunshine's own software encoder, so
      // fail without hardware and let encoder selection fall back to that instead.
      CFDictionarySetValue(specification, kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
      if (low_latency) {
        CFDictionarySetValue(specification, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, kCFBooleanTrue);
      }

      const auto status = VTCompressionSessionCreate(kCFAllocatorDefault, config.width, config.height, codec, specification, nullptr, nullptr, output_callback, this, &session);
      CFRelease(specification);
      if (status != noErr || !session) {
        BOOST_LOG(warning) << "VTCompressionSessionCreate failed (low latency: "sv << low_latency << "): "sv << status;
        session = nullptr;
        return false;
      }
      return true;
    }

    /**
     * @brief Limit the encoded data to a number of bytes per second.
     *
     * @param bytes_per_second Maximum encoded bytes in any one-second window.
     */
    void set_data_rate_limit(std::int64_t bytes_per_second) {
      constexpr std::int64_t one_second = 1;
      CFNumberRef bytes = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &bytes_per_second);
      CFNumberRef seconds = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &one_second);
      const void *values[] = {bytes, seconds};
      CFArrayRef limits = CFArrayCreate(kCFAllocatorDefault, values, 2, &kCFTypeArrayCallBacks);
      set_property(kVTCompressionPropertyKey_DataRateLimits, limits, "DataRateLimits"sv);
      CFRelease(limits);
      CFRelease(seconds);
      CFRelease(bytes);
    }

    bool set_property(CFStringRef key, CFTypeRef value, std::string_view name) {
      const auto status = VTSessionSetProperty(session, key, value);
      if (status != noErr) {
        BOOST_LOG(warning) << "VideoToolbox rejected "sv << name << ": "sv << status;
        return false;
      }
      return true;
    }

    bool set_int_property(CFStringRef key, int value, std::string_view name) {
      CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &value);
      const auto ok = set_property(key, number, name);
      CFRelease(number);
      return ok;
    }

    bool set_int64_property(CFStringRef key, std::int64_t value, std::string_view name) {
      CFNumberRef number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &value);
      const auto ok = set_property(key, number, name);
      CFRelease(number);
      return ok;
    }

    void apply_colorspace(const video::sunshine_colorspace_t &colorspace) {
      CFStringRef primaries;
      CFStringRef transfer;
      CFStringRef matrix;
      switch (colorspace.colorspace) {
        case video::colorspace_e::rec601:
          primaries = kCVImageBufferColorPrimaries_SMPTE_C;
          transfer = kCVImageBufferTransferFunction_ITU_R_709_2;
          matrix = kCVImageBufferYCbCrMatrix_ITU_R_601_4;
          break;
        case video::colorspace_e::rec709:
          primaries = kCVImageBufferColorPrimaries_ITU_R_709_2;
          transfer = kCVImageBufferTransferFunction_ITU_R_709_2;
          matrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2;
          break;
        case video::colorspace_e::bt2020sdr:
          primaries = kCVImageBufferColorPrimaries_ITU_R_2020;
          transfer = kCVImageBufferTransferFunction_ITU_R_709_2;
          matrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
          break;
        case video::colorspace_e::bt2020:
          primaries = kCVImageBufferColorPrimaries_ITU_R_2020;
          transfer = kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ;
          matrix = kCVImageBufferYCbCrMatrix_ITU_R_2020;
          break;
      }
      set_property(kVTCompressionPropertyKey_ColorPrimaries, primaries, "ColorPrimaries"sv);
      set_property(kVTCompressionPropertyKey_TransferFunction, transfer, "TransferFunction"sv);
      set_property(kVTCompressionPropertyKey_YCbCrMatrix, matrix, "YCbCrMatrix"sv);
    }

    VTCompressionSessionRef session = nullptr;
    int width = 0;
    int height = 0;
    int timescale = 60;  ///< Session frames per second; frame indices are stamped on this timeline.

    std::unique_ptr<platf::vt::frame_tracker_t> tracker;  ///< Frames in flight; created once the rate settings are known.
    logging::min_max_avg_periodic_logger<double> frame_size_logger = {debug, "VideoToolbox: encoded frame sizes in kB", ""};  ///< Periodic encoded frame size statistics.
    // Pointer identity only, never dereferenced; used to notice mid-stream parameter set changes
    CMFormatDescriptionRef last_format = nullptr;
  };

  /**
   * @brief Native VideoToolbox encode device bound to a macOS capture pipeline.
   */
  class vt_encode_device final: public platf::vt_encode_device_t {
  public:
    /**
     * @brief Bind the device to the capture display and select the capture pixel format.
     *
     * @param pix_fmt Sunshine pixel format to capture and encode.
     * @param resolution_fn Callback that resizes the capture output.
     * @param pixel_format_fn Callback that selects the capture pixel format.
     * @return 0 on success.
     */
    int init(platf::pix_fmt_e pix_fmt, platf::vt::resolution_fn_t resolution_fn, const platf::vt::pixel_format_fn_t &pixel_format_fn) {
      this->resolution_fn = std::move(resolution_fn);
      // Must happen before capture starts; the capture backend snapshots it when the stream is created
      pixel_format_fn(pix_fmt == platf::pix_fmt_e::p010 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
      return 0;
    }

    bool init_encoder(const video::config_t &client_config, const video::sunshine_colorspace_t &colorspace) override {
      if (client_config.videoFormat == 2) {
        BOOST_LOG(info) << "VideoToolbox encoder doesn't support AV1"sv;
        return false;
      }
      if (client_config.videoFormat == 0 && colorspace.bit_depth == 10) {
        BOOST_LOG(error) << "VideoToolbox encoder doesn't support 10-bit H.264"sv;
        return false;
      }

      resolution_fn(client_config.width, client_config.height);

      session = std::make_unique<vt_compression_session_t>();
      const CMVideoCodecType codec = client_config.videoFormat == 1 ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
      if (!session->init(codec, client_config, colorspace)) {
        session.reset();
        return false;
      }
      return true;
    }

    int convert(platf::img_t &img) override {
      auto av_img = (platf::av_img_t *) &img;
      if (!av_img->pixel_buffer || !av_img->pixel_buffer->buf) {
        return -1;
      }

      // Hold the latest frame, which may be submitted more than once while the screen is still;
      // each submission also keeps it alive until VideoToolbox is done with it, since the img_t
      // pool recycles the image (and releases its buffers) at any time.
      // Release order matters: the old pixel buffer must unlock (av_pixel_buf_t dtor)
      // before the old sample buffer that owns it is released.
      pixel_buffer = av_img->pixel_buffer;
      sample_buffer = av_img->sample_buffer;
      return 0;
    }

    bool encode_frame(uint64_t frame_index, bool force_idr, platf::vt_frame_sink_t sink) override {
      if (!session || !pixel_buffer) {
        return false;
      }
      return session->encode(sample_buffer, pixel_buffer, frame_index, force_idr, std::move(sink));
    }

  private:
    platf::vt::resolution_fn_t resolution_fn;
    std::unique_ptr<vt_compression_session_t> session;
    std::shared_ptr<platf::av_sample_buf_t> sample_buffer;
    std::shared_ptr<platf::av_pixel_buf_t> pixel_buffer;
  };
}  // namespace

namespace platf::vt {
  bool append_annexb(CMSampleBufferRef sample_buffer, bool idr, std::vector<uint8_t> &out) {
    constexpr uint8_t start_code[] = {0, 0, 0, 1};
    const auto start_size = out.size();
    auto restore_out = util::fail_guard([&]() {
      out.resize(start_size);
    });

    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample_buffer);
    if (!format) {
      BOOST_LOG(error) << "VideoToolbox sample buffer has no format description"sv;
      return false;
    }
    const bool hevc = CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC;

    size_t parameter_set_count = 0;
    int nal_length_size = 4;
    {
      const uint8_t *ps = nullptr;
      size_t ps_size = 0;
      const auto status = hevc ?
                            CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, &ps, &ps_size, &parameter_set_count, &nal_length_size) :
                            CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, &ps, &ps_size, &parameter_set_count, &nal_length_size);
      if (status != noErr) {
        BOOST_LOG(error) << "VideoToolbox parameter set query failed: "sv << status;
        return false;
      }
    }

    if (idr) {
      for (size_t i = 0; i < parameter_set_count; ++i) {
        const uint8_t *ps = nullptr;
        size_t ps_size = 0;
        const auto status = hevc ?
                              CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &ps, &ps_size, nullptr, nullptr) :
                              CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &ps, &ps_size, nullptr, nullptr);
        if (status != noErr || !ps_size) {
          BOOST_LOG(error) << "VideoToolbox parameter set "sv << i << " query failed: "sv << status;
          return false;
        }
        if (i == 0) {
          const int nal_type = hevc ? ((ps[0] >> 1) & 0x3f) : (ps[0] & 0x1f);
          const int expected = hevc ? 32 : 7;  // Moonlight requires VPS-first (HEVC) / SPS-first (H.264) IDR frames
          if (nal_type != expected) {
            BOOST_LOG(error) << "VideoToolbox emitted unexpected leading parameter set NAL type "sv << nal_type;
          }
        }
        out.insert(out.end(), std::begin(start_code), std::end(start_code));
        out.insert(out.end(), ps, ps + ps_size);
      }
    }

    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample_buffer);
    if (!block) {
      BOOST_LOG(error) << "VideoToolbox sample buffer has no data buffer"sv;
      return false;
    }

    char *data = nullptr;
    size_t contiguous_length = 0;
    size_t total_length = 0;
    CMBlockBufferRef contiguous = nullptr;
    auto status = CMBlockBufferGetDataPointer(block, 0, &contiguous_length, &total_length, &data);
    if (status != kCMBlockBufferNoErr || contiguous_length < total_length) {
      if (CMBlockBufferCreateContiguous(kCFAllocatorDefault, block, nullptr, nullptr, 0, 0, 0, &contiguous) != kCMBlockBufferNoErr) {
        BOOST_LOG(error) << "VideoToolbox block buffer could not be made contiguous"sv;
        return false;
      }
      status = CMBlockBufferGetDataPointer(contiguous, 0, &contiguous_length, &total_length, &data);
      if (status != kCMBlockBufferNoErr || contiguous_length < total_length) {
        CFRelease(contiguous);
        BOOST_LOG(error) << "VideoToolbox contiguous block buffer access failed: "sv << status;
        return false;
      }
    }

    bool ok = true;
    size_t offset = 0;
    while (offset + nal_length_size <= total_length) {
      uint64_t nal_length = 0;
      for (int i = 0; i < nal_length_size; ++i) {
        nal_length = (nal_length << 8) | (uint8_t) data[offset + i];
      }
      offset += nal_length_size;
      if (!nal_length || nal_length > total_length - offset) {
        ok = false;
        break;
      }
      out.insert(out.end(), std::begin(start_code), std::end(start_code));
      out.insert(out.end(), data + offset, data + offset + nal_length);
      offset += nal_length;
    }
    if (offset != total_length) {
      ok = false;
    }
    if (!ok) {
      BOOST_LOG(error) << "VideoToolbox produced a malformed AVCC bitstream"sv;
    }
    if (contiguous) {
      CFRelease(contiguous);
    }
    if (ok) {
      restore_out.disable();
    }
    return ok;
  }

  bool try_low_latency(CMVideoCodecType codec, bool arm64) {
    return codec == kCMVideoCodecType_H264 && !arm64;
  }

  rate_control_t rate_control(CMVideoCodecType codec, bool arm64, bool low_latency, int width, int height, int framerate, int bitrate_kbps) {
    const std::int64_t bits_per_second = static_cast<std::int64_t>(bitrate_kbps) * 1000;
    // The standard encoder overlaps consecutive frames: at 3840x2160 on an M3 Pro, two in flight
    // sustain about 95 fps where one at a time sustains about 73, and while the rest of the system is
    // busy compositing and capturing, one at a time falls short of 60. A deeper queue only adds latency.
    constexpr int standard_frames_in_flight = 2;
    if (low_latency) {
      // The low-latency encoder works on one frame at a time, so a second frame would only wait.
      return {framerate, expected_frame_rate(codec, width, height, framerate), bits_per_second, 0, 1};
    }
    if (!arm64) {
      // Standard rate control treats AverageBitRate as a long-term target, so bound each second
      // to the bitrate, matching what the avcodec path requested for these sessions.
      return {framerate, expected_frame_rate(codec, width, height, framerate), bits_per_second, bits_per_second / 8, standard_frames_in_flight};
    }

    constexpr int session_rate_multiplier = 2;
    const int session_rate = framerate * session_rate_multiplier;
    const std::int64_t session_bits_per_second = bits_per_second * session_rate_multiplier;
    return {session_rate, expected_frame_rate(codec, width, height, session_rate), session_bits_per_second, session_bits_per_second * 3 / 2 / 8, standard_frames_in_flight};
  }

  CFStringRef h264_entropy_mode(int coder) {
    switch (coder) {
      case 1:
        return kVTH264EntropyMode_CABAC;
      case 2:
        return kVTH264EntropyMode_CAVLC;
      default:
        return nullptr;
    }
  }

  int expected_frame_rate(CMVideoCodecType codec, int width, int height, int framerate) {
    if (codec != kCMVideoCodecType_H264 || width <= 0 || height <= 0) {
      return framerate;
    }

    // H.264 level 5.2 MaxMBPS (macroblocks per second), Table A-1
    constexpr std::int64_t max_macroblocks_per_second = 2073600;
    const std::int64_t macroblocks_per_frame = static_cast<std::int64_t>((width + 15) / 16) * ((height + 15) / 16);
    const auto level_limit = static_cast<int>(std::max<std::int64_t>(1, max_macroblocks_per_second / macroblocks_per_frame));
    return std::min(framerate, level_limit);
  }

  std::unique_ptr<vt_encode_device_t> make_encode_device(pix_fmt_e pix_fmt, resolution_fn_t resolution_fn, const pixel_format_fn_t &pixel_format_fn) {
    if (pix_fmt != pix_fmt_e::nv12 && pix_fmt != pix_fmt_e::p010) {
      BOOST_LOG(error) << "Unsupported pixel format for the VideoToolbox encoder"sv;
      return nullptr;
    }

    auto device = std::make_unique<::vt_encode_device>();
    if (device->init(pix_fmt, std::move(resolution_fn), pixel_format_fn)) {
      return nullptr;
    }
    return device;
  }

  frame_tracker_t::frame_tracker_t(std::size_t max_frames_in_flight):
      max_frames_in_flight {std::max<std::size_t>(max_frames_in_flight, 1)} {
  }

  const frame_tracker_t::pending_frame_t *frame_tracker_t::add(pending_frame_t frame, std::chrono::milliseconds timeout) {
    std::unique_lock lock {mutex};
    if (!cv.wait_for(lock, timeout, [this] {
          return failed || pending.size() < max_frames_in_flight;
        })) {
      BOOST_LOG(error) << "VideoToolbox encode timed out"sv;
      failed = true;
      cv.notify_all();
      return nullptr;
    }
    if (failed) {
      return nullptr;
    }
    if (need_idr) {
      frame.force_idr = true;
    }
    pending.push_back(std::make_unique<pending_frame_t>(std::move(frame)));
    return pending.back().get();
  }

  bool frame_tracker_t::submitted(const pending_frame_t *frame, bool accepted, std::chrono::milliseconds first_frame_timeout) {
    std::unique_lock lock {mutex};
    if (!accepted) {
      // A frame VideoToolbox never encodes leaves a gap, so nothing after it may reach the client.
      failed = true;
      bool was_oldest;
      take(frame, was_oldest);
      cv.notify_all();
      return false;
    }
    if (!delivered_any && !cv.wait_for(lock, first_frame_timeout, [this] {
          return failed || delivered_any;
        })) {
      BOOST_LOG(error) << "VideoToolbox encode timed out"sv;
      failed = true;
      cv.notify_all();
    }
    return !failed;
  }

  void frame_tracker_t::complete(const void *source_frame_refcon, const read_output_fn_t &read_output) {
    std::lock_guard lg {mutex};
    bool was_oldest;
    auto frame = take(source_frame_refcon, was_oldest);
    cv.notify_all();
    if (!frame || failed || discarding) {
      // Dropped at teardown, or after an earlier failure: a later frame would leave a gap the
      // client could not recover from without the IDR frame a replacement session starts with.
      return;
    }
    if (!was_oldest) {
      // An earlier frame is still pending and may yet fail, so this one can't be sent ahead of it.
      BOOST_LOG(error) << "VideoToolbox returned frame "sv << frame->frame_index << " ahead of frame "sv << pending.front()->frame_index;
      failed = true;
      return;
    }

    auto output = read_output();
    if (!output) {
      failed = true;
      return;
    }
    if (frame->force_idr && !output->idr) {
      BOOST_LOG(error) << "VideoToolbox did not honor the IDR request"sv;
    }
    if (output->idr) {
      need_idr = false;
    }
    if (output->request_idr) {
      need_idr = true;
    }
    delivered_any = true;
    frame->sink(vt_encoded_frame {std::move(output->data), frame->frame_index, output->idr});
  }

  void frame_tracker_t::discard() {
    std::lock_guard lg {mutex};
    discarding = true;
    cv.notify_all();
  }

  std::unique_ptr<frame_tracker_t::pending_frame_t> frame_tracker_t::take(const void *source_frame_refcon, bool &was_oldest) {
    const auto it = std::find_if(pending.begin(), pending.end(), [source_frame_refcon](const auto &frame) {
      return frame.get() == source_frame_refcon;
    });
    was_oldest = it == pending.begin();
    if (it == pending.end()) {
      return nullptr;
    }
    auto frame = std::move(*it);
    pending.erase(it);
    return frame;
  }
}  // namespace platf::vt
