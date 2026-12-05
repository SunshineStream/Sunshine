/**
 * @file tests/unit/platform/macos/test_vt_encoder.mm
 * @brief Unit tests for src/platform/macos/vt_encoder.*.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <array>
  #include <cstdint>
  #include <memory>
  #include <type_traits>
  #include <vector>

  // lib includes
  #import <CoreMedia/CoreMedia.h>
  #import <VideoToolbox/VideoToolbox.h>

  // local includes
  #include <src/platform/macos/av_img_t.h>
  #include <src/platform/macos/display_helpers.h>
  #include <src/platform/macos/vt_encoder.h>
  #include <src/video.h>
  #include <src/video_colorspace.h>

namespace {
  /**
   * @brief Releases a CoreFoundation object owned by a unique pointer.
   */
  struct cf_release_t {
    /**
     * @brief Release the object.
     *
     * @param object CoreFoundation object to release.
     */
    void operator()(CFTypeRef object) const {
      CFRelease(object);
    }
  };

  /**
   * @brief Owning pointer for a CoreFoundation object.
   */
  template<class T>
  using cf_ptr = std::unique_ptr<std::remove_pointer_t<T>, cf_release_t>;

  using bytes_t = std::vector<uint8_t>;

  /**
   * @brief Split an Annex B byte stream into individual NAL unit payloads without start codes.
   *
   * @param data Annex B encoded bitstream bytes.
   * @return Ordered list of NAL units extracted from `data`.
   */
  std::vector<bytes_t> split_annexb_nalus(const bytes_t &data) {
    std::vector<bytes_t> nalus;
    for (size_t i = 0; i + 4 <= data.size();) {
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
        const size_t start = i + 4;
        size_t end = start;
        while (end + 4 <= data.size() &&
               !(data[end] == 0 && data[end + 1] == 0 && data[end + 2] == 0 && data[end + 3] == 1)) {
          ++end;
        }
        if (end + 4 > data.size()) {
          end = data.size();
        }
        nalus.emplace_back(data.begin() + start, data.begin() + end);
        i = end;
      } else {
        ++i;
      }
    }
    return nalus;
  }

  // Parameter sets of a 64x64 stream produced by the VideoToolbox hardware encoder.
  const bytes_t h264_sps = {0x27, 0x64, 0x00, 0x0b, 0xac, 0x56, 0x2c, 0x30, 0xde, 0x04, 0x18, 0x45};
  const bytes_t h264_pps = {0x28, 0xee, 0x3c, 0xb0};
  const bytes_t hevc_vps = {0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0x15, 0xc0, 0x90};
  const bytes_t hevc_sps = {0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0xb0, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x14, 0x20, 0x41, 0xc1, 0x8f, 0x88, 0x15, 0xee, 0x45, 0x95, 0x10};
  const bytes_t hevc_pps = {0x44, 0x01, 0xc0, 0x2c, 0xbc, 0x14, 0xc9};

  const bytes_t h264_idr_slice = {0x65, 0x88, 0x84, 0x00};
  const bytes_t h264_inter_slice = {0x41, 0x9a, 0x02};
  const bytes_t h264_sei = {0x06, 0x05, 0x01, 0x80};
  const bytes_t hevc_idr_slice = {0x26, 0x01, 0xaf, 0x13};

  /**
   * @brief Create an H.264 format description from parameter sets.
   *
   * @param parameter_sets Parameter sets in the order they are stored.
   * @param nal_length_size Size of the AVCC NAL length prefix in bytes.
   * @return Format description.
   */
  cf_ptr<CMFormatDescriptionRef> make_h264_format(const std::vector<bytes_t> &parameter_sets, int nal_length_size = 4) {
    std::vector<const uint8_t *> pointers;
    std::vector<size_t> sizes;
    for (const auto &parameter_set : parameter_sets) {
      pointers.push_back(parameter_set.data());
      sizes.push_back(parameter_set.size());
    }
    CMFormatDescriptionRef format = nullptr;
    EXPECT_EQ(CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, pointers.size(), pointers.data(), sizes.data(), nal_length_size, &format), noErr);
    return cf_ptr<CMFormatDescriptionRef> {format};
  }

  /**
   * @brief Create an HEVC format description from the VPS, SPS, and PPS fixtures with optional extensions.
   *
   * @param extensions Format description extensions dictionary, or null.
   * @return Format description.
   */
  cf_ptr<CMFormatDescriptionRef> make_hevc_format_with_extensions(CFDictionaryRef extensions) {
    const uint8_t *pointers[] = {hevc_vps.data(), hevc_sps.data(), hevc_pps.data()};
    const size_t sizes[] = {hevc_vps.size(), hevc_sps.size(), hevc_pps.size()};
    CMFormatDescriptionRef format = nullptr;
    EXPECT_EQ(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, pointers, sizes, 4, extensions, &format), noErr);
    return cf_ptr<CMFormatDescriptionRef> {format};
  }

  /**
   * @brief Create an HEVC format description from the VPS, SPS and PPS fixtures.
   *
   * @return Format description.
   */
  cf_ptr<CMFormatDescriptionRef> make_hevc_format() {
    return make_hevc_format_with_extensions(nullptr);
  }

  /**
   * @brief Unescape an HEVC prefix SEI NAL unit and extract all parsed SEI payload types.
   *
   * @param nalu Prefix SEI NAL unit bytes starting with the 2-byte NAL header.
   * @return Ordered list of `payloadType` values found inside `nalu`.
   */
  std::vector<size_t> extract_hevc_prefix_sei_payload_types(const bytes_t &nalu) {
    std::vector<size_t> types;
    if (nalu.size() <= 2) {
      return types;
    }

    bytes_t rbsp;
    unsigned zero_count = 0;
    for (size_t k = 2; k < nalu.size(); ++k) {
      const auto byte = nalu[k];
      if (zero_count >= 2 && byte == 3) {
        zero_count = 0;
        continue;
      }
      rbsp.push_back(byte);
      zero_count = byte == 0 ? zero_count + 1 : 0;
    }

    size_t pos = 0;
    while (pos < rbsp.size()) {
      if (rbsp[pos] == 0x80 && std::all_of(rbsp.begin() + static_cast<std::ptrdiff_t>(pos + 1), rbsp.end(), [](uint8_t b) {
            return b == 0;
          })) {
        break;
      }

      size_t payload_type = 0;
      while (pos < rbsp.size() && rbsp[pos] == 0xff) {
        payload_type += 255;
        ++pos;
      }
      if (pos >= rbsp.size()) {
        break;
      }
      payload_type += rbsp[pos++];

      size_t payload_size = 0;
      while (pos < rbsp.size() && rbsp[pos] == 0xff) {
        payload_size += 255;
        ++pos;
      }
      if (pos >= rbsp.size()) {
        break;
      }
      payload_size += rbsp[pos++];

      if (payload_size > rbsp.size() - pos) {
        break;
      }
      types.push_back(payload_type);
      pos += payload_size;
    }
    return types;
  }

  /**
   * @brief Frame NAL units with big-endian length prefixes.
   *
   * @param nals NAL units to frame.
   * @param nal_length_size Size of each length prefix in bytes.
   * @return AVCC payload.
   */
  bytes_t avcc(const std::vector<bytes_t> &nals, int nal_length_size = 4) {
    bytes_t payload;
    for (const auto &nal : nals) {
      for (int shift = (nal_length_size - 1) * 8; shift >= 0; shift -= 8) {
        payload.push_back(static_cast<uint8_t>(nal.size() >> shift));
      }
      payload.insert(payload.end(), nal.begin(), nal.end());
    }
    return payload;
  }

  /**
   * @brief Frame NAL units with Annex-B start codes.
   *
   * @param nals NAL units to frame.
   * @return Annex-B byte stream.
   */
  bytes_t annexb(const std::vector<bytes_t> &nals) {
    bytes_t stream;
    for (const auto &nal : nals) {
      stream.insert(stream.end(), {0, 0, 0, 1});
      stream.insert(stream.end(), nal.begin(), nal.end());
    }
    return stream;
  }

  /**
   * @brief Create a block buffer holding a copy of the given bytes.
   *
   * @param bytes Bytes to copy.
   * @return Block buffer.
   */
  cf_ptr<CMBlockBufferRef> make_block(const bytes_t &bytes) {
    CMBlockBufferRef block = nullptr;
    EXPECT_EQ(CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, nullptr, bytes.size(), kCFAllocatorDefault, nullptr, 0, bytes.size(), 0, &block), kCMBlockBufferNoErr);
    EXPECT_EQ(CMBlockBufferReplaceDataBytes(bytes.data(), block, 0, bytes.size()), kCMBlockBufferNoErr);
    return cf_ptr<CMBlockBufferRef> {block};
  }

  /**
   * @brief Create a single-sample buffer as delivered by a compression session.
   *
   * @param format Format description, or null.
   * @param payload AVCC payload; no data buffer is attached when empty.
   * @param split When nonzero, store the payload in two memory blocks split at this offset.
   * @return Sample buffer.
   */
  cf_ptr<CMSampleBufferRef> make_sample(CMFormatDescriptionRef format, const bytes_t &payload, size_t split = 0) {
    cf_ptr<CMBlockBufferRef> block;
    if (split) {
      CMBlockBufferRef parent = nullptr;
      EXPECT_EQ(CMBlockBufferCreateEmpty(kCFAllocatorDefault, 2, 0, &parent), kCMBlockBufferNoErr);
      block.reset(parent);
      for (const auto &part : {bytes_t(payload.begin(), payload.begin() + split), bytes_t(payload.begin() + split, payload.end())}) {
        auto child = make_block(part);
        EXPECT_EQ(CMBlockBufferAppendBufferReference(parent, child.get(), 0, part.size(), 0), kCMBlockBufferNoErr);
      }
    } else if (!payload.empty()) {
      block = make_block(payload);
    }

    CMSampleBufferRef sample = nullptr;
    const size_t sample_size = payload.size();
    EXPECT_EQ(CMSampleBufferCreateReady(kCFAllocatorDefault, block.get(), format, block ? 1 : 0, 0, nullptr, block ? 1 : 0, block ? &sample_size : nullptr, &sample), noErr);
    return cf_ptr<CMSampleBufferRef> {sample};
  }
}  // namespace

