/**
 * @file src/video.cpp
 * @brief Definitions for video.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <deque>
#include <list>
#include <thread>
#include <utility>

// lib includes
#include <boost/pointer_cast.hpp>

extern "C" {
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#if !defined(_WIN32) && !defined(__APPLE__)
  #include <ffnvcodec/nvEncodeAPI.h>
#endif
}

// local includes
#include "cbs.h"
#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "input.h"
#include "logging.h"
#include "nvenc/nvenc_encoder.h"
#include "platform/common.h"
#include "sync.h"
#include "video.h"
#include "video_capture_groups.h"

#ifdef _WIN32
extern "C" {
  #include <libavutil/hwcontext_d3d11va.h>
}
#endif

using namespace std::literals;

namespace video {

  bool allow_encoder_probing(const std::vector<display_device::EnumeratedDevice> &devices) {
    // If there are no devices, then either the API is not working correctly or OS does not support the lib.
    // Either way we should not block the probing in this case as we can't tell what's wrong.
    if (devices.empty()) {
      return true;
    }

#ifdef _WIN32
    // Since Windows 11 24H2, it is possible that there will be no active devices present
    // for some reason (probably a bug). Trying to probe encoders in such a state locks/breaks the DXGI
    // and also the display device for Windows. So we must have at least 1 active device.
    const bool at_least_one_device_is_active = std::ranges::any_of(devices, [](const auto &device) {
      // If device has additional info, it is active.
      return static_cast<bool>(device.m_info);
    });

    if (at_least_one_device_is_active) {
      return true;
    }

    BOOST_LOG(error) << "No display devices are active at the moment! Cannot probe the encoders.";
    return false;
#else
    // A sleeping display enumerates as inactive on other platforms, and the wake-up call
    // lives in platf::display(), which probing must reach for the display to ever wake.
    return true;
#endif
  }

  namespace {
    /**
     * @brief Identify the legacy video formats supported for compatibility clients.
     *
     * @param video_format Requested GameStream video codec identifier.
     * @return Whether the format is MPEG-2 or H.263+.
     */
    bool is_legacy_video_format(int video_format) {
      return video_format == format_mpeg2 || video_format == format_h263p;
    }
  }  // namespace

  /**
   * @brief Release context resources.
   */
  void free_ctx(AVCodecContext *ctx) {
    avcodec_free_context(&ctx);
  }

  /**
   * @brief Release an FFmpeg frame allocated by the capture or conversion backend.
   */
  void free_frame(AVFrame *frame) {
    av_frame_free(&frame);
  }

  /**
   * @brief Release a backend buffer allocated for capture or conversion.
   */
  void free_buffer(AVBufferRef *ref) {
    av_buffer_unref(&ref);
  }

  namespace nv {

    /**
     * @brief Enumerates supported profile h264 options.
     */
    enum class profile_h264_e : int {
      high = 2,  ///< High profile
      high_444p = 3,  ///< High 4:4:4 Predictive profile
    };

    /**
     * @brief Enumerates supported profile HEVC options.
     */
    enum class profile_hevc_e : int {
      main = 0,  ///< Main profile
      main_10 = 1,  ///< Main 10 profile
      rext = 2,  ///< Rext profile
    };

  }  // namespace nv

  namespace qsv {

    /**
     * @brief Enumerates supported profile h264 options.
     */
    enum class profile_h264_e : int {
      high = 100,  ///< High profile
      high_444p = 244,  ///< High 4:4:4 Predictive profile
    };

    /**
     * @brief Enumerates supported profile HEVC options.
     */
    enum class profile_hevc_e : int {
      main = 1,  ///< Main profile
      main_10 = 2,  ///< Main 10 profile
      rext = 4,  ///< RExt profile
    };

    /**
     * @brief Enumerates supported profile AV1 options.
     */
    enum class profile_av1_e : int {
      main = 1,  ///< Main profile
      high = 2,  ///< High profile
    };

  }  // namespace qsv

  int select_h264_profile(std::string_view encoder_name, const config_t &config, int amd_coder) {
    if (config.chromaSamplingType == 1) {
      return AV_PROFILE_H264_HIGH_444_PREDICTIVE;
    }

    if (encoder_name == "h264_amf"sv && amd_coder == std::to_underlying(amf::coder_e::cavlc)) {
      return AV_PROFILE_H264_CONSTRAINED_BASELINE;
    }

    return AV_PROFILE_H264_HIGH;
  }

  /**
   * @brief Resolve a client-requested dynamic range against probed encoder capabilities.
   *
   * @param encoder Selected encoder and its probed codec capabilities.
   * @param config Client-requested stream configuration.
   * @return Effective stream configuration, downgraded to SDR when HDR is unsupported.
   */
  config_t resolve_dynamic_range(const encoder_t &encoder, config_t config) {
    if (!config.dynamicRange) {
      return config;
    }

    const auto &video_format = encoder.codec_from_config(config);
    const auto capability = config.chromaSamplingType == 1 ?
                              encoder_t::DYNAMIC_RANGE_YUV444 :
                              encoder_t::DYNAMIC_RANGE;
    if (video_format[capability]) {
      return config;
    }

    const auto mode = config.chromaSamplingType == 1 ? "YUV 4:4:4 dynamic range"sv : "dynamic range"sv;
    BOOST_LOG(warning) << video_format.name << ": "sv << mode << " not supported, falling back to SDR"sv;
    config.dynamicRange = 0;
    return config;
  }

  /**
   * @brief Create an FFmpeg hardware device buffer for D3D11VA input.
   *
   * @param encode_device Encode device.
   * @return Hardware buffer on success, or an error code on failure.
   */
  util::Either<avcodec_buffer_t, int> dxgi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  /**
   * @brief Create an FFmpeg hardware device buffer for VA-API input.
   *
   * @param encode_device Encode device.
   * @return Hardware buffer on success, or an error code on failure.
   */
  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  /**
   * @brief Create an FFmpeg hardware device buffer for CUDA input.
   *
   * @param encode_device Encode device.
   * @return Hardware buffer on success, or an error code on failure.
   */
  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  /**
   * @brief Create an FFmpeg hardware device buffer for Vulkan input.
   *
   * @return Hardware buffer on success, or an error code on failure.
   */
  util::Either<avcodec_buffer_t, int> vulkan_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);

  int avcodec_software_encode_device_t::convert(platf::img_t &img) {
    // If we need to add aspect ratio padding, we need to scale into an intermediate output buffer
    bool requires_padding = (sw_frame->width != sws_output_frame->width || sw_frame->height != sws_output_frame->height);

    // Detect the actual capture pixel format. PipeWire-based captures (KWin
    // screencast / XDG portal) deliver NV12 with 1 byte per pixel, while
    // KMS/DMABUF captures deliver BGR0 (4 bytes per pixel). The capture
    // backend reports bytes per pixel in img.pixel_pitch; fall back to the row
    // pitch heuristic when it is unavailable.
    const auto pixel_pitch = img.pixel_pitch > 0 ? img.pixel_pitch : (img.row_pitch / std::max(img.width, 1));
    const auto input_fmt = (pixel_pitch == 1) ? AV_PIX_FMT_NV12 : AV_PIX_FMT_BGR0;

    // The sws context is created with the default BGR0 source format;
    // recreate it once if the capture is actually NV12.
    if (input_fmt != sws_src_format) {
      sws_src_format = input_fmt;
      if (reinit_sws(input_fmt) < 0) {
        return -1;
      }
      // The colorspace details were applied to the previous sws context.
      apply_colorspace();
    }

    // Setup the input frame using the caller's img_t
    sws_input_frame->data[0] = img.data;
    sws_input_frame->linesize[0] = img.row_pitch;
    if (input_fmt == AV_PIX_FMT_NV12) {
      sws_input_frame->data[1] = img.data + static_cast<std::size_t>(img.row_pitch) * img.height;
      sws_input_frame->linesize[1] = img.row_pitch;
    } else {
      sws_input_frame->data[1] = nullptr;
      sws_input_frame->linesize[1] = 0;
    }
    sws_input_frame->data[2] = nullptr;
    sws_input_frame->linesize[2] = 0;
    sws_input_frame->data[3] = nullptr;
    sws_input_frame->linesize[3] = 0;

    // Perform color conversion and scaling to the final size
    auto status = sws_scale_frame(sws.get(), requires_padding ? sws_output_frame.get() : sw_frame.get(), sws_input_frame.get());
    if (status < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
      BOOST_LOG(error) << "Couldn't scale frame: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    // If we require aspect ratio padding, copy the output frame into the final padded frame
    if (requires_padding) {
      auto fmt_desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(sws_output_frame->format));
      auto planes = av_pix_fmt_count_planes(static_cast<AVPixelFormat>(sws_output_frame->format));
      for (int plane = 0; plane < planes; plane++) {
        auto shift_h = plane == 0 ? 0 : fmt_desc->log2_chroma_h;
        auto shift_w = plane == 0 ? 0 : fmt_desc->log2_chroma_w;
        auto offset = ((offsetW >> shift_w) * fmt_desc->comp[plane].step) + (offsetH >> shift_h) * sw_frame->linesize[plane];

        // Copy line-by-line to preserve leading padding for each row
        for (int line = 0; line < sws_output_frame->height >> shift_h; line++) {
          memcpy(sw_frame->data[plane] + offset + (line * sw_frame->linesize[plane]), sws_output_frame->data[plane] + (line * sws_output_frame->linesize[plane]), static_cast<std::size_t>(sws_output_frame->width >> shift_w) * fmt_desc->comp[plane].step);
        }
      }
    }

    // If frame is not a software frame, it means we still need to transfer from main memory
    // to vram memory
    if (frame->hw_frames_ctx) {
      auto transfer_status = av_hwframe_transfer_data(frame, sw_frame.get(), 0);
      if (transfer_status < 0) {
        std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
        BOOST_LOG(error) << "Failed to transfer image data to hardware frame: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, transfer_status);
        return -1;
      }
    }

    return 0;
  }

  int avcodec_software_encode_device_t::set_frame(AVFrame *in_frame, AVBufferRef *hw_frames_ctx) {
    this->frame = in_frame;

    // If it's a hwframe, allocate buffers for hardware
    if (hw_frames_ctx) {
      hw_frame.reset(in_frame);

      if (av_hwframe_get_buffer(hw_frames_ctx, in_frame, 0)) {
        return -1;
      }
    } else {
      sw_frame.reset(in_frame);
    }

    return 0;
  }

  void avcodec_software_encode_device_t::apply_colorspace() {
    auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);
    sws_setColorspaceDetails(sws.get(), sws_getCoefficients(SWS_CS_DEFAULT), 0, sws_getCoefficients(avcodec_colorspace.software_format), avcodec_colorspace.range - 1, 0, 1 << 16, 1 << 16);
  }

  void avcodec_software_encode_device_t::prefill() {
    auto active_frame = sw_frame ? sw_frame.get() : this->frame;
    av_frame_get_buffer(active_frame, 0);
    av_frame_make_writable(active_frame);
    std::array<ptrdiff_t, 4> linesize = {active_frame->linesize[0], active_frame->linesize[1], active_frame->linesize[2], active_frame->linesize[3]};
    av_image_fill_black(active_frame->data, linesize.data(), static_cast<AVPixelFormat>(active_frame->format), active_frame->color_range, active_frame->width, active_frame->height);
  }

  int avcodec_software_encode_device_t::init(int in_width, int in_height, AVFrame *in_frame, AVPixelFormat format, bool hardware_frame) {
    // If the device used is hardware, yet the image resides on main memory
    if (hardware_frame) {
      sw_frame.reset(av_frame_alloc());

      sw_frame->width = in_frame->width;
      sw_frame->height = in_frame->height;
      sw_frame->format = format;
    } else {
      this->frame = in_frame;
    }

    // Fill aspect ratio padding in the destination frame
    prefill();

    auto out_width = in_frame->width;
    auto out_height = in_frame->height;

    // Ensure aspect ratio is maintained
    auto scalar = std::fminf(static_cast<float>(out_width) / in_width, static_cast<float>(out_height) / in_height);
    out_width = in_width * scalar;
    out_height = in_height * scalar;

    sws_input_frame.reset(av_frame_alloc());
    sws_input_frame->width = in_width;
    sws_input_frame->height = in_height;
    sws_input_frame->format = AV_PIX_FMT_BGR0;

    sws_output_frame.reset(av_frame_alloc());
    sws_output_frame->width = out_width;
    sws_output_frame->height = out_height;
    sws_output_frame->format = format;

    // Result is always positive
    offsetW = (in_frame->width - out_width) / 2;
    offsetH = (in_frame->height - out_height) / 2;

    sws_src_format = AV_PIX_FMT_BGR0;

    return reinit_sws(sws_src_format);
  }

  int avcodec_software_encode_device_t::reinit_sws(AVPixelFormat src_format) {
    sws_input_frame->format = src_format;

    sws.reset(sws_alloc_context());
    if (!sws) {
      return -1;
    }

    AVDictionary *options {nullptr};
    av_dict_set_int(&options, "srcw", sws_input_frame->width, 0);
    av_dict_set_int(&options, "srch", sws_input_frame->height, 0);
    av_dict_set_int(&options, "src_format", src_format, 0);
    av_dict_set_int(&options, "dstw", sws_output_frame->width, 0);
    av_dict_set_int(&options, "dsth", sws_output_frame->height, 0);
    av_dict_set_int(&options, "dst_format", sws_output_frame->format, 0);
    av_dict_set_int(&options, "sws_flags", SWS_LANCZOS | SWS_ACCURATE_RND, 0);
    av_dict_set_int(&options, "threads", config::video.min_threads, 0);

    auto status = av_opt_set_dict(sws.get(), &options);
    av_dict_free(&options);
    if (status < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
      BOOST_LOG(error) << "Failed to set SWS options: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    status = sws_init_context(sws.get(), nullptr, nullptr);
    if (status < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
      BOOST_LOG(error) << "Failed to initialize SWS: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return 0;
  }

  /**
   * @brief Enumerates supported flag options.
   */
  enum flag_e : uint32_t {
    DEFAULT = 0,  ///< Default flags
    PARALLEL_ENCODING = 1 << 1,  ///< Capture and encoding can run concurrently on separate threads
    H264_ONLY = 1 << 2,  ///< When HEVC is too heavy
    LIMITED_GOP_SIZE = 1 << 3,  ///< Some encoders don't like it when you have an infinite GOP_SIZE. e.g. VAAPI
    SINGLE_SLICE_ONLY = 1 << 4,  ///< Never use multiple slices. Older intel iGPU's ruin it for everyone else
    CBR_WITH_VBR = 1 << 5,  ///< Use a VBR rate control mode to simulate CBR
    RELAXED_COMPLIANCE = 1 << 6,  ///< Use FF_COMPLIANCE_UNOFFICIAL compliance mode
    NO_RC_BUF_LIMIT = 1 << 7,  ///< Don't set rc_buffer_size
    REF_FRAMES_INVALIDATION = 1 << 8,  ///< Support reference frames invalidation
    ALWAYS_REPROBE = 1 << 9,  ///< This is an encoder of last resort and we want to aggressively probe for a better one
    YUV444_SUPPORT = 1 << 10,  ///< Encoder may support 4:4:4 chroma sampling depending on hardware
    ASYNC_TEARDOWN = 1 << 11,  ///< Encoder supports async teardown on a different thread
    FIXED_GOP_SIZE = 1 << 12,  ///< Use fixed small GOP size (encoder doesn't support on-demand IDR frames)
  };

  /**
   * @brief FFmpeg AVCodec encode session and parameter-set rewriting state.
   */
  class avcodec_encode_session_t: public encode_session_t {
  public:
    avcodec_encode_session_t() = default;

    /**
     * @brief Initialize an FFmpeg encode session and its hardware encode device.
     *
     * @param avcodec_ctx Open FFmpeg codec context for the selected encoder.
     * @param encode_device Platform encode device that supplies frames to FFmpeg.
     * @param inject Whether SPS/VPS replacement data should be injected.
     */
    avcodec_encode_session_t(avcodec_ctx_t &&avcodec_ctx, std::unique_ptr<platf::avcodec_encode_device_t> encode_device, int inject):
        avcodec_ctx {std::move(avcodec_ctx)},
        device {std::move(encode_device)},
        inject {inject} {
    }

    /**
     * @brief Move an FFmpeg encode session without duplicating codec/device ownership.
     *
     * @param other Source object whose state is copied or moved into this object.
     */
    avcodec_encode_session_t(avcodec_encode_session_t &&other) noexcept = default;

    ~avcodec_encode_session_t() {
      // Flush any remaining frames in the encoder if the encoder started up (frame num > 0)
      if (avcodec_ctx->frame_num > 0 && avcodec_send_frame(avcodec_ctx.get(), nullptr) == 0) {
        packet_raw_avcodec pkt;
        while (avcodec_receive_packet(avcodec_ctx.get(), pkt.av_packet) == 0);
      }

      // Order matters here because the context relies on the hwdevice still being valid
      avcodec_ctx.reset();
      device.reset();
    }

    // Ensure objects are destroyed in the correct order
    /**
     * @brief Assign state from another instance while preserving ownership semantics.
     *
     * @param other Source object whose state is copied or moved into this object.
     * @return Reference or value produced by the operator.
     */
    avcodec_encode_session_t &operator=(avcodec_encode_session_t &&other) {
      device = std::move(other.device);
      avcodec_ctx = std::move(other.avcodec_ctx);
      replacements = std::move(other.replacements);
      sps = std::move(other.sps);
      vps = std::move(other.vps);
      frame_timestamps = std::move(other.frame_timestamps);

      inject = other.inject;

      return *this;
    }

    /**
     * @brief Encode one frame with FFmpeg AVCodec and prepare packet replacements.
     *
     * @param img Image or frame object to read from or populate.
     * @return Conversion status.
     */
    int convert(platf::img_t &img) override {
      if (!device) {
        return -1;
      }
      return device->convert(img);
    }

    /**
     * @brief Mark the frame as a request for an IDR frame.
     */
    void request_idr_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_I;
        frame->flags |= AV_FRAME_FLAG_KEY;
      }
    }

    /**
     * @brief Mark the frame as a request for a normal inter frame.
     */
    void request_normal_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        frame->flags &= ~AV_FRAME_FLAG_KEY;
      }
    }

    /**
     * @brief Mark the frame range whose references must be invalidated.
     *
     * @param first_frame First frame.
     * @param last_frame Last frame.
     */
    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      BOOST_LOG(error) << "Encoder doesn't support reference frame invalidation";
      request_idr_frame();
    }

    avcodec_ctx_t avcodec_ctx;  ///< FFmpeg codec context owned by the encode session.
    std::unique_ptr<platf::avcodec_encode_device_t> device;  ///< Platform device used by the FFmpeg hardware encoder.

    std::vector<packet_raw_t::replace_t> replacements;  ///< NAL-unit byte ranges that must be replaced before packet send.

    cbs::nal_t sps;  ///< Original and rewritten sequence parameter set for IDR injection.
    cbs::nal_t vps;  ///< Original and rewritten HEVC video parameter set for IDR injection.

    // inject sps/vps data into idr pictures
    int inject;  ///< Number of upcoming IDR frames that should receive rewritten parameter sets.

    frame_timestamp_queue_t frame_timestamps;  ///< Capture timestamps of in-flight frames keyed by pts, awaiting their encoded packets.
  };

  /**
   * @brief NVENC encode session and device state for hardware encoding.
   */
  class nvenc_encode_session_t: public encode_session_t {
  public:
    /**
     * @brief Explicitly initialize an NVENC encode session and take ownership of its device.
     *
     * @param encode_device Encode device.
     */
    explicit nvenc_encode_session_t(std::unique_ptr<platf::nvenc_encode_device_t> encode_device):
        device(std::move(encode_device)) {
    }

    /**
     * @brief Encode one frame with NVENC and return the packet payload.
     *
     * @param img Image or frame object to read from or populate.
     * @return Conversion status.
     */
    int convert(platf::img_t &img) override {
      if (!device) {
        return -1;
      }
      return device->convert(img);
    }

    /**
     * @brief Mark the frame as a request for an IDR frame.
     */
    void request_idr_frame() override {
      force_idr = true;
    }

    /**
     * @brief Mark the frame as a request for a normal inter frame.
     */
    void request_normal_frame() override {
      force_idr = false;
    }

    /**
     * @brief Mark the frame range whose references must be invalidated.
     *
     * @param first_frame First frame.
     * @param last_frame Last frame.
     */
    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      if (!device || !device->nvenc) {
        return;
      }

      if (!device->nvenc->invalidate_ref_frames(first_frame, last_frame)) {
        force_idr = true;
      }
    }

    /**
     * @brief Submit the next frame to NVENC and return the encoded payload.
     *
     * @param frame_index Monotonic frame index assigned by the video pipeline.
     * @return Encoded NVENC frame payload and frame metadata.
     */
    nvenc::nvenc_encoded_frame encode_frame(uint64_t frame_index) {
      if (!device || !device->nvenc) {
        return {};
      }

      auto result = device->nvenc->encode_frame(frame_index, force_idr);
      force_idr = false;
      return result;
    }

  private:
    std::unique_ptr<platf::nvenc_encode_device_t> device;
    bool force_idr = false;
  };

  /**
   * @brief Native VideoToolbox encode session and device state for hardware encoding.
   */
  class vt_encode_session_t: public encode_session_t {
  public:
    /**
     * @brief Initialize a VideoToolbox encode session and take ownership of its device.
     *
     * @param encode_device Encode device.
     */
    vt_encode_session_t(std::unique_ptr<platf::vt_encode_device_t> encode_device):
        device(std::move(encode_device)) {
    }

    /**
     * @brief Supply the next captured image to the encode device.
     *
     * @param img Image or frame object to read from or populate.
     * @return Conversion status.
     */
    int convert(platf::img_t &img) override {
      if (!device) {
        return -1;
      }
      return device->convert(img);
    }

    /**
     * @brief Mark the frame as a request for an IDR frame.
     */
    void request_idr_frame() override {
      force_idr = true;
    }

    /**
     * @brief Mark the frame as a request for a normal inter frame.
     */
    void request_normal_frame() override {
      force_idr = false;
    }

    /**
     * @brief Mark the frame range whose references must be invalidated.
     * @note VideoToolbox has no reference frame invalidation; recover with an IDR frame instead.
     *
     * @param first_frame First frame.
     * @param last_frame Last frame.
     */
    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      force_idr = true;
    }

    /**
     * @brief Submit the next frame to VideoToolbox.
     *
     * @param frame_index Monotonic frame index assigned by the video pipeline.
     * @param sink Receives the encoded frame once VideoToolbox delivers it.
     * @return False when this or an earlier frame failed to encode.
     */
    bool encode_frame(uint64_t frame_index, platf::vt_frame_sink_t sink) {
      if (!device) {
        return false;
      }

      const auto submitted = device->encode_frame(frame_index, force_idr, std::move(sink));
      force_idr = false;
      return submitted;
    }

  private:
    std::unique_ptr<platf::vt_encode_device_t> device;
    bool force_idr = false;
  };

  /**
   * @brief Context object used while synchronizing encode sessions.
   */
  struct sync_session_ctx_t {
    safe::signal_t *join_event;  ///< Signal raised when the capture and encode workers should join.
    safe::mail_raw_t::event_t<bool> shutdown_event;  ///< Event raised when the stream should shut down.
    safe::mail_raw_t::queue_t<packet_t> packets;  ///< Queue receiving encoded video packets for the stream sender.
    safe::mail_raw_t::event_t<bool> idr_events;  ///< Event raised when an IDR frame is requested.
    safe::mail_raw_t::event_t<hdr_info_t> hdr_events;  ///< Event carrying updated HDR metadata.
    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_events;  ///< Event carrying updated touch viewport metadata.

    config_t config;  ///< Stream or encoder configuration captured for the worker.
    const encoder_t *encoder_p;  ///< Encoder selected for this stream's video format.
    int frame_nr;  ///< Next capture-frame number assigned to encoded packets.
    stream::session_t *channel_data;  ///< Stream session forwarded to packet senders.
  };

  /**
   * @brief Synchronization state for one encode session.
   */
  struct sync_session_t {
    sync_session_ctx_t *ctx;  ///< Shared capture/encode synchronization context.
    std::unique_ptr<encode_session_t> session;  ///< Active encoder session used by the capture thread.

    bool encoded_initial_frame {};  ///< Whether the current encoder session already emitted an initial IDR frame.
  };

  /**
   * @brief Queue of encode-session contexts waiting for capture work.
   */
  using encode_session_ctx_queue_t = safe::queue_t<sync_session_ctx_t>;
  /**
   * @brief Platform capture status returned by encode operations.
   */
  using encode_e = platf::capture_e;

  /**
   * @brief Capture thread context shared with the encoder session.
   */
  struct capture_ctx_t {
    img_event_t images;  ///< Queue of captured images waiting for encode.
    config_t config;  ///< Stream or encoder configuration captured for the worker.
    const encoder_t *encoder_p;  ///< Encoder selected for this stream's video format.
  };

  /**
   * @brief Asynchronous capture thread state.
   */
  struct capture_thread_async_ctx_t {
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue;  ///< Capture ctx queue.
    std::jthread capture_thread;  ///< Capture thread.

    safe::signal_t reinit_event;  ///< Reinit event.
    sync_util::sync_t<std::weak_ptr<platf::display_t>> display_wp;  ///< Display wp.
  };

  /**
   * @brief Synchronous capture thread state.
   */
  struct capture_thread_sync_ctx_t {
    encode_session_ctx_queue_t encode_session_ctx_queue {30};  ///< Encode session ctx queue.
    std::jthread capture_thread;  ///< Worker owned by this encoder's capture group.
  };

  int start_capture_sync(capture_thread_sync_ctx_t &context);
  void end_capture_sync(capture_thread_sync_ctx_t &context);
  /**
   * @brief Start the asynchronous capture thread.
   *
   * @param ctx Native context object used by the operation or callback.
   * @return 0 when the capture thread is started; nonzero on setup failure.
   */
  int start_capture_async(capture_thread_async_ctx_t &ctx);
  /**
   * @brief Stop capture async processing.
   *
   * @param ctx Native context object used by the operation or callback.
   */
  void end_capture_async(capture_thread_async_ctx_t &ctx);

  namespace {
    /**
     * @brief Access the monitor switch requests shared by the capture workers.
     *
     * @return Monitor switch state for active capture groups.
     */
    display_switch_state_t &capture_display_switches() {
      static display_switch_state_t switches;
      return switches;
    }

    /**
     * @brief Access the pool whose references keep each encoder's capture worker alive.
     *
     * @tparam Context Capture worker context.
     * @tparam Start Callback starting one worker.
     * @tparam Stop Callback stopping one worker.
     * @return Pool of capture workers for the specified context type.
     */
    template<class Context, int (*Start)(Context &), void (*Stop)(Context &)>
    capture_group_pool_t<Context> &capture_groups() {
      auto &switches = capture_display_switches();
      static capture_group_pool_t<Context> groups {
        [&switches](Context &context) {
          switches.start_worker();
          const auto status = Start(context);
          if (status != 0) {
            switches.stop_worker();
          }
          return status;
        },
        [&switches](Context &context) {
          Stop(context);
          switches.stop_worker();
        },
      };
      return groups;
    }
  }  // namespace

