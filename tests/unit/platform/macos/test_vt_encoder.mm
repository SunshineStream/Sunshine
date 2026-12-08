/**
 * @file tests/unit/platform/macos/test_vt_encoder.mm
 * @brief Unit tests for src/platform/macos/vt_encoder.*.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <chrono>
  #include <condition_variable>
  #include <cstdint>
  #include <memory>
  #include <mutex>
  #include <optional>
  #include <thread>
  #include <type_traits>
  #include <vector>

  // lib includes
  #import <CoreMedia/CoreMedia.h>
  #import <CoreVideo/CoreVideo.h>
  #import <VideoToolbox/VideoToolbox.h>

  // local includes
  #include <src/platform/macos/av_img_t.h>
  #include <src/platform/macos/vt_encoder.h>
  #include <src/video.h>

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
   * @brief Create an HEVC format description from the VPS, SPS and PPS fixtures.
   *
   * @return Format description.
   */
  cf_ptr<CMFormatDescriptionRef> make_hevc_format() {
    const uint8_t *pointers[] = {hevc_vps.data(), hevc_sps.data(), hevc_pps.data()};
    const size_t sizes[] = {hevc_vps.size(), hevc_sps.size(), hevc_pps.size()};
    CMFormatDescriptionRef format = nullptr;
    EXPECT_EQ(CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, 3, pointers, sizes, 4, nullptr, &format), noErr);
    return cf_ptr<CMFormatDescriptionRef> {format};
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

  /**
   * @brief Create a captured image backed by an IOSurface NV12 pixel buffer, like ScreenCaptureKit delivers.
   *
   * @param width Width in pixels.
   * @param height Height in pixels.
   * @param luma Value written to every luma sample.
   * @return Image holding the sample and pixel buffers.
   */
  std::shared_ptr<platf::av_img_t> make_nv12_image(int width, int height, uint8_t luma) {
    const void *keys[] = {kCVPixelBufferIOSurfacePropertiesKey};
    cf_ptr<CFDictionaryRef> empty {CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    const void *values[] = {empty.get()};
    cf_ptr<CFDictionaryRef> attributes {CFDictionaryCreate(kCFAllocatorDefault, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};

    CVPixelBufferRef raw_pixel_buffer = nullptr;
    EXPECT_EQ(CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attributes.get(), &raw_pixel_buffer), kCVReturnSuccess);
    cf_ptr<CVPixelBufferRef> pixel_buffer {raw_pixel_buffer};
    CVPixelBufferLockBaseAddress(raw_pixel_buffer, 0);
    for (size_t plane = 0; plane < 2; ++plane) {
      auto *base = static_cast<uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(raw_pixel_buffer, plane));
      const auto size = CVPixelBufferGetBytesPerRowOfPlane(raw_pixel_buffer, plane) * CVPixelBufferGetHeightOfPlane(raw_pixel_buffer, plane);
      std::fill(base, base + size, plane == 0 ? luma : 128);
    }
    CVPixelBufferUnlockBaseAddress(raw_pixel_buffer, 0);

    CMVideoFormatDescriptionRef raw_format = nullptr;
    EXPECT_EQ(CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, raw_pixel_buffer, &raw_format), noErr);
    cf_ptr<CMFormatDescriptionRef> format {raw_format};
    CMSampleTimingInfo timing {kCMTimeInvalid, kCMTimeZero, kCMTimeInvalid};
    CMSampleBufferRef raw_sample = nullptr;
    EXPECT_EQ(CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, raw_pixel_buffer, raw_format, &timing, &raw_sample), noErr);
    cf_ptr<CMSampleBufferRef> sample {raw_sample};

    auto image = std::make_shared<platf::av_img_t>();
    image->sample_buffer = std::make_shared<platf::av_sample_buf_t>(raw_sample);
    image->pixel_buffer = std::make_shared<platf::av_pixel_buf_t>(raw_sample);
    image->width = width;
    image->height = height;
    return image;
  }

  /**
   * @brief Collects the frames a VideoToolbox encode device delivers.
   */
  struct frame_collector_t {
    std::mutex mutex;  ///< Guards frames.
    std::condition_variable cv;  ///< Signaled when a frame arrives.
    std::vector<platf::vt_encoded_frame> frames;  ///< Frames in the order they arrived.

    /**
     * @brief Make a sink that appends to this collector.
     *
     * @return Sink for encode_frame().
     */
    platf::vt_frame_sink_t sink() {
      return [this](platf::vt_encoded_frame &&frame) {
        std::lock_guard lg {mutex};
        frames.push_back(std::move(frame));
        cv.notify_all();
      };
    }

    /**
     * @brief Number of frames received so far.
     *
     * @return Frame count.
     */
    size_t count() {
      std::lock_guard lg {mutex};
      return frames.size();
    }

    /**
     * @brief Wait until a number of frames have arrived.
     *
     * @param n Frame count to wait for.
     * @return True when they arrived within a second.
     */
    bool wait_for(size_t n) {
      std::unique_lock lock {mutex};
      return cv.wait_for(lock, std::chrono::seconds(1), [&] {
        return frames.size() >= n;
      });
    }
  };

  /**
   * @brief Fixture that creates a hardware VideoToolbox encode device, skipping when none is available.
   */
  class VTEncodeDeviceTest: public BaseTest, public ::testing::WithParamInterface<int> {
  protected:
    static constexpr int width = 640;  ///< Encoded width.
    static constexpr int height = 360;  ///< Encoded height.

    void SetUp() override {
      BaseTest::SetUp();
      device = platf::vt::make_encode_device(platf::pix_fmt_e::nv12, [](int, int) {
      },
                                             [](int) {
                                             });
      ASSERT_TRUE(device);
      const video::config_t config {width, height, 60, 0, 6000, 1, 1, 0, GetParam(), 0, 0, 0};
      device->colorspace = video::colorspace_from_client_config(config, false);
      if (!device->init_encoder(config, device->colorspace)) {
        GTEST_SKIP() << "No hardware VideoToolbox encoder is available";
      }
    }

    /**
     * @brief Supply an image and submit it.
     *
     * @param image Image to encode.
     * @param frame_index Frame index to submit.
     * @param force_idr Whether to request an IDR frame.
     * @return Whether the submission succeeded.
     */
    bool submit(platf::av_img_t &image, uint64_t frame_index, bool force_idr = false) {
      return device->convert(image) == 0 && device->encode_frame(frame_index, force_idr, collector.sink());
    }

    // Declared first so it outlives the device, whose teardown waits for callbacks still in flight.
    frame_collector_t collector;  ///< Frames delivered by the device.
    std::unique_ptr<platf::vt_encode_device_t> device;  ///< Device under test.
  };

  using frame_tracker_t = platf::vt::frame_tracker_t;

  /**
   * @brief Drives a frame tracker the way a compression session does, with simulated callbacks.
   */
  class VTFrameTrackerTest: public BaseTest {
  protected:
    /**
     * @brief Add a frame whose sink records into delivered.
     *
     * @param frame_index Frame index to add.
     * @param force_idr Whether to request an IDR frame.
     * @param timeout Longest wait for room.
     * @return The pending frame, or null when refused.
     */
    const frame_tracker_t::pending_frame_t *add(uint64_t frame_index, bool force_idr = false, std::chrono::milliseconds timeout = std::chrono::milliseconds(0)) {
      return tracker.add({frame_index, force_idr, collector.sink(), nullptr}, timeout);
    }

    /**
     * @brief Simulate a callback that returns encoded output.
     *
     * @param frame Frame the callback is for.
     * @param idr Whether the output is an IDR frame.
     * @param request_idr Whether the output asks for an IDR on the next submission.
     */
    void encoded(const frame_tracker_t::pending_frame_t *frame, bool idr = false, bool request_idr = false) {
      tracker.complete(frame, [idr, request_idr] {
        return std::optional<frame_tracker_t::output_t> {{{0, 0, 0, 1}, idr, request_idr}};
      });
    }

    /**
     * @brief Simulate a callback for a frame the encoder failed or dropped.
     *
     * @param frame Frame the callback is for.
     */
    void dropped(const frame_tracker_t::pending_frame_t *frame) {
      tracker.complete(frame, [] {
        return std::optional<frame_tracker_t::output_t> {};
      });
    }

    /**
     * @brief Submit and encode the session's first frame.
     */
    void start() {
      const auto *first = add(1, true);
      ASSERT_NE(first, nullptr);
      encoded(first, true);
      ASSERT_TRUE(tracker.submitted(first, true, std::chrono::milliseconds(0)));
    }

    frame_collector_t collector;  ///< Frames delivered by the tracker.
    frame_tracker_t tracker {2};  ///< Tracker under test, with two frames in flight.
  };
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