TEST(VTEncoder, H264IdrPrependsParameterSets) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto sample = make_sample(format.get(), avcc({h264_sei, h264_idr_slice}));

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
  EXPECT_EQ(out, annexb({h264_sps, h264_pps, h264_sei, h264_idr_slice}));
}

TEST(VTEncoder, H264InterFrameOmitsParameterSets) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto sample = make_sample(format.get(), avcc({h264_inter_slice, h264_inter_slice}));

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_EQ(out, annexb({h264_inter_slice, h264_inter_slice}));
}

TEST(VTEncoder, HevcIdrPrependsVpsSpsPps) {
  auto format = make_hevc_format();
  auto sample = make_sample(format.get(), avcc({hevc_idr_slice}));

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
  EXPECT_EQ(out, annexb({hevc_vps, hevc_sps, hevc_pps, hevc_idr_slice}));
}

TEST(VTEncoder, HevcIdrAppendsMissingHdrSeiAlongsideUnrelatedPrefixSei) {
  const bytes_t clli_bytes {0x03, 0xe8, 0x01, 0x90};
  cf_ptr<CFDataRef> clli_data {CFDataCreate(kCFAllocatorDefault, clli_bytes.data(), static_cast<CFIndex>(clli_bytes.size()))};
  const void *keys[] = {kCMFormatDescriptionExtension_ContentLightLevelInfo};
  const void *vals[] = {clli_data.get()};
  cf_ptr<CFDictionaryRef> extensions {CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
  auto format = make_hevc_format_with_extensions(extensions.get());

  bytes_t unrelated {0x4e, 0x01, 5, 17};
  unrelated.insert(unrelated.end(), 17, 0x11);
  unrelated.push_back(0x80);
  const bytes_t expected_clli {0x4e, 0x01, 144, 4, 0x03, 0xe8, 0x01, 0x90, 0x80};
  auto sample = make_sample(format.get(), avcc({unrelated, hevc_idr_slice}));

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
  const auto nalus = split_annexb_nalus(out);
  EXPECT_NE(std::find(nalus.begin(), nalus.end(), unrelated), nalus.end());
  EXPECT_NE(std::find(nalus.begin(), nalus.end(), expected_clli), nalus.end());
}

TEST(VTEncoder, HevcIdrAppendsOnlyMissingHdrPayloadAndAvoidsDuplicates) {
  SS_HDR_METADATA metadata {};
  metadata.displayPrimaries[0] = {35400, 14600};
  metadata.displayPrimaries[1] = {8500, 39850};
  metadata.displayPrimaries[2] = {6550, 2300};
  metadata.whitePoint = {15635, 16450};
  metadata.maxDisplayLuminance = 1000;
  metadata.minDisplayLuminance = 50;
  const auto mdcv = platf::vt::encode_mastering_display_color_volume(metadata);
  const bytes_t clli_bytes {0x03, 0xe8, 0x01, 0x90};

  cf_ptr<CFDataRef> mdcv_data {CFDataCreate(kCFAllocatorDefault, mdcv.data(), static_cast<CFIndex>(mdcv.size()))};
  cf_ptr<CFDataRef> clli_data {CFDataCreate(kCFAllocatorDefault, clli_bytes.data(), static_cast<CFIndex>(clli_bytes.size()))};
  const void *keys[] = {
    kCMFormatDescriptionExtension_MasteringDisplayColorVolume,
    kCMFormatDescriptionExtension_ContentLightLevelInfo,
  };
  const void *vals[] = {mdcv_data.get(), clli_data.get()};
  cf_ptr<CFDictionaryRef> extensions {CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
  auto format = make_hevc_format_with_extensions(extensions.get());

  // Existing MDCV payload in the bitstream -> append only CLLI, preserving existing MDCV NAL.
  bytes_t existing_mdcv {0x4e, 0x01, 137, 24};
  existing_mdcv.insert(existing_mdcv.end(), mdcv.begin(), mdcv.end());
  existing_mdcv.push_back(0x80);
  const bytes_t expected_clli {0x4e, 0x01, 144, 4, 0x03, 0xe8, 0x01, 0x90, 0x80};
  {
    auto sample = make_sample(format.get(), avcc({existing_mdcv, hevc_idr_slice}));
    bytes_t out;
    ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
    const auto nalus = split_annexb_nalus(out);
    EXPECT_NE(std::find(nalus.begin(), nalus.end(), existing_mdcv), nalus.end());
    EXPECT_NE(std::find(nalus.begin(), nalus.end(), expected_clli), nalus.end());

    size_t mdcv_count = 0;
    size_t clli_count = 0;
    for (const auto &nalu : nalus) {
      if (((nalu[0] >> 1) & 0x3f) == 39) {
        for (const auto type : extract_hevc_prefix_sei_payload_types(nalu)) {
          mdcv_count += type == 137 ? 1 : 0;
          clli_count += type == 144 ? 1 : 0;
        }
      }
    }
    EXPECT_EQ(mdcv_count, 1u);
    EXPECT_EQ(clli_count, 1u);
  }

  // Existing combined SEI with both MDCV and CLLI -> emit no duplicate HDR SEI NAL.
  bytes_t combined_sei {0x4e, 0x01, 137, 24};
  combined_sei.insert(combined_sei.end(), mdcv.begin(), mdcv.end());
  combined_sei.push_back(144);
  combined_sei.push_back(4);
  combined_sei.insert(combined_sei.end(), clli_bytes.begin(), clli_bytes.end());
  combined_sei.push_back(0x80);
  {
    auto sample = make_sample(format.get(), avcc({combined_sei, hevc_idr_slice}));
    bytes_t out;
    ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
    EXPECT_EQ(out, annexb({hevc_vps, hevc_sps, hevc_pps, combined_sei, hevc_idr_slice}));
  }
}

TEST(VTEncoder, HonorsTwoByteNalLengths) {
  auto format = make_h264_format({h264_sps, h264_pps}, 2);
  auto sample = make_sample(format.get(), avcc({h264_sei, h264_inter_slice}, 2));

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_EQ(out, annexb({h264_sei, h264_inter_slice}));
}

TEST(VTEncoder, ConvertsNoncontiguousBlockBuffers) {
  auto format = make_h264_format({h264_sps, h264_pps});
  const auto payload = avcc({h264_sei, h264_idr_slice});
  // Split inside the second length prefix so neither block holds a whole NAL unit.
  auto sample = make_sample(format.get(), payload, 4 + h264_sei.size() + 2);

  bytes_t out;
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), true, out));
  EXPECT_EQ(out, annexb({h264_sps, h264_pps, h264_sei, h264_idr_slice}));
}