#ifdef _WIN32
  /**
   * @brief NVENC.
   */
  encoder_t nvenc {
    "nvenc"sv,
    std::make_unique<encoder_platform_formats_nvenc>(
      platf::mem_type_e::dxgi,
      platf::pix_fmt_e::nv12,
      platf::pix_fmt_e::p010,
      platf::pix_fmt_e::ayuv,
      platf::pix_fmt_e::yuv444p16
    ),
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_nvenc"s,
      {},  // capabilities
    },
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_nvenc"s,
      {},  // capabilities
    },
    {
      {},  // Common options
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_nvenc"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    PARALLEL_ENCODING | REF_FRAMES_INVALIDATION | YUV444_SUPPORT | ASYNC_TEARDOWN  // flags
  };
#elif !defined(__APPLE__)
  encoder_t nvenc {
    "nvenc"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
  #ifdef _WIN32
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
  #else
      AV_HWDEVICE_TYPE_CUDA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_CUDA,
  #endif
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_YUV444P,
      AV_PIX_FMT_YUV444P16,
  #ifdef _WIN32
      dxgi_init_avcodec_hardware_input_buffer
  #else
      cuda_init_avcodec_hardware_input_buffer
  #endif
    ),
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"spatial-aq"s, &config::video.nv_legacy.spatial_aq},
        // FFmpeg's av1_nvenc ignores AVCodecContext::slices, so the client's slice count is mapped to tiles here
        // (power-of-two counts, biased toward rows, same as the direct NVENC encoder). Software AV1 decoders
        // such as dav1d only parallelize a low-latency stream across tiles.
        {"tile-rows"s, std::function<const std::string(const config_t &)>([](const config_t &cfg) {
           return cfg.slicesPerFrame > 1 ? std::to_string((int) std::pow(2, std::ceil(std::log2(cfg.slicesPerFrame) / 2))) : "-1"s;
         })},
        {"tile-columns"s, std::function<const std::string(const config_t &)>([](const config_t &cfg) {
           return cfg.slicesPerFrame > 1 ? std::to_string((int) std::pow(2, std::floor(std::log2(cfg.slicesPerFrame) / 2))) : "-1"s;
         })},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {
        // Restore the preset tile layout if the requested layout fails.
        {"tile-rows"s, -1},
        {"tile-columns"s, -1},
      },
      "av1_nvenc"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"spatial-aq"s, &config::video.nv_legacy.spatial_aq},
      },
      {
        // SDR-specific options
        {"profile"s, std::to_underlying(nv::profile_hevc_e::main)},
      },
      {
        // HDR-specific options
        {"profile"s, std::to_underlying(nv::profile_hevc_e::main_10)},
      },
      // libavcodec will automatically use the rext profile for
      // YUV444 SDR and HDR content, so it doesn't need to be specified here
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_nvenc"s,
      {},  // capabilities
    },
    {
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"coder"s, &config::video.nv_legacy.h264_coder},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"spatial-aq"s, &config::video.nv_legacy.spatial_aq},
      },
      {
        // SDR-specific options
        {"profile"s, std::to_underlying(nv::profile_h264_e::high)},
      },
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_nvenc"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    PARALLEL_ENCODING | YUV444_SUPPORT
  };
#endif

