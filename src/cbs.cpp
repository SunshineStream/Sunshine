/**
 * @file src/cbs.cpp
 * @brief Definitions for FFmpeg Coded Bitstream API.
 */
#include <array>
extern "C" {
// lib includes
#include <libavcodec/avcodec.h>
#include <libavcodec/cbs_h264.h>
#include <libavcodec/cbs_h265.h>
#include <libavcodec/h264_levels.h>
#include <libavutil/pixdesc.h>
}

// local includes
#include "cbs.h"
#include "logging.h"
#include "utility.h"

using namespace std::literals;

namespace cbs {
  /**
   * @brief Release an FFmpeg coded bitstream context.
   *
   * @param c Context pointer owned by the safe pointer wrapper.
   */
  void close(CodedBitstreamContext *c) {
    ff_cbs_close(&c);
  }

  /**
   * @brief Owning coded bitstream context pointer that calls ff_cbs_close.
   */
  using ctx_t = util::safe_ptr<CodedBitstreamContext, &close>;

  /**
   * @brief Owns an FFmpeg coded bitstream fragment and frees fragment buffers on destruction.
   */
  class frag_t: public CodedBitstreamFragment {
  public:
    /**
     * @brief Move-construct a coded bitstream fragment and transfer FFmpeg-owned buffers.
     *
     * @param o Fragment whose allocated buffers are transferred to this instance.
     */
    frag_t(frag_t &&o) {
      std::copy((std::uint8_t *) &o, (std::uint8_t *) (&o + 1), (std::uint8_t *) this);

      o.data = nullptr;
      o.units = nullptr;
    };

    frag_t() {
      std::fill_n((std::uint8_t *) this, sizeof(*this), 0);
    }

    /**
     * @brief Move-assign a coded bitstream fragment and transfer FFmpeg-owned buffers.
     *
     * @param o Fragment whose allocated buffers are transferred to this instance.
     * @return Reference to this fragment.
     */
    frag_t &operator=(frag_t &&o) {
      std::copy((std::uint8_t *) &o, (std::uint8_t *) (&o + 1), (std::uint8_t *) this);

      o.data = nullptr;
      o.units = nullptr;

      return *this;
    };

    ~frag_t() {
      if (data || units) {
        ff_cbs_fragment_free(this);
      }
    }
  };

  /**
   * @brief Serialize a mutable copy of a coded bitstream unit without modifying its source.
   *
   * @param cbs_ctx Coded bitstream context initialized for the codec.
   * @param nal NAL unit type to insert into the fragment.
   * @tparam Unit Complete codec-specific parameter-set type.
   * @param unit Parameter set to copy for FFmpeg's mutable writer interface.
   * @param codec_id FFmpeg codec identifier used by the context.
   * @return Serialized NAL unit bytes, or an empty buffer if FFmpeg rejects the fragment.
   */
  template<class Unit>
  util::buffer_t<std::uint8_t> write(cbs::ctx_t &cbs_ctx, std::uint8_t nal, const Unit &unit, AVCodecID codec_id) {
    // Parameter sets can be too large for the stack, and the fragment borrows this mutable copy.
    auto content = std::make_unique<Unit>(unit);
    cbs::frag_t frag;
    auto err = ff_cbs_insert_unit_content(&frag, -1, nal, content.get(), nullptr);
    if (err < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Could not insert NAL unit SPS: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return {};
    }

    err = ff_cbs_write_fragment_data(cbs_ctx.get(), &frag);
    if (err < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Could not write fragment data: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return {};
    }

    // frag.data_size * 8 - frag.data_bit_padding == bits in fragment
    util::buffer_t<std::uint8_t> data {frag.data_size};
    std::copy_n(frag.data, frag.data_size, std::begin(data));

    return data;
  }