TEST(VTEncoder, AppendsAfterExistingOutput) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto sample = make_sample(format.get(), avcc({h264_inter_slice}));

  bytes_t out = {0xaa, 0xbb};
  ASSERT_TRUE(platf::vt::append_annexb(sample.get(), false, out));
  auto expected = annexb({h264_inter_slice});
  expected.insert(expected.begin(), {0xaa, 0xbb});
  EXPECT_EQ(out, expected);
}

TEST(VTEncoder, RejectsTruncatedNal) {
  auto format = make_h264_format({h264_sps, h264_pps});
  // The second length prefix promises three bytes, but only two follow.
  auto payload = avcc({h264_inter_slice});
  payload.insert(payload.end(), {0, 0, 0, 3, 0x41, 0x9a});
  auto sample = make_sample(format.get(), payload);

  bytes_t out = {0xaa};
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), true, out));
  EXPECT_EQ(out, bytes_t {0xaa});
}

TEST(VTEncoder, RejectsZeroLengthNal) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto payload = avcc({h264_inter_slice});
  payload.insert(payload.end(), {0, 0, 0, 0});
  auto sample = make_sample(format.get(), payload);

  bytes_t out;
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_TRUE(out.empty());
}

TEST(VTEncoder, RejectsTrailingPartialLengthPrefix) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto payload = avcc({h264_inter_slice});
  payload.insert(payload.end(), {0, 0});
  auto sample = make_sample(format.get(), payload);

  bytes_t out;
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_TRUE(out.empty());
}