#ifdef _WIN32
  /**
   * @brief Quicksync.
   */
  encoder_t quicksync {
    "quicksync"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_QSV,
      AV_PIX_FMT_QSV,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_VUYX,
      AV_PIX_FMT_XV30,
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
      },
      {
        // SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_av1_e::main)},
      },
      {
        // HDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_av1_e::main)},
      },
      {
        // YUV444 SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_av1_e::high)},
      },
      {
        // YUV444 HDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_av1_e::high)},
      },
      {},  // Fallback options
      "av1_qsv"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
        {"recovery_point_sei"s, 0},
        {"pic_timing_sei"s, 0},
      },
      {
        // SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_hevc_e::main)},
      },
      {
        // HDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_hevc_e::main_10)},
      },
      {
        // YUV444 SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_hevc_e::rext)},
      },
      {
        // YUV444 HDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_hevc_e::rext)},
      },
      {
        // Fallback options
        {"low_power"s, []() {
           return config::video.qsv.qsv_slow_hevc ? 0 : 1;
         }},
      },
      "hevc_qsv"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"cavlc"s, &config::video.qsv.qsv_cavlc},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
        {"recovery_point_sei"s, 0},
        {"vcm"s, 1},
        {"pic_timing_sei"s, 0},
        {"max_dec_frame_buffering"s, 1},
      },
      {
        // SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_h264_e::high)},
      },
      {},  // HDR-specific options
      {
        // YUV444 SDR-specific options
        {"profile"s, std::to_underlying(qsv::profile_h264_e::high_444p)},
      },
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"low_power"s, 0},  // Some old/low-end Intel GPUs don't support low power encoding
      },
      "h264_qsv"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"preset"s, &config::video.qsv.qsv_preset},
        {"forced_idr"s, 1},
        {"async_depth"s, 1},
        {"low_delay_brc"s, 1},
        {"low_power"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"low_power"s, 0},
      },
      "mpeg2_qsv"s,
      {},  // capabilities
    },
    {},  // H.263+
    PARALLEL_ENCODING | CBR_WITH_VBR | RELAXED_COMPLIANCE | NO_RC_BUF_LIMIT | YUV444_SUPPORT
  };

  /**
   * @brief Amdvce.
   */
  encoder_t amdvce {
    "amdvce"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, "lowest_latency"s},
        {"async_depth"s, 1},
        {"skip_frame"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_av1},
        {"rc"s, &config::video.amd.amd_rc_av1},
        {"usage"s, &config::video.amd.amd_usage_av1},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_amf"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, 1},
        {"async_depth"s, 1},
        {"skip_frame"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"gops_per_idr"s, 1},
        {"header_insertion_mode"s, "idr"s},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_hevc},
        {"rc"s, &config::video.amd.amd_rc_hevc},
        {"usage"s, &config::video.amd.amd_usage_hevc},
        {"vbaq"s, &config::video.amd.amd_vbaq},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
        {"max_au_size"s, &config::video.amd.amd_max_au_size},
        {"level"s, [](const config_t &cfg) {
           // For 4K and below, try to use level 5.1 or 5.2 if possible
           if (auto size = cfg.width * cfg.height; size <= 8912896) {
             if (size * cfg.framerate <= 534773760) {
               return "5.1"s;
             } else if (size * cfg.framerate <= 1069547520) {
               return "5.2"s;
             }
           }
           return "auto"s;
         }},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_amf"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"filler_data"s, false},
        {"forced_idr"s, 1},
        {"latency"s, 1},
        {"async_depth"s, 1},
        {"frame_skipping"s, 0},
        {"log_to_dbg"s, []() {
           return config::sunshine.min_log_level < 2 ? 1 : 0;
         }},
        {"preencode"s, &config::video.amd.amd_preanalysis},
        {"quality"s, &config::video.amd.amd_quality_h264},
        {"rc"s, &config::video.amd.amd_rc_h264},
        {"usage"s, &config::video.amd.amd_usage_h264},
        {"vbaq"s, &config::video.amd.amd_vbaq},
        {"coder"s, &config::video.amd.amd_coder},
        {"enforce_hrd"s, &config::video.amd.amd_enforce_hrd},
        {"max_au_size"s, &config::video.amd.amd_max_au_size},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {
        // Fallback options
        {"usage"s, 2 /* AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY */},  // Workaround for https://github.com/GPUOpen-LibrariesAndSDKs/AMF/issues/410
      },
      "h264_amf"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    PARALLEL_ENCODING
  };

  /**
   * @brief Mediafoundation.
   */
  encoder_t mediafoundation {
    "mediafoundation"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_D3D11VA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_D3D11,
      AV_PIX_FMT_NV12,  // SDR 4:2:0 8-bit (only format Qualcomm supports)
      AV_PIX_FMT_NONE,  // No HDR - Qualcomm MF only supports 8-bit
      AV_PIX_FMT_NONE,  // No YUV444 SDR
      AV_PIX_FMT_NONE,  // No YUV444 HDR
      dxgi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options for AV1 - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_mf"s,
      {},  // capabilities
    },
    {
      // Common options for HEVC - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_mf"s,
      {},  // capabilities
    },
    {
      // Common options for H.264 - Qualcomm MF encoder
      {
        {"hw_encoding"s, 1},
        {"rate_control"s, "cbr"s},
        {"scenario"s, "display_remoting"s},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_mf"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    PARALLEL_ENCODING | FIXED_GOP_SIZE  // MF encoder doesn't support on-demand IDR frames
  };
#endif

  /**
   * @brief Software.
   */
  encoder_t software {
    "software"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_NONE,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_YUV420P,
      AV_PIX_FMT_YUV420P10,
      AV_PIX_FMT_YUV444P,
      AV_PIX_FMT_YUV444P10,
      nullptr
    ),
    {
      // libsvtav1 takes different presets than libx264/libx265.
      // We set an infinite GOP length, use a low delay prediction structure,
      // force I frames to be key frames, and set max bitrate to default to work
      // around a FFmpeg bug with CBR mode.
      {
        {"svtav1-params"s, "keyint=-1:pred-struct=1:force-key-frames=1:mbr=0"s},
        {"preset"s, &config::video.sw.svtav1_preset},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options

#ifdef ENABLE_BROKEN_AV1_ENCODER
           // Due to bugs preventing on-demand IDR frames from working and very poor
           // real-time encoding performance, we do not enable libsvtav1 by default.
           // It is only suitable for testing AV1 until the IDR frame issue is fixed.
      "libsvtav1"s,
#else
      {},
#endif
      {},  // capabilities
    },
    {
      // x265's Info SEI is so long that it causes the IDR picture data to be
      // kicked to the 2nd packet in the frame, breaking Moonlight's parsing logic.
      // It also looks like gop_size isn't passed on to x265, so we have to set
      // 'keyint=-1' in the parameters ourselves.
      {
        {"forced-idr"s, 1},
        {"x265-params"s, "info=0:keyint=-1"s},
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx265"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx264"s,
      {},  // capabilities
    },
    {
      {
        // Required when AV_CODEC_FLAG_CLOSED_GOP is set.
        {"sc_threshold"s, 1000000000},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "mpeg2video"s,
      {},  // capabilities
    },
    {
      {
        // Required when AV_CODEC_FLAG_CLOSED_GOP is set.
        {"sc_threshold"s, 1000000000},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h263p"s,
      {},  // capabilities
    },
    H264_ONLY | PARALLEL_ENCODING | ALWAYS_REPROBE | YUV444_SUPPORT
  };

#if defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
  /**
   * @brief VA-API.
   */
  encoder_t vaapi {
    "vaapi"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VAAPI,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VAAPI,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vaapi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"blbrc"s, &config::video.vaapi.blbrc},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vaapi"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"blbrc"s, &config::video.vaapi.blbrc},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vaapi"s,
      {},  // capabilities
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"blbrc"s, &config::video.vaapi.blbrc},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vaapi"s,
      {},  // capabilities
    },
    encoder_t::codec_t {
      .common_options = {
        {"async_depth"s, 1},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      .sdr_options = {},
      .hdr_options = {},
      .sdr444_options = {},
      .hdr444_options = {},
      .fallback_options = {},
      .name = "mpeg2_vaapi"s,
      .capabilities = {},
    },
    {},  // H.263+
    // RC buffer size will be set in platform code if supported
    LIMITED_GOP_SIZE | PARALLEL_ENCODING | NO_RC_BUF_LIMIT
  };

  #ifdef SUNSHINE_BUILD_VULKAN
  encoder_t vulkan {
    "vulkan"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VULKAN,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VULKAN,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vulkan_init_avcodec_hardware_input_buffer
    ),
    {
      // AV1
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vulkan"s,
      {},  // capabilities
    },
    {
      // HEVC
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vulkan"s,
      {},  // capabilities
    },
    {
      // H.264
      {
        {"idr_interval"s, std::numeric_limits<int>::max()},
        {"tune"s, &config::video.vk.tune},
        {"rc_mode"s, &config::video.vk.rc_mode},
        {"units"s, 0},
        {"usage"s, "stream"s},
        {"content"s, "rendered"s},
        {"async_depth"s, 1},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vulkan"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    LIMITED_GOP_SIZE | PARALLEL_ENCODING
  };
  #endif  // SUNSHINE_BUILD_VULKAN
#endif  // linux

#ifdef __APPLE__
  /**
   * @brief VideoToolbox, driven directly through VTCompressionSession.
   */
  encoder_t videotoolbox {
    "videotoolbox"sv,
    std::make_unique<encoder_platform_formats_vt>(
      platf::mem_type_e::videotoolbox,
      platf::pix_fmt_e::nv12,
      platf::pix_fmt_e::p010,
      platf::pix_fmt_e::unknown,
      platf::pix_fmt_e::unknown
    ),
    {
      // Common options
      {},
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vt"s,
      {},  // capabilities
    },
    {
      // Common options
      {},
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vt"s,
      {},  // capabilities
    },
    {
      // Common options
      {},
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vt"s,
      {},  // capabilities
    },
    {},  // MPEG-2
    {},  // H.263+
    PARALLEL_ENCODING
  };
#endif

  static const std::vector encoders {
#ifndef __APPLE__
    &nvenc,
#endif
#ifdef _WIN32
    &quicksync,
    &amdvce,
    &mediafoundation,
#endif
#if defined(__linux__) || defined(linux) || defined(__linux) || defined(__FreeBSD__)
  #ifdef SUNSHINE_BUILD_VULKAN
    &vulkan,
  #endif
    &vaapi,
#endif
#ifdef __APPLE__
    &videotoolbox,
#endif
    &software
  };

  static encoder_t *chosen_encoder;

  namespace {
    /**
     * @brief Track the selected backend and advertised modes from encoder probing.
     */
    struct encoder_probe_state_t {
      std::array<encoder_t *, VIDEO_FORMAT_COUNT> encoders_by_format {};  ///< Backend selected for each wire codec.
      probed_codec_modes_t modes;  ///< Baseline and legacy codec modes from the probe.
    };

    /**
     * @brief Access the state refreshed by encoder probing.
     *
     * @return Selected encoder backends and codec modes.
     */
    encoder_probe_state_t &encoder_probe_state() {
      static encoder_probe_state_t state;
      return state;
    }
  }  // namespace

  probed_codec_modes_t &probed_codec_modes() {
    return encoder_probe_state().modes;
  }

  int active_hevc_mode;  ///< HEVC mode selected by the most recent encoder probe.
  int active_av1_mode;  ///< AV1 mode selected by the most recent encoder probe.
  bool last_encoder_probe_supported_ref_frames_invalidation = false;  ///< Whether the last probe found reference-frame invalidation support.
  std::array<bool, 3> last_encoder_probe_supported_yuv444_for_codec = {};  ///< YUV444 support discovered for each probed codec.
  std::array<bool, 3> last_encoder_probe_supported_dynamic_range_for_codec = {};  ///< 10-bit 4:2:0 support discovered for each probed codec.
  std::array<bool, 3> last_encoder_probe_supported_dynamic_range_yuv444_for_codec = {};  ///< 10-bit YUV444 support discovered for each probed codec.

  /**
   * @brief Check whether an encoder passed validation for a requested video format.
   *
   * @param encoder Encoder whose codec capabilities should be checked.
   * @param video_format Requested GameStream video codec identifier.
   * @return Whether the encoder supports the requested video format.
   */
  bool encoder_supports_video_format(const encoder_t &encoder, int video_format) {
    switch (video_format) {
      case format_mpeg2:
        return encoder.mpeg2[encoder_t::PASSED];
      case format_h263p:
        return encoder.h263p[encoder_t::PASSED];
      case format_h264:
        return encoder.h264[encoder_t::PASSED];
      case format_hevc:
        return encoder.hevc[encoder_t::PASSED];
      case format_av1:
        return encoder.av1[encoder_t::PASSED];
      default:
        return false;
    }
  }

  /**
   * @brief Select the encoder for a modern or legacy video stream.
   *
   * @param config Video configuration requested by the client.
   * @return Selected encoder, or nullptr when encoder probing found no suitable backend.
   */
  encoder_t *encoder_for_config(const config_t &config) {
    if (config.videoFormat < 0 || config.videoFormat >= VIDEO_FORMAT_COUNT) {
      return nullptr;
    }
    return encoder_probe_state().encoders_by_format[config.videoFormat];
  }

  /**
   * @brief Recreate a display capture object after a capture failure.
   *
   * @param disp Display connection or display handle.
   * @param type Protocol, message, or resource type selector.
   * @param display_name Display name.
   * @param config Configuration values to apply.
   */
  void reset_display(std::shared_ptr<platf::display_t> &disp, const platf::mem_type_e &type, const std::string &display_name, const config_t &config) {
    // We try this twice, in case we still get an error on reinitialization
    for (int x = 0; x < 2; ++x) {
      disp.reset();
      disp = platf::display(type, display_name, config);
      if (disp) {
        break;
      }

      // The capture code depends on us to sleep between failures
      std::this_thread::sleep_for(200ms);
    }
  }

  /**
   * @brief Update the list of display names before or during a stream.
   * @details This will attempt to keep `current_display_index` pointing at the same display.
   * @param dev_type The encoder device type used for display lookup.
   * @param display_names The list of display names to repopulate.
   * @param current_display_index The current display index or -1 if not yet known.
   */
  void refresh_displays(platf::mem_type_e dev_type, std::vector<std::string> &display_names, int &current_display_index) {
    // It is possible that the output name may be empty even if it wasn't before (device disconnected) or vice-versa
    const auto output_name {display_device::map_output_name(config::video.output_name)};
    std::string current_display_name;

    // If we have a current display index, let's start with that
    if (current_display_index >= 0 && current_display_index < display_names.size()) {
      current_display_name = display_names.at(current_display_index);
    }

    // Refresh the display names
    auto old_display_names = std::move(display_names);
    display_names = platf::display_names(dev_type);

    // If we now have no displays, let's put the old display array back and fail
    if (display_names.empty() && !old_display_names.empty()) {
      BOOST_LOG(error) << "No displays were found after reenumeration!"sv;
      display_names = std::move(old_display_names);
      return;
    } else if (display_names.empty()) {
      display_names.emplace_back(output_name);
    }

    // We now have a new display name list, so reset the index back to 0
    current_display_index = 0;

    // If we had a name previously, let's try to find it in the new list
    if (!current_display_name.empty()) {
      for (int x = 0; x < display_names.size(); ++x) {
        if (display_names[x] == current_display_name) {
          current_display_index = x;
          return;
        }
      }

      // The old display was removed, so we'll start back at the first display again
      BOOST_LOG(warning) << "Previous active display ["sv << current_display_name << "] is no longer present"sv;
    } else {
      for (int x = 0; x < display_names.size(); ++x) {
        if (display_names[x] == output_name) {
          current_display_index = x;
          return;
        }
      }
    }
  }

  /**
   * @brief Run the shared display capture thread for asynchronous encoding.
   * @details Capture callbacks share this thread's session queues and reusable image pool.
   *
   * @param capture_ctx_queue Capture context queue.
   * @param display_wp Weak pointer holder for the active display.
   * @param reinit_event Signal raised while the display is being reinitialized.
   */
  void captureThread(
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue,
    sync_util::sync_t<std::weak_ptr<platf::display_t>> &display_wp,
    safe::signal_t &reinit_event
  ) {
    std::vector<capture_ctx_t> capture_ctxs;

    /* @brief Select the config the capture display must be (re)initialized with.
     * @details Prefers a running video session's config so input-only sessions cannot pin the display's pacing.
     *   Stopped sessions are ignored unless none are running, preserving the old front-config fallback.
     *
     * @return The selected config.
     */
    auto select_capture_config = [&capture_ctxs]() {
      std::vector<config_t> configs;
      configs.reserve(capture_ctxs.size());
      for (const auto &capture_ctx : capture_ctxs) {
        if (capture_ctx.images->running()) {
          configs.push_back(capture_ctx.config);
        }
      }
      if (configs.empty()) {
        // No running session left to select from: fall back to all contexts, as before
        for (const auto &capture_ctx : capture_ctxs) {
          configs.push_back(capture_ctx.config);
        }
      }
      return capture_init_config(configs);
    };

    // Config the current display was created with, tracked to detect the idle-to-video transition
    std::optional<config_t> display_init_config;

    auto fg = util::fail_guard([&capture_ctx_queue, &capture_ctxs]() {
      capture_ctx_queue->stop();

      // Stop all sessions listening to this thread
      for (auto &capture_ctx : capture_ctxs) {
        capture_ctx.images->stop();
      }
      for (auto &capture_ctx : capture_ctx_queue->unsafe()) {
        capture_ctx.images->stop();
      }
    });

    auto switch_display_event = mail::man->event<int>(mail::switch_display);
    std::uint64_t applied_display_generation = 0;

    // Wait for the initial capture context or a request to stop the queue
    auto initial_capture_ctx = capture_ctx_queue->pop();
    if (!initial_capture_ctx) {
      return;
    }
    capture_ctxs.emplace_back(std::move(*initial_capture_ctx));
    const auto &encoder = *capture_ctxs.front().encoder_p;

    // Get all the monitor names now, rather than at boot, to
    // get the most up-to-date list available monitors
    std::vector<std::string> display_names;
    int display_p = -1;
    refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);
    capture_display_switches().poll(switch_display_event).apply(display_p, display_names.size(), applied_display_generation);
    display_init_config = select_capture_config();
    auto disp = platf::display(encoder.platform_formats->dev_type, display_names[display_p], *display_init_config);
    if (!disp) {
      return;
    }
    display_wp = disp;

    constexpr auto capture_buffer_size = 12;
    std::list<std::shared_ptr<platf::img_t>> imgs(capture_buffer_size);

    std::vector<std::optional<std::chrono::steady_clock::time_point>> imgs_used_timestamps;
    const std::chrono::seconds trim_timeot = 3s;
    auto trim_imgs = [&imgs, &imgs_used_timestamps, &trim_timeot]() {
      // count allocated and used within current pool
      size_t allocated_count = 0;
      size_t used_count = 0;
      for (const auto &img : imgs) {
        if (img) {
          allocated_count += 1;
          if (img.use_count() > 1) {
            used_count += 1;
          }
        }
      }

      // remember the timestamp of currently used count
      const auto now = std::chrono::steady_clock::now();
      if (imgs_used_timestamps.size() <= used_count) {
        imgs_used_timestamps.resize(used_count + 1);
      }
      imgs_used_timestamps[used_count] = now;

      // decide whether to trim allocated unused above the currently used count
      // based on last used timestamp and universal timeout
      size_t trim_target = used_count;
      for (size_t i = used_count; i < imgs_used_timestamps.size(); i++) {
        if (imgs_used_timestamps[i] && now - *imgs_used_timestamps[i] < trim_timeot) {
          trim_target = i;
        }
      }

      // trim allocated unused above the newly decided trim target
      if (allocated_count > trim_target) {
        size_t to_trim = allocated_count - trim_target;
        // prioritize trimming least recently used
        for (auto it = imgs.rbegin(); it != imgs.rend(); it++) {
          auto &img = *it;
          if (img && img.use_count() == 1) {
            img.reset();
            to_trim -= 1;
            if (to_trim == 0) {
              break;
            }
          }
        }
        // forget timestamps that no longer relevant
        imgs_used_timestamps.resize(trim_target + 1);
      }
    };

    auto pull_free_image_callback = [&capture_ctx_queue, &imgs, &disp, &trim_imgs](std::shared_ptr<platf::img_t> &img_out) {
      img_out.reset();
      while (capture_ctx_queue->running()) {
        // pick first allocated but unused
        for (auto it = imgs.begin(); it != imgs.end(); it++) {
          if (*it && it->use_count() == 1) {
            img_out = *it;
            if (it != imgs.begin()) {
              // move image to the front of the list to prioritize its reusal
              imgs.erase(it);
              imgs.push_front(img_out);
            }
            break;
          }
        }
        // otherwise pick first unallocated
        if (!img_out) {
          for (auto it = imgs.begin(); it != imgs.end(); it++) {
            if (!*it) {
              // allocate image
              *it = disp->alloc_img();
              img_out = *it;
              if (it != imgs.begin()) {
                // move image to the front of the list to prioritize its reusal
                imgs.erase(it);
                imgs.push_front(img_out);
              }
              break;
            }
          }
        }
        if (img_out) {
          // trim allocated but unused portion of the pool based on timeouts
          trim_imgs();
          img_out->frame_timestamp.reset();
          return true;
        } else {
          // sleep and retry if image pool is full
          std::this_thread::sleep_for(1ms);
        }
      }
      return false;
    };

    // Capture takes place on this thread
    platf::set_thread_name("video::capture");
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    while (capture_ctx_queue->running()) {
      bool artificial_reinit = false;

      auto push_captured_image_callback = [&capture_ctxs, &capture_ctx_queue, &switch_display_event, &applied_display_generation, &artificial_reinit](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
        KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
          if (!capture_ctx->images->running()) {
            capture_ctx = capture_ctxs.erase(capture_ctx);

            continue;
          }

          if (frame_captured && !capture_ctx->config.input_only) {
            capture_ctx->images->raise(img);
          }

          ++capture_ctx;
        })

        if (!capture_ctx_queue->running()) {
          return false;
        }

        while (capture_ctx_queue->peek()) {
          capture_ctxs.emplace_back(std::move(*capture_ctx_queue->pop()));
        }

        if (capture_display_switches().poll(switch_display_event).generation != applied_display_generation) {
          artificial_reinit = true;
          return false;
        }

        // If every remaining session is input-only, unwind the capture backend so the
        // outer loop can switch to its idle path instead of grabbing frames forever.
        if (!capture_ctxs.empty() && !std::any_of(std::begin(capture_ctxs), std::end(capture_ctxs), [](const capture_ctx_t &capture_ctx) {
              return capture_ctx.images->running() && !capture_ctx.config.input_only;
            })) {
          artificial_reinit = true;
          return false;
        }

        return true;
      };

      // Sessions can stop at any time, including while the display is being reinitialized.
      auto prune_stopped_sessions = [&capture_ctxs]() {
        KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
          if (!capture_ctx->images->running()) {
            capture_ctx = capture_ctxs.erase(capture_ctx);
            continue;
          }

          ++capture_ctx;
        });
      };

      // display_wp is modified in this thread only
      // Wait for the other shared_ptr's of display to be destroyed.
      // New displays will only be created in this thread.
      auto wait_for_display_release = [&prune_stopped_sessions, &display_wp, &capture_ctxs]() {
        // Prune up front: if the display refcount is already 1, the wait loop below never runs
        // and stopped sessions would be left behind, including at the front of capture_ctxs
        // whose config is used to create the new display.
        prune_stopped_sessions();

        while (display_wp->use_count() != 1) {
          // Free images that weren't consumed by the encoders. These can reference the display and prevent
          // the ref count from reaching 1. We do this here rather than on the encoder thread to avoid race
          // conditions where the encoding loop might free a good frame after reinitializing if we capture
          // a new frame here before the encoder has finished reinitializing.
          KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
            if (!capture_ctx->images->running()) {
              capture_ctx = capture_ctxs.erase(capture_ctx);
              continue;
            }

            while (capture_ctx->images->try_pop()) {
            }

            ++capture_ctx;
          });

          std::this_thread::sleep_for(20ms);
        }

        // Sessions may have stopped while we were waiting for the display to be released.
        prune_stopped_sessions();
      };

      // Pick up sessions that joined while the display was being reinitialized.
      auto pick_up_sessions_or_wait = [&capture_ctxs, &capture_ctx_queue]() {
        while (capture_ctx_queue->peek()) {
          capture_ctxs.emplace_back(std::move(*capture_ctx_queue->pop()));
        }

        if (capture_ctxs.empty()) {
          // Every session went away while we were reinitializing. Wait for a replacement so a
          // session joining now isn't left without a capture thread, and exit if the shared
          // capture thread is being torn down instead.
          if (auto next_ctx = capture_ctx_queue->pop()) {
            capture_ctxs.emplace_back(std::move(*next_ctx));
          } else {
            return false;
          }
        }

        return true;
      };

      // Re-enumerate displays, apply any pending display switch and recreate the display until it succeeds or the queue stops.
      auto reset_display_with_retries = [&capture_ctx_queue, &disp, &encoder, &display_names, &display_p, &capture_ctxs, &switch_display_event, &applied_display_generation, &select_capture_config, &display_init_config]() {
        while (capture_ctx_queue->running()) {
          // Release the display before reenumerating displays, since some capture backends
          // only support a single display session per device/application.
          disp.reset();

          // Refresh display names since a display removal might have caused the reinitialization
          refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);

          // Process any pending display switch with the new list of displays
          capture_display_switches().poll(switch_display_event).apply(display_p, display_names.size(), applied_display_generation);

          // Reinit with a live video session's config so input-only sessions cannot pin the display's pacing
          display_init_config = select_capture_config();

          // reset_display() will sleep between retries
          reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], *display_init_config);
          if (disp) {
            break;
          }
        }
      };

      // Shared display reinitialization sequence. Returns false when the capture thread must exit.
      auto do_reinit = [&reinit_event, &imgs, &disp, &display_wp, &wait_for_display_release, &pick_up_sessions_or_wait, &reset_display_with_retries]() {
        reinit_event.raise(true);

        // Some classes of images contain references to the display --> display won't delete unless img is deleted
        for (auto &img : imgs) {
          img.reset();
        }

        wait_for_display_release();

        if (!pick_up_sessions_or_wait()) {
          return false;
        }

        reset_display_with_retries();
        if (!disp) {
          return false;
        }

        display_wp = disp;

        reinit_event.reset();
        return true;
      };

      // Only run the capture backend when at least one active session needs video frames.
      // Input-only sessions serve blank frames and never consume captured images.
      bool capture_needed = std::any_of(std::begin(capture_ctxs), std::end(capture_ctxs), [](const capture_ctx_t &capture_ctx) {
        return capture_ctx.images->running() && !capture_ctx.config.input_only;
      });

      if (!capture_needed) {
        std::this_thread::sleep_for(50ms);

        // Prune sessions that have stopped while we were idling
        KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
          if (!capture_ctx->images->running()) {
            capture_ctx = capture_ctxs.erase(capture_ctx);

            continue;
          }

          ++capture_ctx;
        })

        while (capture_ctx_queue->peek()) {
          capture_ctxs.emplace_back(std::move(*capture_ctx_queue->pop()));
        }

        if (capture_display_switches().poll(switch_display_event).generation != applied_display_generation && !do_reinit()) {
          return;
        }

        // Keep idling or pick up newly queued sessions by re-evaluating capture_needed at the top
        // of the loop. Note: we must not fall through to the status switch with a non-terminal
        // status because capture_e::ok is handled as end-of-capture and would kill this shared thread.
        continue;
      }

      // The display may have been initialized while only input-only sessions were connected, or with
      // settings that differ from the video session's. Backends latch the init config (Windows uses
      // its framerate for capture pacing), so reinitialize before capturing.
      if (needs_capture_reinit_on_video(display_init_config, select_capture_config())) {
        if (!do_reinit()) {
          return;
        }

        continue;
      }

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);

      if (artificial_reinit && status != platf::capture_e::capture_error) {
        status = platf::capture_e::reinit;

        artificial_reinit = false;
      }

      switch (status) {
        case platf::capture_e::reinit:
          if (!do_reinit()) {
            return;
          }

          continue;
        case platf::capture_e::capture_error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return;
        default:
          BOOST_LOG(error) << "Unrecognized capture status ["sv << std::to_underlying(status) << ']';
          return;
      }
    }
  }

  void remember_frame_timestamp(frame_timestamp_queue_t &timestamps, int64_t frame_nr, const std::optional<std::chrono::steady_clock::time_point> &frame_timestamp) {
    if (!frame_timestamp) {
      return;
    }

    timestamps.emplace_back(frame_nr, *frame_timestamp);
    if (timestamps.size() > 128) {
      timestamps.pop_front();
    }
  }

  std::optional<std::chrono::steady_clock::time_point> match_frame_timestamp(frame_timestamp_queue_t &timestamps, int64_t pts) {
    while (!timestamps.empty() && timestamps.front().first < pts) {
      timestamps.pop_front();
    }

    if (!timestamps.empty() && timestamps.front().first == pts) {
      auto timestamp = timestamps.front().second;
      timestamps.pop_front();
      return timestamp;
    }

    return std::nullopt;
  }

  /**
   * @brief Drain encoded packets from an FFmpeg encoder session.
   *
   * @param frame_nr Monotonic frame index assigned by the video pipeline.
   * @param session Active FFmpeg encoder session.
   * @param packets Output queue that receives encoded packets.
   * @param channel_data Stream session that receives each encoded packet.
   * @param frame_timestamp Capture timestamp associated with the encoded frame.
   * @return 0 when packets are queued; nonzero when encoding or packetization fails.
   */
  int encode_avcodec(int64_t frame_nr, avcodec_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    auto &frame = session.device->frame;
    frame->pts = frame_nr;

    remember_frame_timestamp(session.frame_timestamps, frame_nr, frame_timestamp);

    auto &ctx = session.avcodec_ctx;

    auto &sps = session.sps;
    auto &vps = session.vps;

    // send the frame to the encoder
    auto ret = avcodec_send_frame(ctx.get(), frame);
    if (ret < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Could not send a frame for encoding: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, ret);

      return -1;
    }

    while (ret >= 0) {
      auto packet = std::make_unique<packet_raw_avcodec>();
      auto av_packet = packet.get()->av_packet;

      ret = avcodec_receive_packet(ctx.get(), av_packet);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        return 0;
      } else if (ret < 0) {
        return ret;
      }

      if (av_packet->flags & AV_PKT_FLAG_KEY) {
        BOOST_LOG(debug) << "Frame "sv << frame_nr << ": IDR Keyframe (AV_FRAME_FLAG_KEY)"sv;
      }

      if ((frame->flags & AV_FRAME_FLAG_KEY) && !(av_packet->flags & AV_PKT_FLAG_KEY)) {
        BOOST_LOG(error) << "Encoder did not produce IDR frame when requested!"sv;
      }

      if (session.inject) {
        if (session.inject == 1) {
          auto h264 = cbs::make_sps_h264(ctx.get(), av_packet);

          sps = std::move(h264.sps);
        } else {
          auto hevc = cbs::make_sps_hevc(ctx.get(), av_packet);

          sps = std::move(hevc.sps);
          vps = std::move(hevc.vps);

          session.replacements.emplace_back(
            std::string_view(reinterpret_cast<const char *>(std::begin(vps.old)), vps.old.size()),
            std::string_view(reinterpret_cast<const char *>(std::begin(vps._new)), vps._new.size())
          );
        }

        session.inject = 0;

        session.replacements.emplace_back(
          std::string_view(reinterpret_cast<const char *>(std::begin(sps.old)), sps.old.size()),
          std::string_view(reinterpret_cast<const char *>(std::begin(sps._new)), sps._new.size())
        );
      }

      packet->frame_timestamp = match_frame_timestamp(session.frame_timestamps, av_packet->pts);

      packet->replacements = &session.replacements;
      packet->channel_data = channel_data;
      packets->raise(std::move(packet));
    }

    return 0;
  }

  /**
   * @brief Encode one frame through NVENC and queue the resulting packet.
   *
   * @param frame_nr Monotonic frame index assigned by the video pipeline.
   * @param session Active NVENC encoder session.
   * @param packets Output queue that receives the encoded packet.
   * @param channel_data Stream session that receives the encoded packet.
   * @param frame_timestamp Capture timestamp associated with the encoded frame.
   * @return 0 when packets are queued; nonzero when NVENC encoding fails.
   */
  int encode_nvenc(int64_t frame_nr, nvenc_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    auto encoded_frame = session.encode_frame(frame_nr);
    if (encoded_frame.data.empty()) {
      BOOST_LOG(error) << "NvENC returned empty packet";
      return -1;
    }

    if (frame_nr != encoded_frame.frame_index) {
      BOOST_LOG(error) << "NvENC frame index mismatch " << frame_nr << " " << encoded_frame.frame_index;
    }

    auto packet = std::make_unique<packet_raw_generic>(std::move(encoded_frame.data), encoded_frame.frame_index, encoded_frame.idr);
    packet->channel_data = channel_data;
    packet->after_ref_frame_invalidation = encoded_frame.after_ref_frame_invalidation;
    packet->frame_timestamp = frame_timestamp;
    packets->raise(std::move(packet));

    return 0;
  }

  /**
   * @brief Submit one frame to VideoToolbox; its packet is queued when the encoder delivers it.
   *
   * @param frame_nr Monotonic frame index assigned by the video pipeline.
   * @param session Active VideoToolbox encoder session.
   * @param packets Output queue that receives the encoded packet.
   * @param channel_data Stream session that receives the encoded packet.
   * @param frame_timestamp Capture timestamp associated with the encoded frame.
   * @return 0 when the frame is submitted; nonzero when VideoToolbox encoding fails.
   */
  int encode_vt(int64_t frame_nr, vt_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    auto sink = [frame_nr, packets, channel_data, frame_timestamp](platf::vt_encoded_frame &&encoded_frame) {
      if (frame_nr != static_cast<int64_t>(encoded_frame.frame_index)) {
        BOOST_LOG(error) << "VideoToolbox frame index mismatch " << frame_nr << " " << encoded_frame.frame_index;
      }

      auto packet = std::make_unique<packet_raw_generic>(std::move(encoded_frame.data), encoded_frame.frame_index, encoded_frame.idr);
      packet->channel_data = channel_data;
      packet->frame_timestamp = frame_timestamp;
      packets->raise(std::move(packet));
    };

    if (!session.encode_frame(frame_nr, std::move(sink))) {
      BOOST_LOG(error) << "VideoToolbox could not encode frame " << frame_nr;
      return -1;
    }

    return 0;
  }

  /**
   * @brief Encode one captured frame and queue packets for transmission.
   *
   * @param frame_nr Frame nr.
   * @param session Active streaming or pairing session for the request.
   * @param packets Packets queued or emitted by the stream.
   * @param channel_data Channel data.
   * @param frame_timestamp Frame timestamp.
   * @return 0 when the frame is encoded and queued; nonzero on encoder failure.
   */
  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    if (auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(&session)) {
      return encode_avcodec(frame_nr, *avcodec_session, packets, channel_data, frame_timestamp);
    } else if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(&session)) {
      return encode_nvenc(frame_nr, *nvenc_session, packets, channel_data, frame_timestamp);
    } else if (auto vt_session = dynamic_cast<vt_encode_session_t *>(&session)) {
      return encode_vt(frame_nr, *vt_session, packets, channel_data, frame_timestamp);
    }

    return -1;
  }

  /**
   * @brief Create an AVCodec encode session.
   *
   * FFmpeg's `av1_nvenc` ignores `AVCodecContext::slices`. Requests for zero or one slice keep the automatic layout.
   * Larger requests select power-of-two row and column counts with a bias toward rows, matching the direct NVENC
   * encoder. Requests for 3, 4, and 5 slices produce 2×1, 2×2, and 4×2 tiles, respectively, in rows × columns order.
   * If codec initialization fails, the session retries once with both tile options set to -1 to restore the
   * encoder's automatic layout.
   *
   * @param disp Display being encoded.
   * @param encoder Selected encoder.
   * @param config Video configuration.
   * @param width Encoded frame width.
   * @param height Encoded frame height.
   * @param encode_device AVCodec encode device.
   * @return AVCodec encode session, or nullptr on failure.
   */
  std::unique_ptr<avcodec_encode_session_t> make_avcodec_encode_session(
    platf::display_t *disp,
    const encoder_t &encoder,
    const config_t &config,
    int width,
    int height,
    std::unique_ptr<platf::avcodec_encode_device_t> encode_device
  ) {
    auto platform_formats = dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get());
    if (!platform_formats) {
      return nullptr;
    }

    bool hardware = platform_formats->avcodec_base_dev_type != AV_HWDEVICE_TYPE_NONE;

    auto &video_format = encoder.codec_from_config(config);
    if (video_format.name.empty() || !video_format[encoder_t::PASSED] || !disp->is_codec_supported(video_format.name, config)) {
      BOOST_LOG(error) << encoder.name << ": "sv << video_format.name << " mode not supported"sv;
      return nullptr;
    }

    if (config.chromaSamplingType == 1) {
      if (!video_format[encoder_t::YUV444]) {
        BOOST_LOG(error) << video_format.name << ": YUV 4:4:4 not supported"sv;
        return nullptr;
      }

      if (config.dynamicRange && !video_format[encoder_t::DYNAMIC_RANGE_YUV444]) {
        BOOST_LOG(error) << video_format.name << ": YUV 4:4:4 dynamic range not supported"sv;
        return nullptr;
      }

    } else {
      if (config.dynamicRange && !video_format[encoder_t::DYNAMIC_RANGE]) {
        BOOST_LOG(error) << video_format.name << ": dynamic range not supported"sv;
        return nullptr;
      }
    }

    auto codec = avcodec_find_encoder_by_name(video_format.name.c_str());
    if (!codec) {
      BOOST_LOG(error) << "Couldn't open ["sv << video_format.name << ']';

      return nullptr;
    }

    auto colorspace = encode_device->colorspace;
    auto sw_fmt = (colorspace.bit_depth == 8 && config.chromaSamplingType == 0)  ? platform_formats->avcodec_pix_fmt_8bit :
                  (colorspace.bit_depth == 8 && config.chromaSamplingType == 1)  ? platform_formats->avcodec_pix_fmt_yuv444_8bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 0) ? platform_formats->avcodec_pix_fmt_10bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 1) ? platform_formats->avcodec_pix_fmt_yuv444_10bit :
                                                                                   AV_PIX_FMT_NONE;
    if (!hardware && is_legacy_video_format(config.videoFormat)) {
      sw_fmt = AV_PIX_FMT_YUV420P;
    }

    // Allow up to 1 retry to apply the set of fallback options.
    //
    // Note: If we later end up needing multiple sets of
    // fallback options, we may need to allow more retries
    // to try applying each set.
    avcodec_ctx_t ctx;
    for (int retries = 0; retries < 2; retries++) {
      ctx.reset(avcodec_alloc_context3(codec));
      ctx->width = config.width;
      ctx->height = config.height;
      const AVRational fps = video::framerate_to_rational(config);
      ctx->framerate = fps;
      ctx->time_base = AVRational {fps.den, fps.num};

      switch (config.videoFormat) {
        case format_h264:
          // 10-bit h264 encoding is not supported by our streaming protocol
          assert(!config.dynamicRange);
          ctx->profile = select_h264_profile(video_format.name, config, config::video.amd.amd_coder);
          break;

        case format_hevc:
          if (config.chromaSamplingType == 1) {
            // HEVC uses the same RExt profile for both 8 and 10 bit YUV 4:4:4 encoding
            ctx->profile = AV_PROFILE_HEVC_REXT;
          } else {
            ctx->profile = config.dynamicRange ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN;
          }
          break;

        case format_av1:
          // AV1 supports both 8 and 10 bit encoding with the same Main profile
          // but YUV 4:4:4 sampling requires High profile
          ctx->profile = (config.chromaSamplingType == 1) ? AV_PROFILE_AV1_HIGH : AV_PROFILE_AV1_MAIN;
          break;

        case format_mpeg2:
          ctx->profile = AV_PROFILE_MPEG2_MAIN;
          break;

        case format_h263p:
          break;
      }

      // B-frames delay decoder output, so never use them
      ctx->max_b_frames = 0;

      if (is_legacy_video_format(config.videoFormat)) {
        // FFmpeg's legacy encoders reject the infinite GOP value used by modern codecs.
        ctx->gop_size = 600;
        ctx->keyint_min = 1;
      } else if (encoder.flags & FIXED_GOP_SIZE) {
        // Fixed GOP for encoders that don't support on-demand IDR (e.g. Media Foundation).
        ctx->gop_size = 120;  // ~2 seconds at 60 FPS - larger to reduce oversized IDR frame frequency
        ctx->keyint_min = 120;
      } else {
        // Use an infinite GOP length since I-frames are generated on demand.
        ctx->gop_size = encoder.flags & LIMITED_GOP_SIZE ?
                          std::numeric_limits<std::int16_t>::max() :
                          std::numeric_limits<int>::max();
        ctx->keyint_min = std::numeric_limits<int>::max();
      }

      // Some client decoders have limits on the number of reference frames
      if (config.numRefFrames) {
        if (video_format[encoder_t::REF_FRAMES_RESTRICT]) {
          ctx->refs = config.numRefFrames;
        } else {
          BOOST_LOG(warning) << "Client requested reference frame limit, but encoder doesn't support it!"sv;
        }
      }

      // We forcefully reset the flags to avoid clash on reuse of AVCodecContext
      ctx->flags = 0;
      ctx->flags |= AV_CODEC_FLAG_CLOSED_GOP | AV_CODEC_FLAG_LOW_DELAY;

      ctx->flags2 |= AV_CODEC_FLAG2_FAST;

      auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);

      ctx->color_range = avcodec_colorspace.range;
      ctx->color_primaries = avcodec_colorspace.primaries;
      ctx->color_trc = avcodec_colorspace.transfer_function;
      ctx->colorspace = avcodec_colorspace.matrix;

      // Used by cbs::make_sps_hevc
      ctx->sw_pix_fmt = sw_fmt;

      if (hardware) {
        avcodec_buffer_t encoding_stream_context;

        ctx->pix_fmt = platform_formats->avcodec_dev_pix_fmt;

        // Create the base hwdevice context
        auto buf_or_error = platform_formats->init_avcodec_hardware_input_buffer(encode_device.get());
        if (buf_or_error.has_right()) {
          return nullptr;
        }
        encoding_stream_context = std::move(buf_or_error.left());

        // If this encoder requires derivation from the base, derive the desired type
        if (platform_formats->avcodec_derived_dev_type != AV_HWDEVICE_TYPE_NONE) {
          avcodec_buffer_t derived_context;

          // Allow the hwdevice to prepare for this type of context to be derived
          if (encode_device->prepare_to_derive_context(platform_formats->avcodec_derived_dev_type)) {
            return nullptr;
          }

          auto err = av_hwdevice_ctx_create_derived(&derived_context, platform_formats->avcodec_derived_dev_type, encoding_stream_context.get(), 0);
          if (err) {
            std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
            BOOST_LOG(error) << "Failed to derive device context: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

            return nullptr;
          }

          encoding_stream_context = std::move(derived_context);
        }

        // Initialize avcodec hardware frames
        {
          avcodec_buffer_t frame_ref {av_hwframe_ctx_alloc(encoding_stream_context.get())};

          auto frame_ctx = (AVHWFramesContext *) frame_ref->data;
          frame_ctx->format = ctx->pix_fmt;
          frame_ctx->sw_format = sw_fmt;
          frame_ctx->height = ctx->height;
          frame_ctx->width = ctx->width;
          frame_ctx->initial_pool_size = 0;

          // Allow the hwdevice to modify hwframe context parameters
          encode_device->init_hwframes(frame_ctx);

          if (auto err = av_hwframe_ctx_init(frame_ref.get()); err < 0) {
            return nullptr;
          }

          ctx->hw_frames_ctx = av_buffer_ref(frame_ref.get());
        }

        ctx->slices = config.slicesPerFrame;
      } else /* software */ {
        ctx->pix_fmt = sw_fmt;

        // Clients will request for the fewest slices per frame to get the
        // most efficient encode, but we may want to provide more slices than
        // requested to ensure we have enough parallelism for good performance.
        ctx->slices = std::max(config.slicesPerFrame, config::video.min_threads);
      }

      if (encoder.flags & SINGLE_SLICE_ONLY) {
        ctx->slices = 1;
      }

      ctx->thread_type = FF_THREAD_SLICE;
      ctx->thread_count = ctx->slices;

      AVDictionary *options {nullptr};
      auto handle_option = [&options, &config](const encoder_t::option_t &option) {
        std::visit(
          util::overloaded {
            [&options, &option](int v) {
              av_dict_set_int(&options, option.name.c_str(), v, 0);
            },
            [&options, &option](int *v) {
              av_dict_set_int(&options, option.name.c_str(), *v, 0);
            },
            [&options, &option](std::optional<int> *v) {
              if (v->has_value()) {
                av_dict_set_int(&options, option.name.c_str(), **v, 0);
              }
            },
            [&options, &option](const std::function<int()> &v) {
              av_dict_set_int(&options, option.name.c_str(), v(), 0);
            },
            [&options, &option](const std::string &v) {
              av_dict_set(&options, option.name.c_str(), v.c_str(), 0);
            },
            [&options, &option](std::string *v) {
              if (!v->empty()) {
                av_dict_set(&options, option.name.c_str(), v->c_str(), 0);
              }
            },
            [&options, &option, &config](const std::function<const std::string(const config_t &cfg)> &v) {
              av_dict_set(&options, option.name.c_str(), v(config).c_str(), 0);
            }
          },
          option.value
        );
      };

      // Apply common options, then format-specific overrides
      for (auto &option : video_format.common_options) {
        handle_option(option);
      }
      for (auto &option : (config.dynamicRange ? video_format.hdr_options : video_format.sdr_options)) {
        handle_option(option);
      }
      if (config.chromaSamplingType == 1) {
        for (auto &option : (config.dynamicRange ? video_format.hdr444_options : video_format.sdr444_options)) {
          handle_option(option);
        }
      }
      if (retries > 0) {
        for (auto &option : video_format.fallback_options) {
          handle_option(option);
        }
      }

      auto bitrate = ((config::video.max_bitrate > 0) ? std::min(config.bitrate, config::video.max_bitrate) : config.bitrate) * 1000;
      BOOST_LOG(info) << "Streaming bitrate is " << bitrate;
      ctx->rc_max_rate = bitrate;
      ctx->bit_rate = bitrate;

      if (encoder.flags & CBR_WITH_VBR) {
        // Ensure rc_max_bitrate != bit_rate to force VBR mode
        ctx->bit_rate--;
      } else {
        ctx->rc_min_rate = bitrate;
      }

      if ((encoder.flags & RELAXED_COMPLIANCE) || config.videoFormat == format_h263p) {
        ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
      }

      if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
        if (is_legacy_video_format(config.videoFormat)) {
          ctx->rc_buffer_size = bitrate;
        } else if (!hardware && (ctx->slices > 1 || config.videoFormat == format_hevc)) {
          // Use a larger rc_buffer_size for software encoding when slices are enabled,
          // because libx264 can severely degrade quality if the buffer is too small.
          // libx265 encounters this issue more frequently, so always scale the
          // buffer by 1.5x for software HEVC encoding.
          ctx->rc_buffer_size = bitrate / ((config.framerate * 10) / 15);
        } else {
          ctx->rc_buffer_size = bitrate / config.framerate;

#ifndef __APPLE__
          if (encoder.name == "nvenc" && config::video.nv_legacy.vbv_percentage_increase > 0) {
            ctx->rc_buffer_size += ctx->rc_buffer_size * config::video.nv_legacy.vbv_percentage_increase / 100;
          }
#endif
        }
      }

      // Allow the encoding device a final opportunity to set/unset or override any options
      encode_device->init_codec_options(ctx.get(), &options);

      // avcodec_open2() leaves rejected or unused options in the dictionary; free them before a retry or return.
      const auto status = avcodec_open2(ctx.get(), codec, &options);
      av_dict_free(&options);
      if (status) {
        std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};

        if (!video_format.fallback_options.empty() && retries == 0) {
          BOOST_LOG(info)
            << "Retrying with fallback configuration options for ["sv << video_format.name << "] after error: "sv
            << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, status);

          continue;
        } else {
          BOOST_LOG(error)
            << "Could not open codec ["sv
            << video_format.name << "]: "sv
            << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, status);

          return nullptr;
        }
      }

      // Successfully opened the codec
      break;
    }

    avcodec_frame_t frame {av_frame_alloc()};
    frame->format = ctx->pix_fmt;
    frame->width = ctx->width;
    frame->height = ctx->height;
    frame->color_range = ctx->color_range;
    frame->color_primaries = ctx->color_primaries;
    frame->color_trc = ctx->color_trc;
    frame->colorspace = ctx->colorspace;
    frame->chroma_location = ctx->chroma_sample_location;

    // Attach HDR metadata to the AVFrame
    if (colorspace_is_hdr(colorspace)) {
      SS_HDR_METADATA hdr_metadata;
      if (disp->get_hdr_metadata(hdr_metadata)) {
        auto mdm = av_mastering_display_metadata_create_side_data(frame.get());

        mdm->display_primaries[0][0] = av_make_q(hdr_metadata.displayPrimaries[0].x, 50000);
        mdm->display_primaries[0][1] = av_make_q(hdr_metadata.displayPrimaries[0].y, 50000);
        mdm->display_primaries[1][0] = av_make_q(hdr_metadata.displayPrimaries[1].x, 50000);
        mdm->display_primaries[1][1] = av_make_q(hdr_metadata.displayPrimaries[1].y, 50000);
        mdm->display_primaries[2][0] = av_make_q(hdr_metadata.displayPrimaries[2].x, 50000);
        mdm->display_primaries[2][1] = av_make_q(hdr_metadata.displayPrimaries[2].y, 50000);

        mdm->white_point[0] = av_make_q(hdr_metadata.whitePoint.x, 50000);
        mdm->white_point[1] = av_make_q(hdr_metadata.whitePoint.y, 50000);

        mdm->min_luminance = av_make_q(hdr_metadata.minDisplayLuminance, 10000);
        mdm->max_luminance = av_make_q(hdr_metadata.maxDisplayLuminance, 1);

        mdm->has_luminance = hdr_metadata.maxDisplayLuminance != 0 ? 1 : 0;
        mdm->has_primaries = hdr_metadata.displayPrimaries[0].x != 0 ? 1 : 0;

        if (hdr_metadata.maxContentLightLevel != 0 || hdr_metadata.maxFrameAverageLightLevel != 0) {
          auto clm = av_content_light_metadata_create_side_data(frame.get());

          clm->MaxCLL = hdr_metadata.maxContentLightLevel;
          clm->MaxFALL = hdr_metadata.maxFrameAverageLightLevel;
        }
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }

    std::unique_ptr<platf::avcodec_encode_device_t> encode_device_final;

    if (!encode_device->hardware) {
      auto software_encode_device = std::make_unique<avcodec_software_encode_device_t>();

      if (software_encode_device->init(width, height, frame.get(), sw_fmt, hardware)) {
        return nullptr;
      }
      software_encode_device->colorspace = colorspace;

      encode_device_final = std::move(software_encode_device);
    } else {
      encode_device_final = std::move(encode_device);
    }

    if (encode_device_final->set_frame(frame.release(), ctx->hw_frames_ctx)) {
      return nullptr;
    }

    encode_device_final->apply_colorspace();

    auto session = std::make_unique<avcodec_encode_session_t>(
      std::move(ctx),
      std::move(encode_device_final),

      // 0 ==> don't inject, 1 ==> inject for h264, 2 ==> inject for hevc
      config.videoFormat <= 1 ? (1 - static_cast<int>(video_format[encoder_t::VUI_PARAMETERS])) * (1 + config.videoFormat) : 0
    );

    return session;
  }

  /**
   * @brief Create NVENC encode session.
   *
   * @param client_config Client stream configuration negotiated for this session.
   * @param encode_device Encode device.
   * @return Constructed NVENC encode session object.
   */
  std::unique_ptr<nvenc_encode_session_t> make_nvenc_encode_session(const config_t &client_config, std::unique_ptr<platf::nvenc_encode_device_t> encode_device) {
    if (!encode_device->init_encoder(client_config, encode_device->colorspace)) {
      return nullptr;
    }

    return std::make_unique<nvenc_encode_session_t>(std::move(encode_device));
  }

  /**
   * @brief Create native VideoToolbox encode session.
   *
   * @param disp Display being encoded.
   * @param client_config Client stream configuration negotiated for this session.
   * @param encode_device Encode device.
   * @return Constructed VideoToolbox encode session object.
   */
  std::unique_ptr<vt_encode_session_t> make_vt_encode_session(platf::display_t *disp, const config_t &client_config, std::unique_ptr<platf::vt_encode_device_t> encode_device) {
    if (colorspace_is_hdr(encode_device->colorspace)) {
      SS_HDR_METADATA hdr_metadata;
      if (disp && disp->get_hdr_metadata(hdr_metadata)) {
        encode_device->set_hdr_metadata(hdr_metadata);
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }

    if (!encode_device->init_encoder(client_config, encode_device->colorspace)) {
      return nullptr;
    }

    return std::make_unique<vt_encode_session_t>(std::move(encode_device));
  }

  /**
   * @brief Create encode session.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param config Configuration values to apply.
   * @param width Frame or display width in pixels.
   * @param height Frame or display height in pixels.
   * @param encode_device Encode device.
   * @return Constructed encode session object.
   */
  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *disp, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> encode_device) {
    if (dynamic_cast<platf::avcodec_encode_device_t *>(encode_device.get())) {
      auto avcodec_encode_device = boost::dynamic_pointer_cast<platf::avcodec_encode_device_t>(std::move(encode_device));
      return make_avcodec_encode_session(disp, encoder, config, width, height, std::move(avcodec_encode_device));
    } else if (dynamic_cast<platf::nvenc_encode_device_t *>(encode_device.get())) {
      auto nvenc_encode_device = boost::dynamic_pointer_cast<platf::nvenc_encode_device_t>(std::move(encode_device));
      return make_nvenc_encode_session(config, std::move(nvenc_encode_device));
    } else if (dynamic_cast<platf::vt_encode_device_t *>(encode_device.get())) {
      auto vt_encode_device = boost::dynamic_pointer_cast<platf::vt_encode_device_t>(std::move(encode_device));
      return make_vt_encode_session(disp, config, std::move(vt_encode_device));
    }

    return nullptr;
  }

  void fill_blank_image(platf::img_t &img) {
    // GPU-backed images expose an opaque resource through `data` (on Windows VRAM it
    // is an ID3D11Texture2D pointer), so writing pixels here would corrupt it. Those
    // backends convert their blank/dummy images to black through the encoder path.
    if (!img.is_cpu_buffer()) {
      return;
    }

    if (img.data == nullptr || img.width <= 0 || img.height <= 0 || img.row_pitch <= 0) {
      return;
    }

    // Backends that don't fill in pixel_pitch can still be identified by the row pitch.
    const auto pixel_pitch = img.pixel_pitch > 0 ? img.pixel_pitch : (img.row_pitch / img.width);

    // A row that is shorter than the pixels it is supposed to hold is malformed
    if (static_cast<std::int64_t>(img.row_pitch) < static_cast<std::int64_t>(img.width) * pixel_pitch) {
      return;
    }

    if (pixel_pitch == 4) {
      for (auto y = 0; y < img.height; ++y) {
        auto row = img.data + static_cast<std::size_t>(y) * img.row_pitch;
        std::fill_n(row, static_cast<std::size_t>(img.width) * 4, (std::uint8_t) 0x00);

        // Restore the alpha channel, which is the last byte of every BGRA/xRGB pixel
        for (auto x = 0; x < img.width; ++x) {
          row[x * 4 + 3] = 0xFF;
        }
      }
    } else if (pixel_pitch == 1) {
      for (auto y = 0; y < img.height; ++y) {
        std::fill_n(img.data + static_cast<std::size_t>(y) * img.row_pitch, img.width, (std::uint8_t) 0x00);
      }

      auto uv_plane = img.data + static_cast<std::size_t>(img.row_pitch) * img.height;
      for (auto y = 0; y < img.height / 2; ++y) {
        std::fill_n(uv_plane + static_cast<std::size_t>(y) * img.row_pitch, img.width, (std::uint8_t) 0x80);
      }
    }
  }

  /**
   * @brief Build the seed frame for an input-only session without real capture.
   *
   * Allocates a display-compatible image, fills it through `blank_img()`, and normalizes
   * it to opaque black so the first encoded frame is a clean IDR frame.
   *
   * @param disp Display supplying image allocation and blank-frame synthesis.
   * @return Owned blank image, or nullptr when allocation or blanking failed.
   */
  std::shared_ptr<platf::img_t> make_input_only_seed(platf::display_t &disp) {
    auto img = disp.alloc_img();
    if (!img || disp.blank_img(img.get())) {
      BOOST_LOG(error) << "Could not obtain a blank seed image for an input-only session"sv;
      return nullptr;
    }

    fill_blank_image(*img);
    return img;
  }

  /**
   * @brief Run one encode loop for a display capture stream.
   *
   * @param frame_nr Frame counter updated as frames are encoded.
   * @param mail Session mail bus.
   * @param images Captured image event source.
   * @param config Video configuration.
   * @param disp Display being encoded.
   * @param encode_device Platform encode device.
   * @param reinit_event Signal raised while the encoder/display is reinitializing.
   * @param encoder Selected encoder.
   * @param channel_data Stream session carried with each encoded packet.
   */
  void encode_run(
    int &frame_nr,  // Store progress of the frame number
    safe::mail_t mail,
    img_event_t images,
    config_t config,
    std::shared_ptr<platf::display_t> disp,
    std::unique_ptr<platf::encode_device_t> encode_device,
    safe::signal_t &reinit_event,
    const encoder_t &encoder,
    stream::session_t *channel_data
  ) {
    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (!session) {
      return;
    }

    // As a workaround for NVENC hangs and to generally speed up encoder reinit,
    // we will complete the encoder teardown in a separate thread if supported.
    // This will move expensive processing off the encoder thread to allow us
    // to restart encoding as soon as possible. For cases where the NVENC driver
    // hang occurs, this thread may probably never exit, but it will allow
    // streaming to continue without requiring a full restart of Sunshine.
    auto fail_guard = util::fail_guard([&encoder, &session] {
      if (encoder.flags & ASYNC_TEARDOWN) {
        std::jthread encoder_teardown_thread {[session = std::move(session)]() mutable {
          BOOST_LOG(info) << "Starting async encoder teardown";
          session.reset();
          BOOST_LOG(info) << "Async encoder teardown complete";
        }};
        encoder_teardown_thread.detach();
      }
    });

    // set max frame time based on client-requested target framerate.
    double minimum_fps_target = (config::video.minimum_fps_target > 0.0) ? config::video.minimum_fps_target : (config.framerate / 2);
    std::chrono::duration<double, std::milli> max_frametime {1000.0 / minimum_fps_target};
    BOOST_LOG(info) << "Minimum FPS target set to ~"sv << minimum_fps_target << "fps ("sv << max_frametime.count() << "ms)"sv;

    auto shutdown_event = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<packet_t>(mail::video_packets);
    auto idr_events = mail->event<bool>(mail::idr);
    auto invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);

    {
      // Load a dummy image into the AVFrame to ensure we have something to encode
      // even if we timeout waiting for the first frame. This is a relatively large
      // allocation which can be freed immediately after convert(), so we do this
      // in a separate scope.
      std::shared_ptr<platf::img_t> dummy_img;
      if (config.input_only) {
        // Input-only sessions never capture, so this synthetic blank frame is the only
        // video the client will ever receive. Build it without touching real capture:
        // it must be opaque black because some backends leave the buffer uninitialized
        // (or zero the alpha channel), which decodes as a green screen on some clients.
        dummy_img = make_input_only_seed(*disp);
        if (!dummy_img) {
          return;
        }
      } else {
        dummy_img = disp->alloc_img();
        if (!dummy_img || disp->dummy_img(dummy_img.get())) {
          return;
        }
      }

      if (session->convert(*dummy_img)) {
        return;
      }
    }

    if (config.input_only) {
      BOOST_LOG(info) << "Input only session: idling without video capture; serving blank IDR frames on request"sv;

      // The display (and with it this encoder session) can be recreated while the stream
      // stays alive, so remember whether the *current* encoder has produced a frame. The
      // frame counter is shared across reinits and can't be used for that purpose.
      bool encoded_initial_frame = false;

      // The client's first-frame checks need at least one complete frame, and the
      // client may request additional IDR frames if that frame was missed (for
      // example, if it arrived before the client's video socket was bound) or if
      // the client asks for a refresh. Keep serving the blank frame until the
      // session ends instead of blocking forever on the first one.
      while (!shutdown_event->peek() && images->running()) {
        // There are no reference frames to recover from in a blank stream, so a request to
        // invalidate reference frames is served by emitting a fresh IDR frame instead.
        bool rfi_requested = false;
        while (invalidate_ref_frames_events->pop(0ms)) {
          rfi_requested = true;
        }

        if (reinit_event.peek() && encoded_initial_frame) {
          // The display is being reinitialized. Return so capture_async can recreate
          // the encode session, releasing our reference to the old display in the process.
          break;
        }

        bool idr_requested = idr_events->peek();
        if (encoded_initial_frame && !idr_requested && !rfi_requested) {
          std::this_thread::sleep_for(100ms);
          continue;
        }

        if (idr_requested) {
          idr_events->pop();
        }

        session->request_idr_frame();
        if (encode(frame_nr++, *session, packets, channel_data, {})) {
          BOOST_LOG(error) << "Could not encode dummy video packet"sv;
          return;
        }

        session->request_normal_frame();
        encoded_initial_frame = true;
      }
      return;
    }

    while (true) {
      bool requested_idr_frame = false;

      while (invalidate_ref_frames_events->peek()) {
        if (auto frames = invalidate_ref_frames_events->pop(0ms)) {
          session->invalidate_ref_frames(frames->first, frames->second);
        }
      }

      if (idr_events->peek()) {
        requested_idr_frame = true;
        idr_events->pop();
      }

      if (requested_idr_frame) {
        session->request_idr_frame();
      }

      std::optional<std::chrono::steady_clock::time_point> frame_timestamp;

      // Encode at a minimum FPS to avoid image quality issues with static content
      if (!requested_idr_frame || images->peek()) {
        if (auto img = images->pop(max_frametime)) {
          frame_timestamp = img->frame_timestamp;
          if (session->convert(*img)) {
            BOOST_LOG(error) << "Could not convert image"sv;
            return;
          }
        } else if (!images->running()) {
          break;
        }
      }

      // Break out of the encoding loop if any of the following are true:
      // a) The stream is ending
      // b) Sunshine is quitting
      // c) The capture side is waiting to reinit and we've encoded at least one frame
      //
      // If we have to reinit before we have received any captured frames, we will encode
      // the blank dummy frame just to let Moonlight know that we're alive.
      //
      // Ensure that this check occurs as close as possible to the encode call to prevent packets
      // in flight after encoder teardown.
      if (shutdown_event->peek() || !images->running() || (reinit_event.peek() && frame_nr > 1)) {
        break;
      }

      if (encode(frame_nr++, *session, packets, channel_data, frame_timestamp)) {
        BOOST_LOG(error) << "Could not encode video packet"sv;
        return;
      }

      session->request_normal_frame();

      // While streaming check to see if the mouse is present and enable Mouse Keys to force the cursor to appear
      // This is useful for KVM switch scenarios where mouse may disappear during streaming
      platf::enable_mouse_keys();
    }
  }

  input::touch_port_t make_port(platf::display_t *display, const config_t &config) {
    float wd = display->width;
    float hd = display->height;

    float wt = config.width;
    float ht = config.height;

    auto scalar = std::fminf(wt / wd, ht / hd);

    // we initialize scalar_tpcoords and logical dimensions to default values in case they are not set (non-KMS)
    float scalar_tpcoords = 1.0f;
    int display_env_logical_width = 0;
    int display_env_logical_height = 0;
    if (display->logical_width > 0 && display->logical_height > 0 && display->env_logical_width > 0 && display->env_logical_height > 0) {
      scalar_tpcoords = touch_port_scale(wd, hd, display->logical_width, display->logical_height, display->transform);
      display_env_logical_width = display->env_logical_width;
      display_env_logical_height = display->env_logical_height;
    }

    auto w2 = scalar * wd;
    auto h2 = scalar * hd;

    auto offsetX = (config.width - w2) * 0.5f;
    auto offsetY = (config.height - h2) * 0.5f;

    return input::touch_port_t {
      {
        display->offset_x,
        display->offset_y,
        config.width,
        config.height,
        display->logical_width,
        display->logical_height,
        display->env_offset_x,
        display->env_offset_y,
        display->output_name,
        display->transform,
      },
      display->env_width,
      display->env_height,
      offsetX,
      offsetY,
      1.0f / scalar,
      scalar_tpcoords,
      display_env_logical_width,
      display_env_logical_height
    };
  }

  /**
   * @brief Create encode device.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param config Configuration values to apply.
   * @return Constructed encode device object.
   */
  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &disp, const encoder_t &encoder, const config_t &config) {
    std::unique_ptr<platf::encode_device_t> result;

    auto colorspace = colorspace_from_client_config(config, disp.is_hdr());

    platf::pix_fmt_e pix_fmt;
    if (config.chromaSamplingType == 1) {
      // YUV 4:4:4
      if (!(encoder.flags & YUV444_SUPPORT)) {
        // Encoder can't support YUV 4:4:4 regardless of hardware capabilities
        return {};
      }
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_yuv444_10bit :
                  encoder.platform_formats->pix_fmt_yuv444_8bit;
    } else {
      // YUV 4:2:0
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_10bit :
                  encoder.platform_formats->pix_fmt_8bit;
    }

    {
      auto encoder_name = encoder.codec_from_config(config).name;

      BOOST_LOG(info) << "Creating encoder " << logging::bracket(encoder_name);

      BOOST_LOG(info) << "Color coding: " << colorspace_to_string(colorspace.colorspace);
      BOOST_LOG(info) << "Color depth: " << colorspace.bit_depth << "-bit";
      BOOST_LOG(info) << "Color range: " << (colorspace.full_range ? "JPEG" : "MPEG");
    }

    if (dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get())) {
      result = disp.make_avcodec_encode_device(pix_fmt);
    } else if (dynamic_cast<const encoder_platform_formats_nvenc *>(encoder.platform_formats.get())) {
      result = disp.make_nvenc_encode_device(pix_fmt);
    } else if (dynamic_cast<const encoder_platform_formats_vt *>(encoder.platform_formats.get())) {
      result = disp.make_vt_encode_device(pix_fmt);
    }

    if (result) {
      result->colorspace = colorspace;
    }

    return result;
  }

  /**
   * @brief Create synced session.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param img Frame used to seed the encoder. Input-only sessions ignore it and seed
   *            themselves with a blank frame instead.
   * @param ctx Native context object used by the operation or callback.
   * @return Constructed synced session object.
   */
  std::optional<sync_session_t> make_synced_session(platf::display_t *disp, const encoder_t &encoder, platf::img_t &img, sync_session_ctx_t &ctx) {
    sync_session_t encode_session;

    encode_session.ctx = &ctx;

    auto encode_device = make_encode_device(*disp, encoder, ctx.config);
    if (!encode_device) {
      return std::nullopt;
    }

    // absolute mouse coordinates require that the dimensions of the screen are known
    ctx.touch_port_events->raise(make_port(disp, ctx.config));

    // Update client with our current HDR display state
    auto hdr_info = std::make_unique<hdr_info_raw_t>(false);
    if (colorspace_is_hdr(encode_device->colorspace)) {
      if (disp->get_hdr_metadata(hdr_info->metadata)) {
        hdr_info->enabled = true;
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }
    ctx.hdr_events->raise(std::move(hdr_info));

    auto session = make_encode_session(disp, encoder, ctx.config, img.width, img.height, std::move(encode_device));
    if (!session) {
      return std::nullopt;
    }

    // Load the initial image to prepare for encoding
    if (ctx.config.input_only) {
      // Input-only sessions must never be seeded with captured content: the shared image can
      // hold a live desktop frame (or be uninitialized), so convert a dedicated blank frame
      // synthesized without real capture.
      auto blank_img = make_input_only_seed(*disp);
      if (!blank_img) {
        BOOST_LOG(error) << "Could not get blank image for input only session"sv;
        return std::nullopt;
      }

      if (session->convert(*blank_img)) {
        BOOST_LOG(error) << "Could not convert initial image"sv;
        return std::nullopt;
      }
    } else if (session->convert(img)) {
      BOOST_LOG(error) << "Could not convert initial image"sv;
      return std::nullopt;
    }

    encode_session.session = std::move(session);

    return encode_session;
  }

  /**
   * @brief Run synchronized capture and encoding.
   *
   * @param synced_session_ctxs Active synchronized session contexts.
   * @param encode_session_ctx_queue Pending synchronized session context queue.
   * @param display_names Cached display names.
   * @param display_p Active display index.
   * @param applied_display_generation Last monitor switch applied by this worker.
   * @return Encoder loop result.
   */
  encode_e encode_run_sync(
    std::vector<std::unique_ptr<sync_session_ctx_t>> &synced_session_ctxs,
    encode_session_ctx_queue_t &encode_session_ctx_queue,
    std::vector<std::string> &display_names,
    int &display_p,
    std::uint64_t &applied_display_generation
  ) {
    std::shared_ptr<platf::display_t> disp;

    auto switch_display_event = mail::man->event<int>(mail::switch_display);

    if (synced_session_ctxs.empty()) {
      auto ctx = encode_session_ctx_queue.pop();
      if (!ctx) {
        return encode_e::ok;
      }

      synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*ctx)));
    }

    const auto &encoder = *synced_session_ctxs.front()->encoder_p;

    while (encode_session_ctx_queue.running()) {
      // Refresh display names since a display removal might have caused the reinitialization
      refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);

      // Process any pending display switch with the new list of displays
      capture_display_switches().poll(switch_display_event).apply(display_p, display_names.size(), applied_display_generation);

      // reset_display() will sleep between retries
      reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], synced_session_ctxs.front()->config);
      if (disp) {
        break;
      }
    }

    if (!disp) {
      return encode_e::capture_error;
    }

    auto img = disp->alloc_img();
    if (!img || disp->dummy_img(img.get())) {
      return encode_e::capture_error;
    }

    std::vector<sync_session_t> synced_sessions;
    for (auto &ctx : synced_session_ctxs) {
      auto synced_session = make_synced_session(disp.get(), encoder, *img, *ctx);
      if (!synced_session) {
        return encode_e::capture_error;
      }

      synced_sessions.emplace_back(std::move(*synced_session));
    }

    // Status returned to the caller when the capture backend unwinds.
    auto ec = platf::capture_e::ok;

    // True while at least one active session needs captured video frames. Input-only sessions
    // are served blank frames and must not keep the capture backend running.
    auto capture_needed = [&synced_sessions]() {
      return std::any_of(std::begin(synced_sessions), std::end(synced_sessions), [](const sync_session_t &synced_session) {
        return !synced_session.ctx->config.input_only;
      });
    };

    // Creates encoder sessions for clients that joined since the last pass.
    // Returns false when the queue was stopped or a session could not be created.
    auto accept_pending_sessions = [&encode_session_ctx_queue, &synced_session_ctxs, &disp, &encoder, &ec, &synced_sessions](platf::img_t &seed_img) {
      while (encode_session_ctx_queue.peek()) {
        auto encode_session_ctx = encode_session_ctx_queue.pop();
        if (!encode_session_ctx) {
          return false;
        }

        synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*encode_session_ctx)));

        auto encode_session = make_synced_session(disp.get(), encoder, seed_img, *synced_session_ctxs.back());
        if (!encode_session) {
          ec = platf::capture_e::capture_error;
          return false;
        }

        synced_sessions.emplace_back(std::move(*encode_session));
      }

      return true;
    };

    // Drops sessions whose stream has shut down. Returns false when the last session went away.
    auto prune_shutdown_sessions = [&synced_sessions, &synced_session_ctxs]() {
      KITTY_WHILE_LOOP(auto pos = std::begin(synced_sessions), pos != std::end(synced_sessions), {
        auto ctx = pos->ctx;
        if (!ctx->shutdown_event->peek()) {
          ++pos;
          continue;
        }

        // Let waiting thread know it can delete shutdown_event
        ctx->join_event->raise(true);

        pos = synced_sessions.erase(pos);
        synced_session_ctxs.erase(std::find_if(std::begin(synced_session_ctxs), std::end(synced_session_ctxs), [&ctx_p = ctx](auto &ctx) {
          return ctx.get() == ctx_p;
        }));
      })

      return !synced_sessions.empty();
    };

    // Encodes the blank frame for one input-only session and records that the session has
    // received its initial frame.
    auto encode_input_only_frame = [](sync_session_t &synced_session) {
      auto ctx = synced_session.ctx;

      synced_session.session->request_idr_frame();
      if (encode(ctx->frame_nr++, *synced_session.session, ctx->packets, ctx->channel_data, {})) {
        BOOST_LOG(error) << "Could not encode dummy video packet"sv;
        ctx->shutdown_event->raise(true);

        return;
      }

      // Track it on the synced session, not on the context: the context survives display
      // reinitialization, while a recreated encoder session needs a fresh initial IDR frame.
      synced_session.encoded_initial_frame = true;
      synced_session.session->request_normal_frame();
    };

    // Emits the initial frame, or a requested refresh, for every input-only session. The frame
    // content is the blank image converted when the session was created, so no captured video
    // can leak to an input-only client.
    auto serve_input_only_sessions = [&synced_sessions, &encode_input_only_frame]() {
      for (auto &synced_session : synced_sessions) {
        auto ctx = synced_session.ctx;
        if (!ctx->config.input_only) {
          continue;
        }

        bool idr_requested = ctx->idr_events->peek();
        if (idr_requested) {
          ctx->idr_events->pop();
        }

        if (!idr_requested && synced_session.encoded_initial_frame) {
          continue;
        }

        encode_input_only_frame(synced_session);
      }
    };

    while (encode_session_ctx_queue.running()) {
      // Nothing to capture: keep input-only clients fed with blank frames instead of running
      // the capture backend at full framerate.
      if (!capture_needed()) {
        if (!accept_pending_sessions(*img) || !prune_shutdown_sessions()) {
          return ec != platf::capture_e::ok ? ec : encode_e::ok;
        }

        serve_input_only_sessions();

        // A failed blank-frame encode raises shutdown_event; prune right away so the
        // session's join_event is released instead of after the next idle interval.
        if (!prune_shutdown_sessions()) {
          return ec != platf::capture_e::ok ? ec : encode_e::ok;
        }

        if (capture_display_switches().poll(switch_display_event).generation != applied_display_generation) {
          return encode_e::reinit;
        }

        std::this_thread::sleep_for(50ms);
        continue;
      }

      // Set when the capture backend was unwound because no session needs video anymore.
      bool unwind_for_idle = false;

      auto push_captured_image_callback = [&](std::shared_ptr<platf::img_t> &&captured_image, bool frame_captured) {
        auto &seed_img = captured_image ? *captured_image : *img;
        if (!accept_pending_sessions(seed_img) || !prune_shutdown_sessions()) {
          return false;
        }

        serve_input_only_sessions();

        KITTY_WHILE_LOOP(auto pos = std::begin(synced_sessions), pos != std::end(synced_sessions), {
          auto ctx = pos->ctx;
          if (ctx->config.input_only) {
            ++pos;
            continue;
          }

          if (ctx->idr_events->peek()) {
            pos->session->request_idr_frame();
            ctx->idr_events->pop();
          }

          if (frame_captured && pos->session->convert(*captured_image)) {
            BOOST_LOG(error) << "Could not convert image"sv;
            ctx->shutdown_event->raise(true);

            ++pos;
            continue;
          }

          std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
          if (captured_image) {
            frame_timestamp = captured_image->frame_timestamp;
          }

          if (encode(ctx->frame_nr++, *pos->session, ctx->packets, ctx->channel_data, frame_timestamp)) {
            BOOST_LOG(error) << "Could not encode video packet"sv;
            ctx->shutdown_event->raise(true);

            ++pos;
            continue;
          }

          pos->session->request_normal_frame();

          ++pos;
        })

        // Sessions whose convert() or encode() failed above are dropped here so their
        // join_event is released without waiting for the next captured frame.
        if (!prune_shutdown_sessions()) {
          return false;
        }

        if (capture_display_switches().poll(switch_display_event).generation != applied_display_generation) {
          ec = platf::capture_e::reinit;
          return false;
        }

        if (!capture_needed()) {
          unwind_for_idle = true;
          return false;
        }

        return true;
      };

      auto pull_free_image_callback = [&img](std::shared_ptr<platf::img_t> &img_out) {
        img_out = img;
        img_out->frame_timestamp.reset();
        return true;
      };

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);

      if (unwind_for_idle) {
        // Only input-only sessions are left. Reinitialize so capture backends that tear down
        // their state when capture() returns are in a clean state before we start idling.
        return encode_e::reinit;
      }

      switch (status) {
        case platf::capture_e::reinit:
        case platf::capture_e::capture_error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return ec != platf::capture_e::ok ? ec : status;
      }
    }

    return encode_e::ok;
  }

  /**
   * @brief Run synchronous capture and encode work on the capture thread.
   *
   * @param capture_context Encoder-specific worker state kept alive by its stream handles.
   */
  void captureThreadSync(capture_thread_sync_ctx_t &capture_context) {
    std::vector<std::unique_ptr<sync_session_ctx_t>> synced_session_ctxs;

    auto &ctx = capture_context.encode_session_ctx_queue;
    auto lg = util::fail_guard([&ctx, &synced_session_ctxs]() {
      ctx.stop();

      for (const auto &session_ctx : synced_session_ctxs) {
        session_ctx->shutdown_event->raise(true);
        session_ctx->join_event->raise(true);
      }

      for (auto &pending_ctx : ctx.unsafe()) {
        pending_ctx.shutdown_event->raise(true);
        pending_ctx.join_event->raise(true);
      }
    });

    // Encoding and capture takes place on this thread
    platf::set_thread_name("video::capture_sync");
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    std::vector<std::string> display_names;
    int display_p = -1;
    std::uint64_t applied_display_generation = 0;
    while (encode_run_sync(synced_session_ctxs, ctx, display_names, display_p, applied_display_generation) == encode_e::reinit) {}
  }

  /**
   * @brief Capture and encode video using the asynchronous capture thread.
   *
   * @param mail Session mail bus.
   * @param config Video configuration.
   * @param encoder Encoder selected for the requested video format.
   * @param channel_data Stream session carried with each encoded packet.
   */
  void capture_async(
    safe::mail_t mail,
    config_t &config,
    const encoder_t &encoder,
    stream::session_t *channel_data
  ) {
    auto shutdown_event = mail->event<bool>(mail::shutdown);

    auto images = std::make_shared<img_event_t::element_type>();
    auto lg = util::fail_guard([&images, &shutdown_event]() {
      images->stop();
      shutdown_event->raise(true);
    });

    auto ref = capture_groups<capture_thread_async_ctx_t, start_capture_async, end_capture_async>().ref(&encoder);
    if (!ref) {
      return;
    }

    ref->capture_ctx_queue->raise(capture_ctx_t {images, config, &encoder});

    if (!ref->capture_ctx_queue->running()) {
      return;
    }

    int frame_nr = 1;

    auto touch_port_event = mail->event<input::touch_port_t>(mail::touch_port);
    auto hdr_event = mail->event<hdr_info_t>(mail::hdr);

    // Encoding takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    while (!shutdown_event->peek() && images->running()) {
      // Wait for the main capture event when the display is being reinitialized
      if (ref->reinit_event.peek()) {
        std::this_thread::sleep_for(20ms);
        continue;
      }
      // Wait for the display to be ready
      std::shared_ptr<platf::display_t> display;
      {
        auto display_lock = ref->display_wp.lock();
        if (ref->display_wp->expired()) {
          continue;
        }

        display = ref->display_wp->lock();
      }

      auto encode_device = make_encode_device(*display, encoder, config);
      if (!encode_device) {
        return;
      }

      // absolute mouse coordinates require that the dimensions of the screen are known
      touch_port_event->raise(make_port(display.get(), config));

      // Update client with our current HDR display state
      auto hdr_info = std::make_unique<hdr_info_raw_t>(false);
      if (colorspace_is_hdr(encode_device->colorspace)) {
        if (display->get_hdr_metadata(hdr_info->metadata)) {
          hdr_info->enabled = true;
        } else {
          BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
        }
      }
      hdr_event->raise(std::move(hdr_info));

      encode_run(
        frame_nr,
        mail,
        images,
        config,
        display,
        std::move(encode_device),
        ref->reinit_event,
        encoder,
        channel_data
      );
    }
  }

  /**
   * @brief Capture and encode video for a streaming session.
   *
   * @param mail Session mail bus.
   * @param config Client-requested video configuration, normalized before capture begins.
   * @param channel_data Stream session carried with each encoded packet.
   */
  void capture(
    safe::mail_t mail,
    config_t config,
    stream::session_t *channel_data
  ) {
    auto idr_events = mail->event<bool>(mail::idr);
    auto encoder = encoder_for_config(config);
    if (!encoder || !encoder_supports_video_format(*encoder, config.videoFormat)) {
      BOOST_LOG(error) << "No encoder is available for video format ["sv << config.videoFormat << ']';
      return;
    }

    config = resolve_dynamic_range(*encoder, config);

    idr_events->raise(true);
    if (encoder->flags & PARALLEL_ENCODING) {
      capture_async(std::move(mail), config, *encoder, channel_data);
    } else {
      safe::signal_t join_event;
      auto ref = capture_groups<capture_thread_sync_ctx_t, start_capture_sync, end_capture_sync>().ref(encoder);
      if (!ref) {
        return;
      }
      ref->encode_session_ctx_queue.raise(sync_session_ctx_t {
        &join_event,
        mail->event<bool>(mail::shutdown),
        mail::man->queue<packet_t>(mail::video_packets),
        std::move(idr_events),
        mail->event<hdr_info_t>(mail::hdr),
        mail->event<input::touch_port_t>(mail::touch_port),
        config,
        encoder,
        1,
        channel_data,
      });

      // Wait for join signal
      join_event.view();
    }
  }

  int fill_probe_image(platf::display_t &disp, platf::img_t *img, bool input_only) {
    return input_only ? disp.blank_img(img) : disp.dummy_img(img);
  }

  /**
   * @brief Enumerates supported validate flag options.
   */
  enum validate_flag_e {
    VUI_PARAMS = 0x01,  ///< VUI parameters
  };

  /**
   * @brief Validate config before it is used.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param config Configuration values to apply.
   * @return 0 when the selected encoder/device accepts the configuration; nonzero otherwise.
   */
  int validate_config(std::shared_ptr<platf::display_t> disp, const encoder_t &encoder, const config_t &config) {
    auto encode_device = make_encode_device(*disp, encoder, config);
    if (!encode_device) {
      return -1;
    }

    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (!session) {
      return -1;
    }

    {
      // Image buffers are large, so we use a separate scope to free it immediately after convert().
      // Input-only probing uses a synthetic blank frame, while normal probing keeps the platform
      // dummy_img() permission check.
      auto img = disp->alloc_img();
      if (!img || fill_probe_image(*disp, img.get(), config.input_only) || session->convert(*img)) {
        return -1;
      }
    }

    session->request_idr_frame();

    auto packets = mail::man->queue<packet_t>(mail::video_packets);
    while (!packets->peek()) {
      if (encode(1, *session, packets, nullptr, {})) {
        return -1;
      }
    }

    auto packet = packets->pop();
    if (!packet->is_idr()) {
      BOOST_LOG(error) << "First packet type is not an IDR frame"sv;

      return -1;
    }

    int flag = 0;

    // This check only applies for H.264 and HEVC
    if (config.videoFormat <= 1) {
      if (auto packet_avcodec = dynamic_cast<packet_raw_avcodec *>(packet.get())) {
        if (cbs::validate_sps(packet_avcodec->av_packet, config.videoFormat ? AV_CODEC_ID_H265 : AV_CODEC_ID_H264)) {
          flag |= VUI_PARAMS;
        }
      } else {
        // Don't check it for non-avcodec encoders.
        flag |= VUI_PARAMS;
      }
    }

    return flag;
  }

  bool validate_legacy_codec(encoder_t &encoder, int video_format) {
    if (!is_legacy_video_format(video_format)) {
      return false;
    }
    auto &codec = video_format == format_mpeg2 ? encoder.mpeg2 : encoder.h263p;
    codec.capabilities.reset();
    if (codec.name.empty() || !encoder.platform_formats) {
      return false;
    }

    config_t config {1920, 1080, 60, 6000, 1000, 1, 1, 1, video_format, 0, 0, 0};
    std::shared_ptr<platf::display_t> display;
    reset_display(display, encoder.platform_formats->dev_type, display_device::map_output_name(config::video.output_name), config);
    if (!display || !display->is_codec_supported(codec.name, config)) {
      return false;
    }

    codec[encoder_t::PASSED] = true;
    codec[encoder_t::REF_FRAMES_RESTRICT] = true;
    const auto max_ref_frames = validate_config(display, encoder, config);
    config.numRefFrames = 0;
    const auto autoselect = max_ref_frames >= 0 ? max_ref_frames : validate_config(display, encoder, config);
    codec.capabilities.reset();
    codec[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames >= 0;
    codec[encoder_t::PASSED] = autoselect >= 0;
    return codec[encoder_t::PASSED];
  }

  encoder_t *select_legacy_encoder(std::span<encoder_t *const> candidates, int video_format, const codec_probe_t &probe) {
    if (!is_legacy_video_format(video_format)) {
      return nullptr;
    }
    for (auto *encoder : candidates) {
      if (encoder && probe(*encoder, video_format)) {
        return encoder;
      }
    }
    return nullptr;
  }

  config_t make_encoder_probe_config(int video_format, int encoderCscMode, int dynamicRange, int chromaSamplingType, bool input_only) {
    return config_t {1920, 1080, 60, 6000, 1000, 1, 0, encoderCscMode, video_format, dynamicRange, chromaSamplingType, 0, input_only};
  }

  /**
   * @brief Packet flags copied from probe results into codec capabilities.
   */
  static const std::array<std::pair<validate_flag_e, encoder_t::flag_e>, 1> packet_deficiencies {std::pair {VUI_PARAMS, encoder_t::VUI_PARAMETERS}};

  /**
   * @brief Probe H.264 viability, including the max and autoselect reference-frame configurations.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param expect_failure Expect failure.
   * @param config_max_ref_frames Configuration with the maximum number of reference frames.
   * @param config_autoselect Configuration with autoselected reference frames.
   * @return The max-reference-frames probe result, or `std::nullopt` when the autoselect probe failed.
   */
  static std::optional<int> probe_h264_viability(
    std::shared_ptr<platf::display_t> disp,
    encoder_t &encoder,
    bool expect_failure,
    const config_t &config_max_ref_frames,
    const config_t &config_autoselect
  ) {
    // If we're expecting failure, use the autoselect ref config first since that will always succeed
    // if the encoder is available.
    auto max_ref_frames_h264 = expect_failure ? -1 : validate_config(disp, encoder, config_max_ref_frames);
    auto autoselect_h264 = max_ref_frames_h264 >= 0 ? max_ref_frames_h264 : validate_config(disp, encoder, config_autoselect);
    if (autoselect_h264 < 0) {
      return std::nullopt;
    } else if (expect_failure) {
      // We expected failure, but actually succeeded. Do the max_ref_frames probe we skipped.
      max_ref_frames_h264 = validate_config(disp, encoder, config_max_ref_frames);
    }

    for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
      encoder.h264[encoder_flag] = (max_ref_frames_h264 & validate_flag && autoselect_h264 & validate_flag);
    }

    encoder.h264[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_h264 >= 0;
    encoder.h264[encoder_t::PASSED] = true;
    return max_ref_frames_h264;
  }

  /**
   * @brief Probe a modern codec other than H.264 with the max and autoselect reference-frame configurations.
   *
   * @param disp Display connection or display handle.
   * @param encoder Encoder configuration or encoder instance.
   * @param codec Codec capabilities to probe and update.
   * @param format GameStream wire identifier for the codec.
   * @param config_max_ref_frames Configuration with the maximum number of reference frames.
   * @param config_autoselect Configuration with autoselected reference frames.
   * @param max_ref_frames_h264 Result of the H.264 max-reference-frames probe.
   */
  static void probe_modern_codec(
    std::shared_ptr<platf::display_t> disp,
    encoder_t &encoder,
    encoder_t::codec_t &codec,
    int format,
    config_t &config_max_ref_frames,
    config_t &config_autoselect,
    int max_ref_frames_h264
  ) {
    config_max_ref_frames.videoFormat = format;
    config_autoselect.videoFormat = format;

    if (!disp->is_codec_supported(codec.name, config_autoselect)) {
      BOOST_LOG(info) << "Encoder ["sv << codec.name << "] is not supported on this GPU"sv;
      codec.capabilities.reset();
      return;
    }

    auto max_ref_frames = validate_config(disp, encoder, config_max_ref_frames);

    // If H.264 succeeded with max ref frames specified, assume that we can count on
    // this codec to also succeed with max ref frames specified if it is supported.
    auto autoselect = (max_ref_frames >= 0 || max_ref_frames_h264 >= 0) ? max_ref_frames : validate_config(disp, encoder, config_autoselect);

    for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
      codec[encoder_flag] = (max_ref_frames & validate_flag && autoselect & validate_flag);
    }

    codec[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames >= 0;
    codec[encoder_t::PASSED] = max_ref_frames >= 0 || autoselect >= 0;
  }

  /**
   * @brief Chroma or dynamic-range variant to probe for a codec.
   */
  struct chroma_probe_t {
    int encoderCscMode;  ///< Requested color range and SDR colorspace.
    int dynamicRange;  ///< Encoding color depth: 0 = 8-bit, 1 = 10-bit.
    int chromaSamplingType;  ///< Chroma sampling type: 0 = 4:2:0, 1 = 4:4:4.
    encoder_t::flag_e flag;  ///< Capability flag to set from the probe result.
    bool require_yuv444_support;  ///< Require the encoder to advertise YUV444 support.
  };

  /**
   * @brief Probe one chroma or dynamic-range variant for a codec.
   *
   * @param disp Display connection or display handle, replaced by `reset_display`.
   * @param encoder Encoder configuration or encoder instance.
   * @param output_name Display output name used when recreating the display.
   * @param flag_map Codec capabilities to probe and update.
   * @param video_format GameStream wire identifier for the requested video codec.
   * @param variant Chroma or dynamic-range variant to probe.
   * @param input_only Probe as if for an input-only session.
   */
  static void probe_codec_chroma_mode(
    std::shared_ptr<platf::display_t> &disp,
    encoder_t &encoder,
    const std::string &output_name,
    encoder_t::codec_t &flag_map,
    int video_format,
    const chroma_probe_t &variant,
    bool input_only
  ) {
    const auto config = make_encoder_probe_config(video_format, variant.encoderCscMode, variant.dynamicRange, variant.chromaSamplingType, input_only);

    reset_display(disp, encoder.platform_formats->dev_type, output_name, config);
    if (!disp) {
      return;
    }
    if (!flag_map[encoder_t::PASSED]) {
      return;
    }

    auto encoder_codec_name = encoder.codec_from_config(config).name;

    flag_map[variant.flag] = (!variant.require_yuv444_support || (encoder.flags & YUV444_SUPPORT)) && disp->is_codec_supported(encoder_codec_name, config) && validate_config(disp, encoder, config) >= 0;
  }

  /**
   * @brief Apply the forced video header replace policy to VUI parameter capabilities.
   *
   * @param encoder Encoder configuration or encoder instance.
   * @param force_video_header_replace Replace video headers inside video data.
   */
  static void apply_vui_parameters(encoder_t &encoder, bool force_video_header_replace) {
    encoder.h264[encoder_t::VUI_PARAMETERS] = encoder.h264[encoder_t::VUI_PARAMETERS] && !force_video_header_replace;
    encoder.hevc[encoder_t::VUI_PARAMETERS] = encoder.hevc[encoder_t::VUI_PARAMETERS] && !force_video_header_replace;

    if (!encoder.h264[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": h264 missing sps->vui parameters"sv;
    }
    if (encoder.hevc[encoder_t::PASSED] && !encoder.hevc[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": hevc missing sps->vui parameters"sv;
    }
  }

  /**
   * @brief Validate encoder before it is used.
   */
  bool validate_encoder(encoder_t &encoder, bool expect_failure, bool input_only) {
    const auto output_name {display_device::map_output_name(config::video.output_name)};
    std::shared_ptr<platf::display_t> disp;

    BOOST_LOG(info) << "Trying encoder ["sv << encoder.name << ']';
    auto fg = util::fail_guard([&]() {
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] failed"sv;
    });

    auto test_hevc = active_hevc_mode >= 2 || (active_hevc_mode == 0 && !(encoder.flags & H264_ONLY));
    auto test_av1 = active_av1_mode >= 2 || (active_av1_mode == 0 && !(encoder.flags & H264_ONLY));

    encoder.h264.capabilities.set();
    encoder.hevc.capabilities.set();
    encoder.av1.capabilities.set();

    // First, test encoder viability
    config_t config_max_ref_frames {1920, 1080, 60, 6000, 1000, 1, 1, 1, 0, 0, 0, 0};
    config_t config_autoselect {1920, 1080, 60, 6000, 1000, 1, 0, 1, 0, 0, 0, 0, input_only};

    // If the encoder isn't supported at all (not even H.264), bail early
    reset_display(disp, encoder.platform_formats->dev_type, output_name, config_autoselect);
    if (!disp) {
      return false;
    }
    if (!disp->is_codec_supported(encoder.h264.name, config_autoselect)) {
      fg.disable();
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] is not supported on this GPU"sv;
      return false;
    }

    auto max_ref_frames_h264 = probe_h264_viability(disp, encoder, expect_failure, config_max_ref_frames, config_autoselect);
    if (!max_ref_frames_h264.has_value()) {
      return false;
    }

    if (test_hevc) {
      probe_modern_codec(disp, encoder, encoder.hevc, format_hevc, config_max_ref_frames, config_autoselect, *max_ref_frames_h264);
    } else {
      // Clear all cap bits for HEVC if we didn't probe it
      encoder.hevc.capabilities.reset();
    }

    if (test_av1) {
      probe_modern_codec(disp, encoder, encoder.av1, format_av1, config_max_ref_frames, config_autoselect, *max_ref_frames_h264);
    } else {
      // Clear all cap bits for AV1 if we didn't probe it
      encoder.av1.capabilities.reset();
    }

    // Test HDR and YUV444 support
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.h264, format_h264, chroma_probe_t {1, 0, 1, encoder_t::YUV444, true}, input_only);
    // HDR is not supported with H.264. Don't bother even trying it.
    encoder.h264[encoder_t::DYNAMIC_RANGE] = false;
    encoder.h264[encoder_t::DYNAMIC_RANGE_YUV444] = false;

    probe_codec_chroma_mode(disp, encoder, output_name, encoder.hevc, format_hevc, chroma_probe_t {1, 0, 1, encoder_t::YUV444, true}, input_only);
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.hevc, format_hevc, chroma_probe_t {3, 1, 0, encoder_t::DYNAMIC_RANGE, false}, input_only);
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.hevc, format_hevc, chroma_probe_t {3, 1, 1, encoder_t::DYNAMIC_RANGE_YUV444, true}, input_only);
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.av1, format_av1, chroma_probe_t {1, 0, 1, encoder_t::YUV444, true}, input_only);
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.av1, format_av1, chroma_probe_t {3, 1, 0, encoder_t::DYNAMIC_RANGE, false}, input_only);
    probe_codec_chroma_mode(disp, encoder, output_name, encoder.av1, format_av1, chroma_probe_t {3, 1, 1, encoder_t::DYNAMIC_RANGE_YUV444, true}, input_only);

    apply_vui_parameters(encoder, config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE]);

    fg.disable();
    return true;
  }

  void reset_encoder_probe_results() {
    probed_codec_modes().h264 = false;
    last_encoder_probe_supported_ref_frames_invalidation = false;
    last_encoder_probe_supported_yuv444_for_codec = {};
    last_encoder_probe_supported_dynamic_range_for_codec = {};
    last_encoder_probe_supported_dynamic_range_yuv444_for_codec = {};
  }

  void record_encoder_probe_results(const encoder_t &encoder) {
    probed_codec_modes().h264 = encoder.h264[encoder_t::PASSED];
    last_encoder_probe_supported_ref_frames_invalidation = (encoder.flags & REF_FRAMES_INVALIDATION);
    last_encoder_probe_supported_yuv444_for_codec[0] = encoder.h264[encoder_t::PASSED] &&
                                                       encoder.h264[encoder_t::YUV444];
    last_encoder_probe_supported_yuv444_for_codec[1] = encoder.hevc[encoder_t::PASSED] &&
                                                       encoder.hevc[encoder_t::YUV444];
    last_encoder_probe_supported_yuv444_for_codec[2] = encoder.av1[encoder_t::PASSED] &&
                                                       encoder.av1[encoder_t::YUV444];
    last_encoder_probe_supported_dynamic_range_for_codec[0] = encoder.h264[encoder_t::PASSED] &&
                                                              encoder.h264[encoder_t::DYNAMIC_RANGE];
    last_encoder_probe_supported_dynamic_range_for_codec[1] = encoder.hevc[encoder_t::PASSED] &&
                                                              encoder.hevc[encoder_t::DYNAMIC_RANGE];
    last_encoder_probe_supported_dynamic_range_for_codec[2] = encoder.av1[encoder_t::PASSED] &&
                                                              encoder.av1[encoder_t::DYNAMIC_RANGE];
    last_encoder_probe_supported_dynamic_range_yuv444_for_codec[0] = encoder.h264[encoder_t::PASSED] &&
                                                                     encoder.h264[encoder_t::DYNAMIC_RANGE_YUV444];
    last_encoder_probe_supported_dynamic_range_yuv444_for_codec[1] = encoder.hevc[encoder_t::PASSED] &&
                                                                     encoder.hevc[encoder_t::DYNAMIC_RANGE_YUV444];
    last_encoder_probe_supported_dynamic_range_yuv444_for_codec[2] = encoder.av1[encoder_t::PASSED] &&
                                                                     encoder.av1[encoder_t::DYNAMIC_RANGE_YUV444];
  }

  /**
   * @brief Determine the advertised mode of an automatically configured modern codec.
   *
   * @param codec Codec capabilities from the selected encoder.
   * @return The mode matching the supported profiles, or 1 when unavailable.
   */
  static int auto_codec_mode(const encoder_t::codec_t &codec) {
    if (!codec[encoder_t::PASSED]) {
      return 1;
    }
    return 2 + static_cast<int>(codec[encoder_t::DYNAMIC_RANGE]) + 2 * static_cast<int>(codec[encoder_t::DYNAMIC_RANGE_YUV444]);
  }

  bool is_encoder_probe_cacheable(const encoder_t *encoder) {
    return encoder && !(encoder->flags & ALWAYS_REPROBE);
  }

  void relax_codec_mode(int &mode, const encoder_t::codec_t &codec, std::string_view encoder_name, std::string_view codec_label) {
    // If we can't satisfy both the encoder and codec requirement, prefer the encoder over codec support
    if (mode == 5 && !codec[encoder_t::DYNAMIC_RANGE] && !codec[encoder_t::DYNAMIC_RANGE_YUV444]) {
      BOOST_LOG(warning) << "Encoder ["sv << encoder_name << "] does not support "sv << codec_label << " Main10 Rext10_444 on this system"sv;
      mode = 0;
    } else if (mode == 4 && !codec[encoder_t::DYNAMIC_RANGE_YUV444]) {
      BOOST_LOG(warning) << "Encoder ["sv << encoder_name << "] does not support "sv << codec_label << " Rext10_444 on this system"sv;
      mode = 0;
    } else if (mode == 3 && !codec[encoder_t::DYNAMIC_RANGE]) {
      BOOST_LOG(warning) << "Encoder ["sv << encoder_name << "] does not support "sv << codec_label << " Main10 on this system"sv;
      mode = 0;
    } else if (mode == 2 && !codec[encoder_t::PASSED]) {
      BOOST_LOG(warning) << "Encoder ["sv << encoder_name << "] does not support "sv << codec_label << " on this system"sv;
      mode = 0;
    }
  }

  /**
   * @brief Check whether one codec satisfies its requested mode.
   *
   * @param codec Codec capabilities to check.
   * @param mode Requested codec mode.
   * @return True when the codec meets the requested mode, false when it should be skipped.
   */
  static bool codec_meets_mode(const encoder_t::codec_t &codec, int mode) {
    if (mode >= 2 && !codec[encoder_t::PASSED]) {
      return false;
    }
    if (mode == 5 && !codec[encoder_t::DYNAMIC_RANGE] && !codec[encoder_t::DYNAMIC_RANGE_YUV444]) {
      return false;
    }
    if (mode == 4 && !codec[encoder_t::DYNAMIC_RANGE_YUV444]) {
      return false;
    }
    if (mode == 3 && !codec[encoder_t::DYNAMIC_RANGE]) {
      return false;
    }
    return true;
  }

  bool encoder_meets_codec_requirements(const encoder_t &encoder, int hevc_mode, int av1_mode) {
    return codec_meets_mode(encoder.hevc, hevc_mode) && codec_meets_mode(encoder.av1, av1_mode);
  }

  /**
   * @brief Find the encoder named by configuration, if it passes validation.
   *
   * @param encoder_list Candidate encoders, updated by erasing a failed named encoder.
   * @param previous_encoder Encoder used by the previous probe, or nullptr.
   * @param input_only Probe as if for an input-only session.
   * @return The named encoder when it validates, or nullptr otherwise.
   */
  static encoder_t *find_named_encoder(std::vector<encoder_t *> &encoder_list, encoder_t *previous_encoder, bool input_only) {
    auto pos = std::begin(encoder_list);
    while (pos != std::end(encoder_list)) {
      auto encoder = *pos;

      if (encoder->name == config::video.encoder) {
        // Remove the encoder from the list entirely if it fails validation
        if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, input_only)) {
          pos = encoder_list.erase(pos);
          break;
        }

        // We will return an encoder here even if it fails one of the codec requirements specified by the user
        relax_codec_mode(active_hevc_mode, encoder->hevc, encoder->name, "HEVC"sv);
        relax_codec_mode(active_av1_mode, encoder->av1, encoder->name, "AV1"sv);
        return encoder;
      }

      pos++;
    }
    return nullptr;
  }

  /**
   * @brief Find the first validating encoder that meets the requested codec modes.
   *
   * @param encoder_list Candidate encoders, updated by erasing failed encoders.
   * @param previous_encoder Encoder used by the previous probe, or nullptr.
   * @param input_only Probe as if for an input-only session.
   * @return The first encoder meeting the codec requirements, or nullptr otherwise.
   */
  static encoder_t *find_codec_requirement_encoder(std::vector<encoder_t *> &encoder_list, encoder_t *previous_encoder, bool input_only) {
    auto pos = std::begin(encoder_list);
    while (pos != std::end(encoder_list)) {
      auto encoder = *pos;

      // Remove the encoder from the list entirely if it fails validation
      if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, input_only)) {
        pos = encoder_list.erase(pos);
        continue;
      }

      if (!encoder_meets_codec_requirements(*encoder, active_hevc_mode, active_av1_mode)) {
        pos++;
        continue;
      }

      return encoder;
    }
    return nullptr;
  }

  /**
   * @brief Find the first validating encoder, relaxing codec modes it cannot satisfy.
   *
   * @param encoder_list Candidate encoders, updated by erasing failed encoders.
   * @param previous_encoder Encoder used by the previous probe, or nullptr.
   * @param input_only Probe as if for an input-only session.
   * @return The first validating encoder, or nullptr otherwise.
   */
  static encoder_t *find_any_encoder(std::vector<encoder_t *> &encoder_list, encoder_t *previous_encoder, bool input_only) {
    auto pos = std::begin(encoder_list);
    while (pos != std::end(encoder_list)) {
      auto encoder = *pos;

      // If we've used a previous encoder and it's not this one, we expect this encoder to
      // fail to validate. It will use a slightly different order of checks to more quickly
      // eliminate failing encoders.
      if (!validate_encoder(*encoder, previous_encoder && previous_encoder != encoder, input_only)) {
        pos = encoder_list.erase(pos);
        continue;
      }

      // We will return an encoder here even if it fails one of the codec requirements specified by the user
      relax_codec_mode(active_hevc_mode, encoder->hevc, encoder->name, "HEVC"sv);
      relax_codec_mode(active_av1_mode, encoder->av1, encoder->name, "AV1"sv);
      return encoder;
    }
    return nullptr;
  }

  /**
   * @brief Publish the chosen encoder for every modern video format it supports.
   *
   * @param codec_encoders Selected encoder for each wire codec, updated in place.
   * @param chosen Selected encoder, or nullptr when no encoder was found.
   */
  static void publish_chosen_encoder_formats(std::array<encoder_t *, VIDEO_FORMAT_COUNT> &codec_encoders, encoder_t *chosen) {
    if (chosen) {
      for (int format : {format_h264, format_hevc, format_av1}) {
        if (encoder_supports_video_format(*chosen, format)) {
          codec_encoders[format] = chosen;
        }
      }
    }
  }

  /**
   * @brief Move a candidate to the front of the legacy candidate list, if present.
   *
   * @param legacy_candidates Candidate encoders in preference order.
   * @param encoder Encoder to prioritize.
   */
  static void prioritize_legacy_encoder(std::vector<encoder_t *> &legacy_candidates, encoder_t *encoder) {
    const auto position = std::find(legacy_candidates.begin(), legacy_candidates.end(), encoder);
    if (position != legacy_candidates.end()) {
      std::rotate(legacy_candidates.begin(), position, std::next(position));
    }
  }

  /**
   * @brief Probe the legacy MPEG-2 and H.263+ encoders, preferring the chosen and configured encoders.
   *
   * @param codec_encoders Selected encoder for each wire codec, updated in place.
   * @param modes Baseline and legacy codec modes, updated in place when a legacy codec is unavailable.
   */
  static void probe_legacy_encoders(std::array<encoder_t *, VIDEO_FORMAT_COUNT> &codec_encoders, probed_codec_modes_t &modes) {
    // A failed modern probe must not remove a valid legacy encoder from consideration.
    std::vector<encoder_t *> legacy_candidates(std::begin(encoders), std::end(encoders));
    prioritize_legacy_encoder(legacy_candidates, chosen_encoder);
    for (auto *encoder : encoders) {
      if (encoder->name == config::video.encoder) {
        prioritize_legacy_encoder(legacy_candidates, encoder);
        break;
      }
    }
    for (const auto &[format, mode] : {std::pair {format_mpeg2, &modes.mpeg2}, std::pair {format_h263p, &modes.h263p}}) {
      if (*mode == 2) {
        codec_encoders[format] = select_legacy_encoder(legacy_candidates, format, validate_legacy_codec);
        if (!codec_encoders[format]) {
          BOOST_LOG(warning) << "No encoder supports legacy video format [" << format << ']';
          *mode = 1;
        }
      }
    }
  }

  /**
   * @brief Check whether probing found neither a modern nor a legacy encoder.
   *
   * @param codec_encoders Selected encoder for each wire codec.
   * @return True when no encoder of any kind was selected.
   */
  static bool no_encoder_found(const std::array<encoder_t *, VIDEO_FORMAT_COUNT> &codec_encoders) {
    return !chosen_encoder && !codec_encoders[format_mpeg2] && !codec_encoders[format_h263p];
  }

  /**
   * @brief Log the fatal startup message for a probe that found no encoder at all.
   */
  static void log_no_encoder_failure() {
    const auto output_name {display_device::map_output_name(config::video.output_name)};
    BOOST_LOG(fatal) << "Unable to find display or encoder during startup."sv;
    if (!config::video.adapter_name.empty() || !output_name.empty()) {
      BOOST_LOG(fatal) << "Please ensure your manually chosen GPU and monitor are connected and powered on."sv;
    } else {
      BOOST_LOG(fatal) << "Please check that a display is connected and powered on."sv;
    }
  }

  /**
   * @brief Dump the debug capability flags for one codec.
   *
   * @param label Short codec label printed in the header, such as "h264".
   * @param codec Codec capabilities to dump.
   */
  static void log_codec_flags(std::string_view label, const encoder_t::codec_t &codec) {
    BOOST_LOG(debug) << "------  "sv << label << " ------"sv;
    for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
      auto flag = static_cast<encoder_t::flag_e>(x);
      BOOST_LOG(debug) << encoder_t::from_flag(flag) << (codec[flag] ? ": supported"sv : ": unsupported"sv);
    }
    BOOST_LOG(debug) << "-------------------"sv;
  }

  /**
   * @brief Publish and log the selected encoder's capabilities and found codecs.
   *
   * @param encoder Selected encoder, already validated.
   */
  static void log_selected_encoder(const encoder_t &encoder) {
    record_encoder_probe_results(encoder);

    log_codec_flags("h264", encoder.h264);
    BOOST_LOG(info) << "Found H.264 encoder: "sv << encoder.h264.name << " ["sv << encoder.name << ']';

    if (encoder.hevc[encoder_t::PASSED]) {
      log_codec_flags("hevc", encoder.hevc);
      BOOST_LOG(info) << "Found HEVC encoder: "sv << encoder.hevc.name << " ["sv << encoder.name << ']';
    }

    if (encoder.av1[encoder_t::PASSED]) {
      log_codec_flags("av1", encoder.av1);
      BOOST_LOG(info) << "Found AV1 encoder: "sv << encoder.av1.name << " ["sv << encoder.name << ']';
    }

    if (active_hevc_mode == 0) {
      active_hevc_mode = auto_codec_mode(encoder.hevc);
      BOOST_LOG(debug) << "ENCODER STATUS ACTIVE_HEVC_MODE: "sv << active_hevc_mode;
    }

    if (active_av1_mode == 0) {
      active_av1_mode = auto_codec_mode(encoder.av1);
      BOOST_LOG(debug) << "ENCODER STATUS ACTIVE_AV1_MODE: "sv << active_av1_mode;
    }
  }

  /**
   * @brief Report probe results: found encoders, legacy backends and final mode defaults.
   *
   * @param codec_encoders Selected encoder for each wire codec.
   * @param modes Baseline and legacy codec modes, updated in place for zero modes.
   */
  static void report_probe_results(const std::array<encoder_t *, VIDEO_FORMAT_COUNT> &codec_encoders, probed_codec_modes_t &modes) {
    BOOST_LOG(info);
    BOOST_LOG(info) << "// Ignore any errors mentioned above, they are not relevant. //"sv;
    BOOST_LOG(info);

    if (chosen_encoder) {
      log_selected_encoder(*chosen_encoder);
    } else {
      active_hevc_mode = 1;
      active_av1_mode = 1;
    }
    for (int format : {format_mpeg2, format_h263p}) {
      if (auto *backend = codec_encoders[format]) {
        config_t config {};
        config.videoFormat = format;
        BOOST_LOG(info) << "Found legacy encoder: " << backend->codec_from_config(config).name << " [" << backend->name << ']';
      }
    }

    if (modes.mpeg2 == 0) {
      modes.mpeg2 = 1;
    }

    if (modes.h263p == 0) {
      modes.h263p = 1;
    }
  }

  int probe_encoders(bool input_only) {
    if (!allow_encoder_probing(display_device::enumerate_devices())) {
      // Error already logged
      return -1;
    }

    auto encoder_list = encoders;
    auto &[codec_encoders, modes] = encoder_probe_state();

    // Legacy settings are read at startup. Cache their results alongside the modern probe.
    if (is_encoder_probe_cacheable(chosen_encoder) && !platf::needs_encoder_reenumeration()) {
      return 0;
    }

    // Restart encoder selection
    auto previous_encoder = chosen_encoder;
    chosen_encoder = nullptr;
    codec_encoders.fill(nullptr);
    active_hevc_mode = config::video.hevc_mode;
    active_av1_mode = config::video.av1_mode;
    modes.mpeg2 = config::video.mpeg2_mode;
    modes.h263p = config::video.h263p_mode;
    reset_encoder_probe_results();

    if (!config::video.encoder.empty()) {
      // If there is a specific encoder specified, use it if it passes validation
      chosen_encoder = find_named_encoder(encoder_list, previous_encoder, input_only);

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder matching ["sv << config::video.encoder << ']';
      }
    }

    BOOST_LOG(info) << "// Testing for available encoders, this may generate errors. You can safely ignore those errors. //"sv;

    // If we haven't found an encoder yet, but we want one with specific codec support, search for that now.
    if (chosen_encoder == nullptr && (active_hevc_mode >= 2 || active_av1_mode >= 2)) {
      chosen_encoder = find_codec_requirement_encoder(encoder_list, previous_encoder, input_only);

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder that meets codec requirements"sv;
      }
    }

    // If no encoder was specified or the specified encoder was unusable, keep trying
    // the remaining encoders until we find one that passes validation.
    if (chosen_encoder == nullptr) {
      chosen_encoder = find_any_encoder(encoder_list, previous_encoder, input_only);
    }

    publish_chosen_encoder_formats(codec_encoders, chosen_encoder);
    probe_legacy_encoders(codec_encoders, modes);

    if (no_encoder_found(codec_encoders)) {
      log_no_encoder_failure();
      return -1;
    }

    report_probe_results(codec_encoders, modes);
    return 0;
  }

  /**
   * @brief Initialize AVCodec hardware input buffers for VA-API.
   */
  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    // If an egl hwdevice
    if (encode_device->init_hw_device) {
      if (encode_device->init_hw_device(encode_device, &hw_device_buf)) {
        return -1;
      }

      return hw_device_buf;
    }

    auto render_device = platf::resolve_render_device();

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VAAPI, render_device.empty() ? nullptr : render_device.c_str(), nullptr, 0);
    if (status < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
      BOOST_LOG(error) << "Failed to create a VAAPI device: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

#ifdef SUNSHINE_BUILD_VULKAN
  util::Either<avcodec_buffer_t, int> vulkan_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    if (encode_device && encode_device->init_hw_device) {
      if (encode_device->init_hw_device(encode_device, &hw_device_buf)) {
        return -1;
      }
      return hw_device_buf;
    }

    // Try render device path first, auto-detecting the GPU with a connected display
    auto render_device = platf::resolve_render_device();

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VULKAN, render_device.c_str(), nullptr, 0);
    if (status >= 0) {
      BOOST_LOG(info) << "Using Vulkan device: "sv << render_device;
      return hw_device_buf;
    }

    // Fallback: try device indices for multi-GPU systems
    const std::array<const char *, 4> devices = {"1", "0", "2", "3"};
    for (auto device : devices) {
      status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VULKAN, device, nullptr, 0);
      if (status >= 0) {
        BOOST_LOG(info) << "Using Vulkan device index: "sv << device;
        return hw_device_buf;
      }
    }

    BOOST_LOG(error) << "Failed to create a Vulkan device"sv;
    return -1;
  }