TEST(VTEncoder, TriesLowLatencyFirstOnlyForH264OnIntel) {
  EXPECT_FALSE(platf::vt::try_low_latency(kCMVideoCodecType_H264, true));
  EXPECT_FALSE(platf::vt::try_low_latency(kCMVideoCodecType_HEVC, true));
  EXPECT_TRUE(platf::vt::try_low_latency(kCMVideoCodecType_H264, false));
  EXPECT_FALSE(platf::vt::try_low_latency(kCMVideoCodecType_HEVC, false));
}

TEST(VTEncoder, AppleSiliconStandardSessionRunsAtTwiceTheStreamRate) {
  const auto rate = platf::vt::rate_control(kCMVideoCodecType_HEVC, true, false, 3840, 2160, 60, 80000);
  EXPECT_EQ(rate.timescale, 120);
  EXPECT_EQ(rate.expected_frame_rate, 120);
  // Twice the bits per session second, so the same bits per real second.
  EXPECT_EQ(rate.average_bit_rate, 160'000'000);
  // 1.5 times the session average, in bytes.
  EXPECT_EQ(rate.data_rate_limit, 30'000'000);
  EXPECT_EQ(rate.max_frames_in_flight, 2);
}

TEST(VTEncoder, AppleSiliconStandardSessionScalesWithStreamRate) {
  const auto rate = platf::vt::rate_control(kCMVideoCodecType_HEVC, true, false, 2560, 1440, 120, 150000);
  EXPECT_EQ(rate.timescale, 240);
  EXPECT_EQ(rate.expected_frame_rate, 240);
  EXPECT_EQ(rate.average_bit_rate, 300'000'000);
  EXPECT_EQ(rate.data_rate_limit, 56'250'000);
}