TEST(VTEncoder, RejectsSampleWithoutFormatDescription) {
  auto sample = make_sample(nullptr, avcc({h264_inter_slice}));

  bytes_t out;
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_TRUE(out.empty());
}

TEST(VTEncoder, RejectsFormatWithoutParameterSets) {
  CMVideoFormatDescriptionRef raw_format = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCMVideoCodecType_H264, 64, 64, nullptr, &raw_format), noErr);
  cf_ptr<CMFormatDescriptionRef> format {raw_format};
  auto sample = make_sample(format.get(), avcc({h264_inter_slice}));

  bytes_t out;
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), false, out));
  EXPECT_TRUE(out.empty());
}

TEST(VTEncoder, RejectsSampleWithoutDataBuffer) {
  auto format = make_h264_format({h264_sps, h264_pps});
  auto sample = make_sample(format.get(), {});

  bytes_t out;
  EXPECT_FALSE(platf::vt::append_annexb(sample.get(), true, out));
  EXPECT_TRUE(out.empty());
}

TEST(VTEncoder, TriesLowLatencyFirstExceptForHevcOnIntel) {
  EXPECT_TRUE(platf::vt::try_low_latency(kCMVideoCodecType_H264, true));
  EXPECT_TRUE(platf::vt::try_low_latency(kCMVideoCodecType_HEVC, true));
  EXPECT_TRUE(platf::vt::try_low_latency(kCMVideoCodecType_H264, false));
  EXPECT_FALSE(platf::vt::try_low_latency(kCMVideoCodecType_HEVC, false));
}

