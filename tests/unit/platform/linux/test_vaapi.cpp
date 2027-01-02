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
   * @brief Check H.264 options in a fresh context at 30,988,000 bits per second and 60 fps.
   * @param video Encoder settings for this case.
   * @param vendor Simulated driver name.
   * @param supported_modes Rate control capabilities of the simulated driver.
   * @param expected_mode Expected FFmpeg rate control name.
   * @param expected_size Expected buffer size in bits, or zero for the FFmpeg default.
   */
  void check_h264_options(const config::video_t &video, const char *vendor, unsigned int supported_modes, const char *expected_mode, int expected_size) {
    AVCodecContext codec {};
    codec.codec_id = AV_CODEC_ID_H264;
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
 * @brief Disabling the one-frame buffer on Intel must keep automatic H.264 rate control in VBR.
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
    check_h264_options(video, "Intel Arc", VA_RC_VBR | VA_RC_CBR, "VBR", expected_size);
  }
}

/**
 * @brief Only an explicit, supported mode overrides the Intel one-frame default.
 */
TEST(VaapiRateControlTest, RespectsDriverCapabilities) {
  config::video_t video {};
  video.vaapi.vaapi_rc = VA_RC_CBR;
  video.vaapi.vaapi_rc_str = "cbr";
  check_h264_options(video, "Intel Arc", VA_RC_VBR | VA_RC_CBR, "CBR", 0);
  check_h264_options(video, "Intel Arc", VA_RC_VBR, "VBR", 516466);

  video.vaapi = {};
  check_h264_options(video, nullptr, VA_RC_VBR | VA_RC_CBR, "CBR", 0);
  check_h264_options(video, nullptr, VA_RC_CQP, "CQP", 0);
}
#endif
