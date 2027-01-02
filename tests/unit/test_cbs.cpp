/**
 * @file tests/unit/test_cbs.cpp
 * @brief Regression tests for typed H.264 and HEVC parameter-set serialization.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <memory>
#include <span>
#include <vector>

// local includes
#include <src/cbs.h>
#include <src/video.h>

namespace {
  // Annex B type 12 filler without the final rbsp_stop_one_bit.
  constexpr std::array<std::uint8_t, 6> truncated_filler {0, 0, 1, 0x0c, 0xff, 0xff};

  /**
   * @brief Release a packet allocated by FFmpeg.
   * @param packet Packet whose encoded payload is released.
   */
  void release_packet(AVPacket *packet) {
    av_packet_free(&packet);
  }

  /**
   * @brief Verify parameter-set rewriting with real software-encoder output.
   */
  struct CodedBitstreamTest: testing::TestWithParam<AVCodecID> {};
}  // namespace

TEST_P(CodedBitstreamTest, RewrittenParameterSetsRetainValidVuiMetadata) {
  const auto codec_id = GetParam();
  const auto *codec = avcodec_find_encoder_by_name(codec_id == AV_CODEC_ID_H264 ? "libx264" : "libx265");
  ASSERT_NE(codec, nullptr);
  video::avcodec_ctx_t context {avcodec_alloc_context3(codec)};
  ASSERT_NE(context.get(), nullptr);
  context->width = 64;
  context->height = 64;
  context->pix_fmt = AV_PIX_FMT_YUV420P;
  context->time_base = {1, 30};
  context->framerate = {30, 1};
  context->gop_size = 1;
  context->max_b_frames = 0;
  context->refs = 1;
  context->color_range = AVCOL_RANGE_MPEG;
  context->color_primaries = AVCOL_PRI_BT709;
  context->color_trc = AVCOL_TRC_BT709;
  context->colorspace = AVCOL_SPC_BT709;

  AVDictionary *options = nullptr;
  auto free_options = util::fail_guard([&options] {
    av_dict_free(&options);
  });
  av_dict_set(&options, "preset", "ultrafast", 0);
  av_dict_set(&options, "tune", "zerolatency", 0);
  if (codec_id == AV_CODEC_ID_H264) {
    av_dict_set(&options, "x264-params", "repeat-headers=1:threads=1", 0);
  } else {
    av_dict_set(&options, "x265-params", "repeat-headers=1:pools=none:frame-threads=1", 0);
  }
  ASSERT_EQ(avcodec_open2(context.get(), codec, &options), 0);

  video::avcodec_frame_t frame {av_frame_alloc()};
  ASSERT_NE(frame.get(), nullptr);
  frame->width = context->width;
  frame->height = context->height;
  frame->format = context->pix_fmt;
  frame->pts = 0;
  ASSERT_EQ(av_frame_get_buffer(frame.get(), 0), 0);
  for (int plane = 0; plane < 3; ++plane) {
    const auto height = plane == 0 ? frame->height : frame->height / 2;
    std::fill_n(frame->data[plane], frame->linesize[plane] * height, plane == 0 ? 16 : 128);
  }
  ASSERT_EQ(avcodec_send_frame(context.get(), frame.get()), 0);
  util::safe_ptr<AVPacket, &release_packet> packet {av_packet_alloc()};
  ASSERT_NE(packet.get(), nullptr);
  ASSERT_EQ(avcodec_receive_packet(context.get(), packet.get()), 0);
  ASSERT_TRUE(cbs::validate_sps(packet.get(), codec_id));

  const std::vector<std::uint8_t> original_packet(packet->data, packet->data + packet->size);
  std::vector<std::uint8_t> rewritten(packet->data, packet->data + packet->size);
  const auto replace_unit = [&rewritten](const cbs::nal_t &unit) {
    const auto original = std::ranges::search(rewritten, unit.old);
    if (original.empty()) {
      return false;
    }
    const auto position = rewritten.erase(original.begin(), original.end());
    rewritten.insert(position, unit._new.begin(), unit._new.end());
    return true;
  };
  if (codec_id == AV_CODEC_ID_H264) {
    const auto result = cbs::make_sps_h264(context.get(), packet.get());
    ASSERT_GT(result.sps.old.size(), 0U);
    ASSERT_GT(result.sps._new.size(), 0U);
    ASSERT_TRUE(replace_unit(result.sps));

    // Appending malformed filler must leave the active SPS and its replacement unchanged.
    util::safe_ptr<AVPacket, &release_packet> padded {av_packet_clone(packet.get())};
    ASSERT_NE(padded.get(), nullptr);
    ASSERT_EQ(av_grow_packet(padded.get(), truncated_filler.size()), 0);
    std::ranges::copy(truncated_filler, padded->data + packet->size);

    EXPECT_TRUE(cbs::validate_sps(padded.get(), codec_id));
    const auto padded_result = cbs::make_sps_h264(context.get(), padded.get());
    EXPECT_TRUE(std::ranges::equal(padded_result.sps.old, result.sps.old));
    EXPECT_TRUE(std::ranges::equal(padded_result.sps._new, result.sps._new));
    EXPECT_TRUE(std::ranges::equal(original_packet, std::span(padded->data, packet->size)));
    EXPECT_TRUE(std::ranges::equal(truncated_filler, std::span(padded->data + packet->size, truncated_filler.size())));
  } else {
    const auto result = cbs::make_sps_hevc(context.get(), packet.get());
    ASSERT_GT(result.vps.old.size(), 0U);
    ASSERT_GT(result.vps._new.size(), 0U);
    ASSERT_GT(result.sps.old.size(), 0U);
    ASSERT_GT(result.sps._new.size(), 0U);
    ASSERT_TRUE(replace_unit(result.vps));
    ASSERT_TRUE(replace_unit(result.sps));
  }
  EXPECT_TRUE(std::ranges::equal(original_packet, std::span(packet->data, packet->size)));
  util::safe_ptr<AVPacket, &release_packet> rewritten_packet {av_packet_alloc()};
  ASSERT_NE(rewritten_packet.get(), nullptr);
  ASSERT_EQ(av_new_packet(rewritten_packet.get(), static_cast<int>(rewritten.size())), 0);
  std::ranges::copy(rewritten, rewritten_packet->data);
  EXPECT_TRUE(cbs::validate_sps(rewritten_packet.get(), codec_id));
}

TEST(CodedBitstreamH264Test, RejectsMissingOrTruncatedSps) {
  constexpr std::array<std::uint8_t, 6> truncated_sps {0, 0, 1, 0x67, 0x64, 0x00};
  video::avcodec_ctx_t context {avcodec_alloc_context3(nullptr)};
  ASSERT_NE(context.get(), nullptr);
  for (const auto &bytes : {truncated_filler, truncated_sps}) {
    util::safe_ptr<AVPacket, &release_packet> packet {av_packet_alloc()};
    ASSERT_NE(packet.get(), nullptr);
    ASSERT_EQ(av_new_packet(packet.get(), bytes.size()), 0);
    std::ranges::copy(bytes, packet->data);
    EXPECT_FALSE(cbs::validate_sps(packet.get(), AV_CODEC_ID_H264));
    const auto result = cbs::make_sps_h264(context.get(), packet.get());
    EXPECT_EQ(result.sps.old.size(), 0U);
    EXPECT_EQ(result.sps._new.size(), 0U);
  }
}

INSTANTIATE_TEST_SUITE_P(SoftwareCodecs, CodedBitstreamTest, testing::Values(AV_CODEC_ID_H264, AV_CODEC_ID_HEVC));