TEST(VTEncoder, AppleSiliconH264SessionKeepsTheLevel52Cap) {
  // The doubled 4K rate exceeds level 5.2, so the declared rate is capped while the timeline still doubles.
  const auto rate = platf::vt::rate_control(kCMVideoCodecType_H264, true, false, 3840, 2160, 60, 80000);
  EXPECT_EQ(rate.timescale, 120);
  EXPECT_EQ(rate.expected_frame_rate, 64);

  // 1440p at 120 doubled to 240 is capped at 144.
  EXPECT_EQ(platf::vt::rate_control(kCMVideoCodecType_H264, true, false, 2560, 1440, 120, 80000).expected_frame_rate, 144);
}

TEST(VTEncoder, IntelStandardSessionKeepsTheStreamRate) {
  const auto rate = platf::vt::rate_control(kCMVideoCodecType_HEVC, false, false, 3840, 2160, 60, 80000);
  EXPECT_EQ(rate.timescale, 60);
  EXPECT_EQ(rate.expected_frame_rate, 60);
  EXPECT_EQ(rate.average_bit_rate, 80'000'000);
  // Each second bounded to the bitrate.
  EXPECT_EQ(rate.data_rate_limit, 10'000'000);
  EXPECT_EQ(rate.max_frames_in_flight, 2);
}

TEST(VTEncoder, LowLatencySessionKeepsTheStreamRateOneFrameAtATime) {
  for (const bool arm64 : {true, false}) {
    const auto rate = platf::vt::rate_control(kCMVideoCodecType_H264, arm64, true, 3840, 2160, 120, 80000);
    EXPECT_EQ(rate.timescale, 120);
    EXPECT_EQ(rate.expected_frame_rate, 64);
    EXPECT_EQ(rate.average_bit_rate, 80'000'000);
    EXPECT_EQ(rate.data_rate_limit, 0);
    EXPECT_EQ(rate.max_frames_in_flight, 1);
  }
}