TEST(VTEncoder, CoderSettingMapsToH264EntropyMode) {
  EXPECT_EQ(platf::vt::h264_entropy_mode(1), kVTH264EntropyMode_CABAC);
  EXPECT_EQ(platf::vt::h264_entropy_mode(2), kVTH264EntropyMode_CAVLC);
  // auto parses to 0; the built-in default is -1.
  EXPECT_EQ(platf::vt::h264_entropy_mode(0), nullptr);
  EXPECT_EQ(platf::vt::h264_entropy_mode(-1), nullptr);
}

TEST(VTEncoder, H264ExpectedFrameRateIsCappedAtLevel52) {
  // 3840x2160 is 32400 macroblocks; level 5.2 allows 2073600 per second.
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 3840, 2160, 120), 64);
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 3840, 2160, 90), 64);
  // 2560x1440 is 14400 macroblocks.
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 2560, 1440, 240), 144);
}

TEST(VTEncoder, H264ExpectedFrameRateWithinLevel52IsUnchanged) {
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 3840, 2160, 60), 60);
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 1920, 1080, 120), 120);
  // Partial macroblocks round up: 1920x1080 is 120x68 macroblocks.
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 1920, 1080, 300), 254);
}

TEST(VTEncoder, OtherCodecsAndInvalidSizesAreNotCapped) {
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_HEVC, 3840, 2160, 120), 120);
  EXPECT_EQ(platf::vt::expected_frame_rate(kCMVideoCodecType_H264, 0, 2160, 120), 120);
}

TEST(VTEncoder, MasteringDisplayColorVolumeEncodesGbrBigEndianLayout) {
  SS_HDR_METADATA metadata {};
  // Input uses RGB order; ISO/IEC 23008-2 D.2.28 output must be GBR order.
  metadata.displayPrimaries[0] = {35400, 14600};  // R
  metadata.displayPrimaries[1] = {8500, 39850};  // G
  metadata.displayPrimaries[2] = {6550, 2300};  // B
  metadata.whitePoint = {15635, 16450};
  metadata.maxDisplayLuminance = 1000;
  metadata.minDisplayLuminance = 50;

  const auto actual = platf::vt::encode_mastering_display_color_volume(metadata);
  const std::array<std::uint8_t, 24> expected = {
    0x21,
    0x34,
    0x9b,
    0xaa,  // G (8500, 39850)
    0x19,
    0x96,
    0x08,
    0xfc,  // B (6550, 2300)
    0x8a,
    0x48,
    0x39,
    0x08,  // R (35400, 14600)
    0x3d,
    0x13,
    0x40,
    0x42,  // WP (15635, 16450)
    0x00,
    0x98,
    0x96,
    0x80,  // Max 1000 nits = 10,000,000 (0.0001-nit units)
    0x00,
    0x00,
    0x00,
    0x32,  // Min 0.005 nits = 50 (0.0001-nit units)
  };
  EXPECT_EQ(actual, expected);
}