#endif

  /**
   * @brief Initialize AVCodec hardware input buffers for CUDA.
   */
  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 1 /* AV_CUDA_USE_PRIMARY_CONTEXT */);
    if (status < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> string;
      BOOST_LOG(error) << "Failed to create a CUDA device: "sv << av_make_error_string(string.data(), AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

#ifdef _WIN32
}

/**
 * @brief No-op lock callback used when FFmpeg requires a D3D11VA lock function.
 */
void do_nothing(void *) {  // NOSONAR(cpp:S5008): FFmpeg's D3D11VA lock callbacks require a void pointer for user data.
}

namespace video {
  /**
   * @brief Create an FFmpeg D3D11VA hardware device from Sunshine's DXGI device.
   */
  util::Either<avcodec_buffer_t, int> dxgi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t ctx_buf {av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)};
    auto ctx = (AVD3D11VADeviceContext *) ((AVHWDeviceContext *) ctx_buf->data)->hwctx;

    std::fill_n((std::uint8_t *) ctx, sizeof(AVD3D11VADeviceContext), 0);

    auto device = encode_device->d3d11_device;

    device->AddRef();
    ctx->device = device;

    ctx->lock_ctx = (void *) 1;
    ctx->lock = do_nothing;
    ctx->unlock = do_nothing;

    auto err = av_hwdevice_ctx_init(ctx_buf.get());
    if (err) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Failed to create FFMpeg hardware device context: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return err;
    }

    return ctx_buf;
  }