  /**
   * @brief Serialize a prepared coded bitstream unit with a temporary context.
   *
   * @param nal NAL unit type to insert into the fragment.
   * @tparam Unit Complete codec-specific parameter-set type.
   * @param unit Parameter set to copy for FFmpeg's mutable writer interface.
   * @param codec_id FFmpeg codec identifier used to initialize the temporary context.
   * @return Serialized NAL unit bytes, or an empty buffer if FFmpeg rejects the fragment.
   */
  template<class Unit>
  util::buffer_t<std::uint8_t> write(std::uint8_t nal, const Unit &unit, AVCodecID codec_id) {
    cbs::ctx_t cbs_ctx;
    ff_cbs_init(&cbs_ctx, codec_id, nullptr);

    return write(cbs_ctx, nal, unit, codec_id);
  }

  /**
   * @brief Build replacement H.264 SPS bytes with Sunshine-required VUI fields.
   */
  h264_t make_sps_h264(const AVCodecContext *avctx, const AVPacket *packet) {
    cbs::ctx_t ctx;
    if (ff_cbs_init(&ctx, AV_CODEC_ID_H264, nullptr)) {
      return {};
    }

    cbs::frag_t frag;

    int err = ff_cbs_read_packet(ctx.get(), &frag, packet);
    if (err < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Couldn't read packet: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return {};
    }

    auto sps_p = ((CodedBitstreamH264Context *) ctx->priv_data)->active_sps;

    // This is a very large struct that cannot safely be stored on the stack
    auto sps = std::make_unique<H264RawSPS>(*sps_p);

    if (avctx->refs > 0) {
      sps->max_num_ref_frames = avctx->refs;
    }

    sps->vui_parameters_present_flag = 1;

    auto &vui = sps->vui;
    std::memset(&vui, 0, sizeof(vui));

    vui.video_format = 5;
    vui.colour_description_present_flag = 1;
    vui.video_signal_type_present_flag = 1;
    vui.video_full_range_flag = avctx->color_range == AVCOL_RANGE_JPEG;
    vui.colour_primaries = avctx->color_primaries;
    vui.transfer_characteristics = avctx->color_trc;
    vui.matrix_coefficients = avctx->colorspace;

    vui.low_delay_hrd_flag = 1 - vui.fixed_frame_rate_flag;

    vui.bitstream_restriction_flag = 1;
    vui.motion_vectors_over_pic_boundaries_flag = 1;
    vui.log2_max_mv_length_horizontal = 16;
    vui.log2_max_mv_length_vertical = 16;
    vui.max_num_reorder_frames = 0;
    vui.max_dec_frame_buffering = sps->max_num_ref_frames;

    cbs::ctx_t write_ctx;
    ff_cbs_init(&write_ctx, AV_CODEC_ID_H264, nullptr);

    return h264_t {
      write(write_ctx, sps->nal_unit_header.nal_unit_type, *sps, AV_CODEC_ID_H264),
      write(ctx, sps_p->nal_unit_header.nal_unit_type, *sps_p, AV_CODEC_ID_H264)
    };
  }

