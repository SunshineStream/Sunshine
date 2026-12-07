/**
 * @file tests/unit/test_legacy_codec_roundtrip.cpp
 * @brief Round-trip negotiated legacy codecs through production encoding and an external FFmpeg decoder.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

// lib includes
extern "C" {
#include <moonlight-common-c/src/VideoFormats.h>
}

#ifdef _WIN32
  // lib includes
  #include <boost/process/v1/windows.hpp>
#endif

// local includes
#include <src/compat/boost_process.h>
#include <src/rtsp.h>
#include <src/video.h>

namespace video {
  /**
   * @brief Create the production conversion device without starting desktop capture.
   * @param display Deterministic display supplying CPU frames.
   * @param encoder Backend under test.
   * @param config Negotiated client configuration.
   * @return Production encode device.
   */
  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &display, const encoder_t &encoder, const config_t &config);

  /**
   * @brief Create a production encoding session for deterministic test frames.
   * @param display Display geometry and codec support.
   * @param encoder Backend under test.
   * @param config Negotiated client configuration.
   * @param width Capture width.
   * @param height Capture height.
   * @param device Frame conversion device.
   * @return Production encode session.
   */
  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *display, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> device);

  /**
   * @brief Encode and queue a frame using the same path as a streaming session.
   * @param frame_nr Monotonic frame number.
   * @param session Production encode session.
   * @param packets Encoded packet queue.
   * @param channel_data Unused stream identity for this headless test.
   * @param frame_timestamp Optional capture timestamp.
   * @return Zero on successful encoding.
   */
  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, stream::session_t *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp);
}  // namespace video

namespace {
  /**
   * @brief CPU display exercising production color conversion without a desktop or GPU.
   */
  class test_display_t: public platf::display_t {
  public:
    /**
     * @brief Set a small frame size accepted by both legacy codecs.
     */
    test_display_t() {
      width = 176;
      height = 144;
      env_width = width;
      env_height = height;
    }

    /**
     * @brief Keep desktop capture disabled; frames are supplied directly by the test.
     * @param push Unused capture callback.
     * @param pull Unused image allocation callback.
     * @param cursor Unused cursor state.
     * @return Successful capture shutdown.
     */
    platf::capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *cursor) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Leave image allocation to the deterministic test buffer.
     * @return Empty image handle.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return {};
    }

    /**
     * @brief Accept the caller's initialized image.
     * @param image Unused image.
     * @return Zero on success.
     */
    int dummy_img(platf::img_t *image) override {
      return 0;
    }

    /**
     * @brief Request production software color conversion.
     * @param format Requested encoder pixel format.
     * @return CPU encode device wrapped by the production software converter.
     */
    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e format) override {
      return std::make_unique<platf::avcodec_encode_device_t>();
    }
  };

  /**
   * @brief Frames reported by the external FFmpeg decoder.
   */
  struct decoded_stream_t {
    int exit_code = -1;  ///< FFmpeg exit status.
    std::vector<std::string> frames;  ///< One `showinfo` line per decoded frame.
    std::string log;  ///< Complete FFmpeg log, for failure messages.
  };

  /**
   * @brief Decode a raw elementary stream in a separate FFmpeg process.
   *
   * The `showinfo` filter logs one line per decoded frame, including its size and pixel format,
   * before any output conversion.
   *
   * @param ffmpeg FFmpeg executable.
   * @param stream Raw elementary stream to decode.
   * @param demuxer FFmpeg demuxer for the stream.
   * @param log_path File that receives FFmpeg's log.
   * @return Exit status, per-frame lines, and the complete log.
   */
  decoded_stream_t decode_with_ffmpeg(const std::filesystem::path &ffmpeg, const std::filesystem::path &stream, const std::string &demuxer, const std::filesystem::path &log_path) {
    namespace bp = boost::process::v1;

    decoded_stream_t result;
    std::error_code ec;
    bp::child child(
      ffmpeg.string(),
      bp::args({"-hide_banner", "-nostdin", "-nostats", "-loglevel", "info", "-f", demuxer, "-i", stream.string(), "-vf", "showinfo", "-f", "null", "-"}),
      bp::std_out > bp::null,
      bp::std_err > log_path.string(),
#ifdef _WIN32
      bp::windows::create_no_window,
#endif
      ec
    );
    if (ec) {
      result.log = "Could not start FFmpeg: " + ec.message();
      return result;
    }
    child.wait(ec);
    result.exit_code = ec ? -1 : child.exit_code();

    std::ifstream log_file(log_path);
    std::stringstream log;
    log << log_file.rdbuf();
    result.log = log.str();

    const std::regex frame_line(R"(\] n: *[0-9]+ )");
    std::istringstream lines(result.log);
    for (std::string line; std::getline(lines, line);) {
      if (std::regex_search(line, frame_line)) {
        result.frames.push_back(line);
      }
    }
    return result;
  }

  /**
   * @brief Select the FFmpeg executable that decodes the round-trip streams.
   *
   * An installed test binary can outlive its build tree, so the `SUNSHINE_TEST_FFMPEG_EXECUTABLE`
   * environment variable replaces the path configured at build time when it is set and non-empty.
   *
   * @param override_path Value of the environment variable, or null when it is unset.
   * @param configured_path Executable configured at build time.
   * @return The override when it is non-empty, otherwise the configured executable.
   */
  std::filesystem::path select_ffmpeg_executable(const char *override_path, const std::filesystem::path &configured_path) {
    if (override_path != nullptr && *override_path != '\0') {
      return override_path;
    }
    return configured_path;
  }

  /**
   * @brief Run the same codec transport contract for MPEG-2 and H.263+.
   */
  class LegacyCodecRoundTripTest: public BaseTest, public testing::WithParamInterface<int> {};
}  // namespace