#endif

  /**
   * @brief Start capture async.
   */
  int start_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    capture_thread_ctx.reinit_event.reset();

    capture_thread_ctx.capture_ctx_queue = std::make_shared<safe::queue_t<capture_ctx_t>>(30);

    capture_thread_ctx.capture_thread = std::jthread {
      captureThread,
      capture_thread_ctx.capture_ctx_queue,
      std::ref(capture_thread_ctx.display_wp),
      std::ref(capture_thread_ctx.reinit_event)
    };

    return 0;
  }

  /**
   * @brief Stop capture async processing.
   */
  void end_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    capture_thread_ctx.capture_ctx_queue->stop();

    capture_thread_ctx.capture_thread.join();
  }

  /**
   * @brief Start the synchronous worker for one encoder capture group.
   *
   * @param context Encoder-specific queue and owned worker thread.
   * @return Zero after starting the worker.
   */
  int start_capture_sync(capture_thread_sync_ctx_t &context) {
    context.capture_thread = std::jthread {captureThreadSync, std::ref(context)};
    return 0;
  }

  /**
   * @brief Stop and join a synchronous group before destroying its queue.
   *
   * @param context Encoder-specific worker whose last stream has left.
   */
  void end_capture_sync(capture_thread_sync_ctx_t &context) {
    context.encode_session_ctx_queue.stop();
    context.capture_thread.join();
  }

  /**
   * @brief Map an FFmpeg hardware device type to Sunshine's capture memory type.
   */
  platf::mem_type_e map_base_dev_type(AVHWDeviceType type) {
    using enum platf::mem_type_e;
    switch (type) {
      case AV_HWDEVICE_TYPE_D3D11VA:
        return dxgi;
      case AV_HWDEVICE_TYPE_VAAPI:
        return vaapi;
#ifdef SUNSHINE_BUILD_VULKAN
      case AV_HWDEVICE_TYPE_VULKAN:
        return vulkan;
#endif
      case AV_HWDEVICE_TYPE_CUDA:
        return cuda;
      case AV_HWDEVICE_TYPE_NONE:
        return system;
      default:
        return unknown;
    }

    return unknown;
  }

  /**
   * @brief Map an FFmpeg pixel format to Sunshine's pixel format.
   */
  platf::pix_fmt_e map_pix_fmt(AVPixelFormat fmt) {
    using enum platf::pix_fmt_e;
    switch (fmt) {
      case AV_PIX_FMT_VUYX:
        return ayuv;
      case AV_PIX_FMT_XV30:
        return y410;
      case AV_PIX_FMT_YUV420P10:
        return yuv420p10;
      case AV_PIX_FMT_YUV420P:
        return yuv420p;
      case AV_PIX_FMT_NV12:
        return nv12;
      case AV_PIX_FMT_P010:
        return p010;
      case AV_PIX_FMT_YUV444P:
        return yuv444p;
      case AV_PIX_FMT_YUV444P16:
        return yuv444p16;
      default:
        return unknown;
    }

    return unknown;
  }

}  // namespace video