TEST(VTEncoder, ContentLightLevelInfoOmitsZerosAndEncodesBigEndian) {
  SS_HDR_METADATA metadata {};
  EXPECT_FALSE(platf::vt::encode_content_light_level_info(metadata).has_value());

  metadata.maxContentLightLevel = 1000;
  metadata.maxFrameAverageLightLevel = 400;
  const auto actual = platf::vt::encode_content_light_level_info(metadata);
  ASSERT_TRUE(actual.has_value());
  const std::array<std::uint8_t, 4> expected = {0x03, 0xe8, 0x01, 0x90};
  EXPECT_EQ(*actual, expected);
}

TEST(VTEncoder, EncodesHevcMain10HdrFrameWithMasteringMetadata) {
  int resolved_width = 0;
  int resolved_height = 0;
  int resolved_pixel_format = 0;
  auto device = platf::vt::make_encode_device(
    platf::pix_fmt_e::p010,
    [&](int width, int height) {
      resolved_width = width;
      resolved_height = height;
    },
    [&](int pixel_format) {
      resolved_pixel_format = pixel_format;
    }
  );
  ASSERT_NE(device, nullptr);
  EXPECT_EQ(resolved_pixel_format, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);

  SS_HDR_METADATA metadata {};
  ASSERT_TRUE(platf::display_helpers::populate_hdr_metadata(10.0, 10.0, metadata));
  metadata.maxContentLightLevel = 1000;
  metadata.maxFrameAverageLightLevel = 400;
  device->set_hdr_metadata(metadata);

  video::config_t config {};
  config.width = 1280;
  config.height = 720;
  config.framerate = 60;
  config.bitrate = 20000;
  config.videoFormat = 1;  // HEVC
  config.dynamicRange = 1;
  config.encoderCscMode = 0;

  const auto colorspace = video::colorspace_from_client_config(config, true);
  ASSERT_EQ(colorspace.colorspace, video::colorspace_e::bt2020);
  ASSERT_EQ(colorspace.bit_depth, 10);

  if (!device->init_encoder(config, colorspace)) {
    GTEST_SKIP() << "Hardware VideoToolbox HEVC Main10 encoder is unavailable on this host";
  }
  EXPECT_EQ(resolved_width, 1280);
  EXPECT_EQ(resolved_height, 720);

  CVPixelBufferRef raw_pb = nullptr;
  NSDictionary *attrs = @{
    (NSString *) kCVPixelBufferIOSurfacePropertiesKey: @ {},
  };
  ASSERT_EQ(
    CVPixelBufferCreate(
      kCFAllocatorDefault,
      1280,
      720,
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
      (__bridge CFDictionaryRef) attrs,
      &raw_pb
    ),
    kCVReturnSuccess
  );
  cf_ptr<CVPixelBufferRef> pb {raw_pb};
  platf::display_helpers::fill_black(pb.get());

  CMVideoFormatDescriptionRef raw_format = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb.get(), &raw_format), noErr);
  cf_ptr<CMFormatDescriptionRef> format_desc {raw_format};

  CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
  CMSampleBufferRef raw_sample = nullptr;
  ASSERT_EQ(
    CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb.get(), YES, nullptr, nullptr, format_desc.get(), &timing, &raw_sample),
    noErr
  );
  cf_ptr<CMSampleBufferRef> sample_buf {raw_sample};

  platf::av_img_t img;
  img.sample_buffer = std::make_shared<platf::av_sample_buf_t>(sample_buf.get());
  img.pixel_buffer = std::make_shared<platf::av_pixel_buf_t>(img.sample_buffer->buf);
  img.data = img.pixel_buffer->data();
  img.width = 1280;
  img.height = 720;

  ASSERT_EQ(device->convert(img), 0);
  const auto frame = device->encode_frame(0, true);
  EXPECT_TRUE(frame.idr);
  ASSERT_GT(frame.data.size(), 4u);
  EXPECT_EQ(frame.data[0], 0);
  EXPECT_EQ(frame.data[1], 0);
  EXPECT_EQ(frame.data[2], 0);
  EXPECT_EQ(frame.data[3], 1);
  // Leading NAL unit on an HEVC IDR frame must be VPS (type 32).
  EXPECT_EQ((frame.data[4] >> 1) & 0x3f, 32);

  // Split Annex B stream into NAL units and validate VUI Main10/BT.2020/PQ + enclosing HDR10 prefix SEI.
  const auto nalus = split_annexb_nalus(frame.data);
  ASSERT_GE(nalus.size(), 5u);
  EXPECT_EQ((nalus[0][0] >> 1) & 0x3f, 32);  // VPS
  EXPECT_EQ((nalus[1][0] >> 1) & 0x3f, 33);  // SPS
  EXPECT_EQ((nalus[2][0] >> 1) & 0x3f, 34);  // PPS

  // Re-parse parameter sets alone (no external extensions) to verify VUI and Main10 profile.
  const uint8_t *ps_ptrs[] = {nalus[0].data(), nalus[1].data(), nalus[2].data()};
  const size_t ps_sizes[] = {nalus[0].size(), nalus[1].size(), nalus[2].size()};
  CMFormatDescriptionRef raw_reparsed = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, ps_ptrs, ps_sizes, 4, nullptr, &raw_reparsed), noErr);
  cf_ptr<CMFormatDescriptionRef> reparsed {raw_reparsed};

  const auto bpc = static_cast<CFNumberRef>(CMFormatDescriptionGetExtension(reparsed.get(), CFSTR("BitsPerComponent")));
  int bpc_val = 0;
  ASSERT_TRUE(bpc && CFNumberGetValue(bpc, kCFNumberIntType, &bpc_val));
  EXPECT_EQ(bpc_val, 10);
  EXPECT_TRUE(CFEqual(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_ColorPrimaries), kCMFormatDescriptionColorPrimaries_ITU_R_2020));
  EXPECT_TRUE(CFEqual(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_TransferFunction), kCMFormatDescriptionTransferFunction_SMPTE_ST_2084_PQ));
  EXPECT_TRUE(CFEqual(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_YCbCrMatrix), kCMFormatDescriptionYCbCrMatrix_ITU_R_2020));

  const auto atoms = static_cast<CFDictionaryRef>(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms));
  const auto hvcc = atoms ? static_cast<CFDataRef>(CFDictionaryGetValue(atoms, CFSTR("hvcC"))) : nullptr;
  ASSERT_TRUE(hvcc && CFDataGetLength(hvcc) > 2);
  EXPECT_EQ(CFDataGetBytePtr(hvcc)[1] & 0x1f, 2);  // Main 10 profile_idc

  // Verify an enclosing PREFIX_SEI_NUT (type 39) precedes the IDR VCL NAL and carries MDCV + CLLI.
  std::optional<size_t> sei_index;
  std::optional<size_t> idr_index;
  for (size_t idx = 0; idx < nalus.size(); ++idx) {
    const int type = (nalus[idx][0] >> 1) & 0x3f;
    if (type == 39 && !sei_index) {
      sei_index = idx;
    }
    if (type == 19 || type == 20) {
      idr_index = idx;
      break;
    }
  }
  ASSERT_TRUE(sei_index.has_value());
  ASSERT_TRUE(idr_index.has_value());
  EXPECT_LT(*sei_index, *idr_index);

  const auto &sei_nalu = nalus[*sei_index];
  ASSERT_GE(sei_nalu.size(), 2u);
  EXPECT_EQ(sei_nalu[0], 0x4e);
  EXPECT_EQ(sei_nalu[1], 0x01);

  bytes_t unescaped;
  unsigned zero_count = 0;
  for (size_t k = 2; k < sei_nalu.size(); ++k) {
    const auto byte = sei_nalu[k];
    if (zero_count >= 2 && byte == 3) {
      zero_count = 0;
      continue;
    }
    unescaped.push_back(byte);
    zero_count = byte == 0 ? zero_count + 1 : 0;
  }

  const auto mdcv = platf::vt::encode_mastering_display_color_volume(metadata);
  bytes_t expected_mdcv {137, 24};
  expected_mdcv.insert(expected_mdcv.end(), mdcv.begin(), mdcv.end());
  EXPECT_NE(std::search(unescaped.begin(), unescaped.end(), expected_mdcv.begin(), expected_mdcv.end()), unescaped.end());

  const auto clli = platf::vt::encode_content_light_level_info(metadata);
  ASSERT_TRUE(clli.has_value());
  bytes_t expected_clli {144, 4};
  expected_clli.insert(expected_clli.end(), clli->begin(), clli->end());
  EXPECT_NE(std::search(unescaped.begin(), unescaped.end(), expected_clli.begin(), expected_clli.end()), unescaped.end());
}