  /**
   * @brief Build replacement HEVC VPS/SPS bytes with Sunshine-required VUI fields.
   */
  hevc_t make_sps_hevc(const AVCodecContext *avctx, const AVPacket *packet) {
    cbs::ctx_t ctx;
    if (ff_cbs_init(&ctx, AV_CODEC_ID_H265, nullptr)) {
      return {};
    }

    cbs::frag_t frag;

    int err = ff_cbs_read_packet(ctx.get(), &frag, packet);
    if (err < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Couldn't read packet: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return {};
    }

    const auto *hevc = static_cast<const CodedBitstreamH265Context *>(ctx->priv_data);
    const auto *vps_p = hevc->active_vps;
    const auto *sps_p = hevc->active_sps;
    if (!vps_p || !sps_p) {
      return {};
    }

    // These are very large structs that cannot safely be stored on the stack
    auto sps = std::make_unique<H265RawSPS>(*sps_p);
    auto vps = std::make_unique<H265RawVPS>(*vps_p);

    vps->profile_tier_level.general_profile_compatibility_flag[4] = 1;
    sps->profile_tier_level.general_profile_compatibility_flag[4] = 1;

    auto &vui = sps->vui;
    std::memset(&vui, 0, sizeof(vui));

    sps->vui_parameters_present_flag = 1;

    // skip sample aspect ratio

    vui.video_format = 5;
    vui.colour_description_present_flag = 1;
    vui.video_signal_type_present_flag = 1;
    vui.video_full_range_flag = avctx->color_range == AVCOL_RANGE_JPEG;
    vui.colour_primaries = avctx->color_primaries;
    vui.transfer_characteristics = avctx->color_trc;
    vui.matrix_coefficients = avctx->colorspace;

    vui.vui_timing_info_present_flag = vps->vps_timing_info_present_flag;
    vui.vui_num_units_in_tick = vps->vps_num_units_in_tick;
    vui.vui_time_scale = vps->vps_time_scale;
    vui.vui_poc_proportional_to_timing_flag = vps->vps_poc_proportional_to_timing_flag;
    vui.vui_num_ticks_poc_diff_one_minus1 = vps->vps_num_ticks_poc_diff_one_minus1;
    vui.vui_hrd_parameters_present_flag = 0;

    vui.bitstream_restriction_flag = 1;
    vui.motion_vectors_over_pic_boundaries_flag = 1;
    vui.restricted_ref_pic_lists_flag = 1;
    vui.max_bytes_per_pic_denom = 0;
    vui.max_bits_per_min_cu_denom = 0;
    vui.log2_max_mv_length_horizontal = 15;
    vui.log2_max_mv_length_vertical = 15;

    cbs::ctx_t write_ctx;
    ff_cbs_init(&write_ctx, AV_CODEC_ID_H265, nullptr);

    return hevc_t {
      nal_t {
        write(write_ctx, vps->nal_unit_header.nal_unit_type, *vps, AV_CODEC_ID_H265),
        write(ctx, vps_p->nal_unit_header.nal_unit_type, *vps_p, AV_CODEC_ID_H265),
      },

      nal_t {
        write(write_ctx, sps->nal_unit_header.nal_unit_type, *sps, AV_CODEC_ID_H265),
        write(ctx, sps_p->nal_unit_header.nal_unit_type, *sps_p, AV_CODEC_ID_H265),
      },
    };
  }

  /**
   * @brief Check whether an encoded H.264 or HEVC packet contains active SPS VUI metadata.
   *
   * @param packet Encoded packet to parse with FFmpeg's coded bitstream reader.
   * @param codec_id FFmpeg codec identifier; expected to be AV_CODEC_ID_H264 or AV_CODEC_ID_H265.
   * @return `true` when the active SPS advertises VUI parameters. An HEVC packet without an active SPS returns `false`.
   */
  bool validate_sps(const AVPacket *packet, int codec_id) {
    cbs::ctx_t ctx;
    if (ff_cbs_init(&ctx, (AVCodecID) codec_id, nullptr)) {
      return false;
    }

    cbs::frag_t frag;

    int err = ff_cbs_read_packet(ctx.get(), &frag, packet);
    if (err < 0) {
      std::array<char, AV_ERROR_MAX_STRING_SIZE> err_str {0};
      BOOST_LOG(error) << "Couldn't read packet: "sv << av_make_error_string(err_str.data(), AV_ERROR_MAX_STRING_SIZE, err);

      return false;
    }

    if (codec_id == AV_CODEC_ID_H264) {
      auto h264 = (CodedBitstreamH264Context *) ctx->priv_data;

      if (!h264->active_sps->vui_parameters_present_flag) {
        return false;
      }

      return true;
    }

    // A valid HEVC packet can contain only non-slice units and activate no SPS.
    const auto *sps = static_cast<const CodedBitstreamH265Context *>(ctx->priv_data)->active_sps;
    return sps && sps->vui_parameters_present_flag;
  }
}  // namespace cbs