TEST(VTEncoder, RateControlHandlesBitratesAboveTheIntRange) {
  // 2,000,000 kbps doubled is 4e9 bits per second, beyond a 32-bit int.
  const auto rate = platf::vt::rate_control(kCMVideoCodecType_HEVC, true, false, 3840, 2160, 60, 2'000'000);
  EXPECT_EQ(rate.average_bit_rate, 4'000'000'000LL);
  EXPECT_EQ(rate.data_rate_limit, 750'000'000LL);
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

TEST_P(VTEncodeDeviceTest, FirstSubmissionReturnsAfterItsIdrFrameIsDelivered) {
  auto image = make_nv12_image(width, height, 64);
  ASSERT_TRUE(submit(*image, 1, true));

  // A new session's first frame is encoded before encode_frame() returns, so encoder probing sees the packet.
  ASSERT_EQ(collector.count(), 1u);
  EXPECT_EQ(collector.frames[0].frame_index, 1u);
  EXPECT_TRUE(collector.frames[0].idr);
  EXPECT_FALSE(collector.frames[0].data.empty());
}

TEST_P(VTEncodeDeviceTest, DeliversEveryFrameOnceInSubmissionOrder) {
  auto dark = make_nv12_image(width, height, 32);
  auto light = make_nv12_image(width, height, 200);
  constexpr uint64_t frame_count = 30;
  for (uint64_t frame_index = 1; frame_index <= frame_count; ++frame_index) {
    ASSERT_TRUE(submit(frame_index % 2 ? *dark : *light, frame_index));
    // At most two frames are held by the encoder at once.
    EXPECT_GE(collector.count() + 2, frame_index);
  }
  ASSERT_TRUE(collector.wait_for(frame_count));

  std::lock_guard lg {collector.mutex};
  ASSERT_EQ(collector.frames.size(), frame_count);
  for (uint64_t i = 0; i < frame_count; ++i) {
    EXPECT_EQ(collector.frames[i].frame_index, i + 1);
    EXPECT_FALSE(collector.frames[i].data.empty());
    EXPECT_EQ(collector.frames[i].idr, i == 0) << "frame " << i + 1;
  }
}

TEST_P(VTEncodeDeviceTest, IdrRequestAppliesToTheNextSubmittedFrame) {
  auto image = make_nv12_image(width, height, 96);
  for (uint64_t frame_index = 1; frame_index <= 6; ++frame_index) {
    // Frames 4 and 5 are submitted while earlier frames may still be in flight.
    ASSERT_TRUE(submit(*image, frame_index, frame_index == 4));
  }
  ASSERT_TRUE(collector.wait_for(6));

  std::lock_guard lg {collector.mutex};
  EXPECT_TRUE(collector.frames[3].idr);
  EXPECT_FALSE(collector.frames[2].idr);
  EXPECT_FALSE(collector.frames[4].idr);
}

TEST_P(VTEncodeDeviceTest, NoFramesReachASinkAfterTeardown) {
  auto image = make_nv12_image(width, height, 160);
  for (uint64_t frame_index = 1; frame_index <= 3; ++frame_index) {
    ASSERT_TRUE(submit(*image, frame_index));
  }
  device.reset();

  // Frames still in flight are dropped, never delivered late.
  const auto delivered = collector.count();
  EXPECT_GE(delivered, 1u);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(collector.count(), delivered);

  std::lock_guard lg {collector.mutex};
  for (size_t i = 0; i < collector.frames.size(); ++i) {
    EXPECT_EQ(collector.frames[i].frame_index, i + 1);
  }
}

TEST_P(VTEncodeDeviceTest, RejectsFramesOfTheWrongSize) {
  auto image = make_nv12_image(width * 2, height, 64);
  EXPECT_FALSE(submit(*image, 1, true));
  EXPECT_EQ(collector.count(), 0u);
}

TEST_P(VTEncodeDeviceTest, RefusesToSubmitWithoutAnImage) {
  EXPECT_FALSE(device->encode_frame(1, true, collector.sink()));
}

INSTANTIATE_TEST_SUITE_P(Codecs, VTEncodeDeviceTest, ::testing::Values(0, 1), [](const auto &info) {
  return info.param ? "HEVC" : "H264";
});

TEST_F(VTFrameTrackerTest, DeliversOverlappingFramesInSubmissionOrder) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  const auto *third = add(3);
  ASSERT_TRUE(tracker.submitted(third, true, std::chrono::milliseconds(0)));
  encoded(second);
  encoded(third);

  ASSERT_EQ(collector.count(), 3u);
  for (uint64_t i = 0; i < 3; ++i) {
    EXPECT_EQ(collector.frames[i].frame_index, i + 1);
    EXPECT_EQ(collector.frames[i].idr, i == 0);
  }
}

TEST_F(VTFrameTrackerTest, FirstSubmissionWaitsForItsOutput) {
  const auto *first = add(1, true);
  ASSERT_NE(first, nullptr);
  std::thread callback([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    encoded(first, true);
  });

  EXPECT_TRUE(tracker.submitted(first, true, std::chrono::seconds(1)));
  EXPECT_EQ(collector.count(), 1u);
  callback.join();
}

TEST_F(VTFrameTrackerTest, FirstSubmissionFailsWhenItsOutputNeverArrives) {
  const auto *first = add(1, true);
  ASSERT_NE(first, nullptr);

  EXPECT_FALSE(tracker.submitted(first, true, std::chrono::milliseconds(10)));
  EXPECT_EQ(add(2), nullptr);
}

TEST_F(VTFrameTrackerTest, DropDuringSubmissionStopsLaterFrames) {
  start();
  const auto *second = add(2);
  ASSERT_NE(second, nullptr);

  // VideoToolbox reported the drop through the submission's info flags.
  EXPECT_FALSE(tracker.submitted(second, false, std::chrono::milliseconds(0)));
  EXPECT_EQ(add(3), nullptr);
  // A late callback for the dropped frame is ignored.
  encoded(second);
  EXPECT_EQ(collector.count(), 1u);
}

TEST_F(VTFrameTrackerTest, FrameReturnedAheadOfAnEarlierOneIsNotSent) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  const auto *third = add(3);
  ASSERT_TRUE(tracker.submitted(third, true, std::chrono::milliseconds(0)));

  // Frame 3 overtakes frame 2, which then fails: frame 3 must not reach the client across the gap.
  encoded(third);
  dropped(second);

  EXPECT_EQ(collector.count(), 1u);
  EXPECT_EQ(add(4), nullptr);
}