TEST(VTEncoder, ConvertsHdrPqFrameForSdrClientSession) {
  auto device = platf::vt::make_encode_device(
    platf::pix_fmt_e::nv12,
    [](int, int) {
    },
    [](int) {
    }
  );
  ASSERT_NE(device, nullptr);

  video::config_t config {};
  config.width = 1280;
  config.height = 720;
  config.framerate = 60;
  config.bitrate = 15000;
  config.videoFormat = 1;  // HEVC SDR
  config.dynamicRange = 0;
  config.encoderCscMode = 2;  // Rec. 709

  const auto colorspace = video::colorspace_from_client_config(config, true);
  ASSERT_EQ(colorspace.colorspace, video::colorspace_e::rec709);
  ASSERT_EQ(colorspace.bit_depth, 8);

  if (!device->init_encoder(config, colorspace)) {
    GTEST_SKIP() << "Hardware VideoToolbox HEVC encoder is unavailable on this host";
  }

  // Feed a 10-bit PQ frame (simulating a shared HDR capture joined by an SDR client).
  CVPixelBufferRef raw_pb = nullptr;
  NSDictionary *attrs = @{
    (NSString *) kCVPixelBufferIOSurfacePropertiesKey: @ {},
  };
  ASSERT_EQ(
    CVPixelBufferCreate(
      kCFAllocatorDefault,
      1280,
      720,
      kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
      (__bridge CFDictionaryRef) attrs,
      &raw_pb
    ),
    kCVReturnSuccess
  );
  cf_ptr<CVPixelBufferRef> pb {raw_pb};
  platf::display_helpers::fill_black(pb.get());
  CVBufferSetAttachment(pb.get(), kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb.get(), kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(pb.get(), kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_2020, kCVAttachmentMode_ShouldPropagate);

  CMVideoFormatDescriptionRef raw_format = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb.get(), &raw_format), noErr);
  cf_ptr<CMFormatDescriptionRef> format_desc {raw_format};

  CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
  CMSampleBufferRef raw_sample = nullptr;
  ASSERT_EQ(
    CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb.get(), YES, nullptr, nullptr, format_desc.get(), &timing, &raw_sample),
    noErr
  );
  cf_ptr<CMSampleBufferRef> sample_buf {raw_sample};

  platf::av_img_t img;
  img.sample_buffer = std::make_shared<platf::av_sample_buf_t>(sample_buf.get());
  img.pixel_buffer = std::make_shared<platf::av_pixel_buf_t>(img.sample_buffer->buf);
  img.data = img.pixel_buffer->data();
  img.width = 1280;
  img.height = 720;

  ASSERT_EQ(device->convert(img), 0);
  const auto frame = device->encode_frame(0, true);
  EXPECT_TRUE(frame.idr);
  ASSERT_GT(frame.data.size(), 4u);

  // Extract VPS, SPS, PPS and verify the SDR client stream stays 8-bit Rec. 709 with no HDR SEI payloads.
  const auto nalus = split_annexb_nalus(frame.data);
  ASSERT_GE(nalus.size(), 4u);
  for (const auto &nalu : nalus) {
    if (((nalu[0] >> 1) & 0x3f) == 39) {
      const auto payload_types = extract_hevc_prefix_sei_payload_types(nalu);
      EXPECT_EQ(std::find(payload_types.begin(), payload_types.end(), 137u), payload_types.end());
      EXPECT_EQ(std::find(payload_types.begin(), payload_types.end(), 144u), payload_types.end());
    }
  }

  const uint8_t *ps_ptrs[] = {nalus[0].data(), nalus[1].data(), nalus[2].data()};
  const size_t ps_sizes[] = {nalus[0].size(), nalus[1].size(), nalus[2].size()};
  CMFormatDescriptionRef raw_reparsed = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, ps_ptrs, ps_sizes, 4, nullptr, &raw_reparsed), noErr);
  cf_ptr<CMFormatDescriptionRef> reparsed {raw_reparsed};

  const auto bpc = static_cast<CFNumberRef>(CMFormatDescriptionGetExtension(reparsed.get(), CFSTR("BitsPerComponent")));
  int bpc_val = 0;
  ASSERT_TRUE(bpc && CFNumberGetValue(bpc, kCFNumberIntType, &bpc_val));
  EXPECT_EQ(bpc_val, 8);
  EXPECT_TRUE(CFEqual(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_ColorPrimaries), kCMFormatDescriptionColorPrimaries_ITU_R_709_2));
  EXPECT_TRUE(CFEqual(CMFormatDescriptionGetExtension(reparsed.get(), kCMFormatDescriptionExtension_TransferFunction), kCMFormatDescriptionTransferFunction_ITU_R_709_2));
}
#endif
