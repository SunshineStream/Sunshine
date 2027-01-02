/**
 * @file tests/unit/platform/linux/test_vaapi.cpp
 * @brief Tests for VA-API encoder options without a hardware device.
 */

#ifdef SUNSHINE_BUILD_VAAPI

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <optional>
  #include <utility>

// lib includes
extern "C" {
  #include <libavcodec/avcodec.h>
  #include <libavutil/dict.h>
  #include <va/va.h>
}

  // local includes
  #include "src/config.h"
  #include "src/platform/linux/vaapi.h"
  #include "src/utility.h"

namespace {
  /**
   * @brief Check encoder options in a fresh context at 30,988,000 bits per second and 60 fps.
   * @param video Encoder settings for this case.
   * @param vendor Simulated driver name.
   * @param supported_modes Rate control capabilities of the simulated driver.
   * @param expected_mode Expected FFmpeg rate control name.
   * @param expected_size Expected buffer size in bits, or zero for the FFmpeg default.
   * @param codec_id Codec to simulate, defaulting to H.264.
   */
  void check_codec_options(const config::video_t &video, const char *vendor, unsigned int supported_modes, const char *expected_mode, int expected_size, AVCodecID codec_id = AV_CODEC_ID_H264) {
    AVCodecContext codec {};
    codec.codec_id = codec_id;
    codec.bit_rate = 30988000;
    codec.framerate = {60, 1};
    AVDictionary *options = nullptr;
    const auto cleanup = util::fail_guard([&options]() {
      av_dict_free(&options);
    });

    va::apply_rate_control(codec, &options, vendor, supported_modes, video);

    const auto *mode = av_dict_get(options, "rc_mode", nullptr, 0);
    ASSERT_NE(mode, nullptr);
    EXPECT_STREQ(mode->value, expected_mode);
    EXPECT_EQ(codec.rc_buffer_size, expected_size);
  }
}  // namespace

/**
 * @brief Intel H.264 and non-Intel AV1 keep VBR regardless of the one-frame buffer setting.
 */
TEST(VaapiRateControlTest, HonorsBufferOverride) {
  constexpr std::array cases {
    std::pair {std::optional<bool> {false}, 0},
    std::pair {std::optional<bool> {}, 516466},
    std::pair {std::optional<bool> {true}, 516466},
  };

  for (const auto &[setting, expected_size] : cases) {
    SCOPED_TRACE(::testing::PrintToString(setting));
    config::video_t video {};
    video.vaapi.strict_rc_buffer = setting;
    check_codec_options(video, "Intel Arc", VA_RC_VBR | VA_RC_CBR, "VBR", expected_size);
    check_codec_options(video, "AMD", VA_RC_VBR | VA_RC_CBR, "VBR", expected_size, AV_CODEC_ID_AV1);
  }
}

/**
 * @brief Respect supported rate control modes and use the standard buffer for non-Intel H.264 by default.
 */
TEST(VaapiRateControlTest, RespectsDriverCapabilities) {
  config::video_t video {};
  video.vaapi.vaapi_rc = VA_RC_CBR;
  video.vaapi.vaapi_rc_str = "cbr";
  check_codec_options(video, "Intel Arc", VA_RC_VBR | VA_RC_CBR, "CBR", 0);
  check_codec_options(video, "Intel Arc", VA_RC_VBR, "VBR", 516466);

  video.vaapi = {};
  check_codec_options(video, "AMD", VA_RC_VBR | VA_RC_CBR, "CBR", 0);
  check_codec_options(video, nullptr, VA_RC_VBR | VA_RC_CBR, "CBR", 0);
  check_codec_options(video, nullptr, VA_RC_CQP, "CQP", 0);
}
#endif