TEST_F(VTFrameTrackerTest, FailedOutputStopsLaterFrames) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  const auto *third = add(3);
  ASSERT_TRUE(tracker.submitted(third, true, std::chrono::milliseconds(0)));

  dropped(second);
  encoded(third);

  EXPECT_EQ(collector.count(), 1u);
  const auto *fourth = add(4);
  EXPECT_EQ(fourth, nullptr);
}

TEST_F(VTFrameTrackerTest, SubmissionWaitsForRoomInFlight) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  const auto *third = add(3);
  ASSERT_TRUE(tracker.submitted(third, true, std::chrono::milliseconds(0)));

  std::thread callback([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    encoded(second);
  });
  const auto *fourth = add(4, false, std::chrono::seconds(1));
  callback.join();

  EXPECT_NE(fourth, nullptr);
  EXPECT_EQ(collector.count(), 2u);
}

TEST_F(VTFrameTrackerTest, SubmissionFailsWhenNoRoomFreesUp) {
  start();
  ASSERT_TRUE(tracker.submitted(add(2), true, std::chrono::milliseconds(0)));
  ASSERT_TRUE(tracker.submitted(add(3), true, std::chrono::milliseconds(0)));

  EXPECT_EQ(add(4, false, std::chrono::milliseconds(10)), nullptr);
  EXPECT_EQ(add(5, false, std::chrono::seconds(1)), nullptr);
}

TEST_F(VTFrameTrackerTest, OutputAfterDiscardIsDropped) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));

  tracker.discard();
  encoded(second);

  EXPECT_EQ(collector.count(), 1u);
}

TEST_F(VTFrameTrackerTest, IdrRequestedByAnOutputAppliesToTheNextSubmission) {
  start();
  const auto *second = add(2);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  // Parameter sets changed without a keyframe.
  encoded(second, false, true);

  const auto *third = add(3);
  ASSERT_NE(third, nullptr);
  EXPECT_TRUE(third->force_idr);
  ASSERT_TRUE(tracker.submitted(third, true, std::chrono::milliseconds(0)));
  encoded(third, true);

  const auto *fourth = add(4);
  ASSERT_NE(fourth, nullptr);
  EXPECT_FALSE(fourth->force_idr);
}

TEST_F(VTFrameTrackerTest, FrameThatIgnoresAnIdrRequestIsStillSent) {
  start();
  const auto *second = add(2, true);
  ASSERT_TRUE(tracker.submitted(second, true, std::chrono::milliseconds(0)));
  // The encoder ignored the request; the frame is still sent, since it doesn't leave a gap.
  encoded(second, false);
  EXPECT_EQ(collector.count(), 2u);
  EXPECT_FALSE(collector.frames[1].idr);
}

TEST_F(VTFrameTrackerTest, IgnoresCallbacksForUnknownFrames) {
  start();
  int unknown = 0;
  encoded(reinterpret_cast<const frame_tracker_t::pending_frame_t *>(&unknown));

  EXPECT_EQ(collector.count(), 1u);
  EXPECT_NE(add(2), nullptr);
}

TEST(VTFrameTracker, TreatsAZeroLimitAsOneFrameInFlight) {
  frame_tracker_t tracker {0};
  EXPECT_NE(tracker.add({1, true, [](platf::vt_encoded_frame &&) {
                         },
                         nullptr},
                        std::chrono::milliseconds(0)),
            nullptr);
  EXPECT_EQ(tracker.add({2, false, [](platf::vt_encoded_frame &&) {
                         },
                         nullptr},
                        std::chrono::milliseconds(0)),
            nullptr);
}
#endif