/**
 * @brief Negotiate a forced codec, encode BGRA frames, and decode the resulting key and inter frames.
 *
 * The stream is decoded by a separate FFmpeg process, so Sunshine's own FFmpeg libraries need only the encoders.
 */
TEST_P(LegacyCodecRoundTripTest, DecodesProductionPacketsForTheNegotiatedCodec) {
  const auto ffmpeg = select_ffmpeg_executable(std::getenv("SUNSHINE_TEST_FFMPEG_EXECUTABLE"), SUNSHINE_TEST_FFMPEG_EXECUTABLE);  // NOSONAR(cpp:S1874): `_dupenv_s` not available
  ASSERT_FALSE(ffmpeg.empty()) << "Set SUNSHINE_TEST_FFMPEG_EXECUTABLE to an FFmpeg executable with MPEG-2 and H.263+ decoders";
  ASSERT_TRUE(std::filesystem::is_regular_file(ffmpeg)) << "FFmpeg executable not found: " << ffmpeg.string();

  const auto format = GetParam();
  const auto mode = format == VIDEO_FORMAT_MPEG2 ? SCM_MPEG2 : SCM_H263P;
  const auto sdp = rtsp_stream::describe_video_codecs(mode);
  const auto negotiated = chooseVideoFormat(format, mode, sdp.c_str());
  ASSERT_EQ(negotiated, format);
  video::config_t config {};
  config.videoFormat = getVideoBitStreamFormat(negotiated);
  config.width = 176;
  config.height = 144;
  config.framerate = 30;
  config.framerateX100 = 3000;
  config.bitrate = 1000;
  config.slicesPerFrame = 1;
  config.numRefFrames = 1;
  config.encoderCscMode = 1;

  auto &codec = config.videoFormat == video::format_mpeg2 ? video::software.mpeg2 : video::software.h263p;
  const auto saved_capabilities = codec.capabilities;
  auto restore = util::fail_guard([&codec, &saved_capabilities] {
    codec.capabilities = saved_capabilities;
  });
  codec[video::encoder_t::PASSED] = true;

  test_display_t display;
  auto device = video::make_encode_device(display, video::software, config);
  ASSERT_TRUE(device);
  auto session = video::make_encode_session(&display, video::software, config, display.width, display.height, std::move(device));
  ASSERT_TRUE(session);

  const bool mpeg2 = config.videoFormat == video::format_mpeg2;
  const auto stream_path = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / (mpeg2 ? "legacy_roundtrip.m2v" : "legacy_roundtrip.h263");
  const auto log_path = std::filesystem::path {SUNSHINE_TEST_BIN_DIR} / (mpeg2 ? "legacy_roundtrip_mpeg2.log" : "legacy_roundtrip_h263p.log");
  std::ofstream stream_file(stream_path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(stream_file) << stream_path.string();

  auto mailbox = std::make_shared<safe::mail_raw_t>();
  auto packets = mailbox->queue<video::packet_t>("video");
  std::vector<uint8_t> pixels(static_cast<std::size_t>(config.width) * config.height * 4, 64);
  platf::img_t image;
  image.data = pixels.data();
  image.width = config.width;
  image.height = config.height;
  image.pixel_pitch = 4;
  image.row_pitch = config.width * image.pixel_pitch;
  int encoded_frames = 0;
  bool saw_inter_frame = false;
  for (int frame = 0; frame < 5; ++frame) {
    pixels[0] = static_cast<uint8_t>(frame * 20);
    ASSERT_EQ(session->convert(image), 0);
    if (frame == 0) {
      session->request_idr_frame();
    } else {
      session->request_normal_frame();
    }
    ASSERT_EQ(video::encode(frame, *session, packets, nullptr, std::nullopt), 0);
    while (packets->peek()) {
      auto packet = packets->pop();
      ASSERT_TRUE(packet);
      const auto &encoded = packet;
      ASSERT_GT(encoded->data_size(), 0);
      if (encoded_frames++ == 0) {
        EXPECT_TRUE(encoded->is_idr());
      } else {
        saw_inter_frame |= !encoded->is_idr();
      }
      stream_file.write(reinterpret_cast<const char *>(encoded->data()), static_cast<std::streamsize>(encoded->data_size()));
      ASSERT_TRUE(stream_file);
    }
  }
  stream_file.close();
  EXPECT_GE(encoded_frames, 2);
  EXPECT_TRUE(saw_inter_frame);

  const auto decoded = decode_with_ffmpeg(ffmpeg, stream_path, mpeg2 ? "mpegvideo" : "h263", log_path);
  ASSERT_EQ(decoded.exit_code, 0) << decoded.log;
  EXPECT_EQ(decoded.frames.size(), static_cast<std::size_t>(encoded_frames)) << decoded.log;
  const auto size = std::format(" s:{}x{} ", config.width, config.height);
  for (const auto &frame : decoded.frames) {
    EXPECT_NE(frame.find(" fmt:yuv420p "), std::string::npos) << frame;
    EXPECT_NE(frame.find(size), std::string::npos) << frame;
  }
}

INSTANTIATE_TEST_SUITE_P(LegacyFormats, LegacyCodecRoundTripTest, testing::Values(VIDEO_FORMAT_MPEG2, VIDEO_FORMAT_H263P));

/**
 * @brief The configured executable is used when no override is set.
 */
TEST(LegacyCodecFfmpegExecutableTest, UsesConfiguredPathWithoutOverride) {
  EXPECT_EQ(select_ffmpeg_executable(nullptr, "configured/ffmpeg"), std::filesystem::path {"configured/ffmpeg"});
}

/**
 * @brief An empty override counts as unset.
 */
TEST(LegacyCodecFfmpegExecutableTest, IgnoresEmptyOverride) {
  EXPECT_EQ(select_ffmpeg_executable("", "configured/ffmpeg"), std::filesystem::path {"configured/ffmpeg"});
}

/**
 * @brief A non-empty override replaces the configured executable.
 */
TEST(LegacyCodecFfmpegExecutableTest, PrefersNonEmptyOverride) {
  EXPECT_EQ(select_ffmpeg_executable("staged/ffmpeg", "configured/ffmpeg"), std::filesystem::path {"staged/ffmpeg"});
}
