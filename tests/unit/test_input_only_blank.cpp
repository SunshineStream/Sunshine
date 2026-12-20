/**
 * @file tests/unit/test_input_only_blank.cpp
 * @brief Verify input-only seed frames are synthesized as opaque black without touching real capture.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// local includes
#include <src/utility.h>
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
   * @brief CPU display that refuses real capture and synthesizes blank frames on demand.
   *
   * Models a backend whose capture path is unavailable (for example macOS AVFoundation without
   * Screen Recording permission): `capture()` errors out and `dummy_img()` refuses to produce a
   * frame, so only an overriding `blank_img()` can seed an input-only session.
   */
  class failing_capture_display_t: public platf::display_t {
  public:
    /**
     * @brief Size a small BGRA frame accepted by the software encoder.
     */
    failing_capture_display_t() {
      width = 176;
      height = 144;
      env_width = width;
      env_height = height;
      buffer.assign(static_cast<std::size_t>(width) * height * 4, 0xA5);
    }

    /**
     * @brief Fail capture and record the call so tests can prove it never ran.
     * @param push Unused capture callback.
     * @param pull Unused image allocation callback.
     * @param cursor Unused cursor state.
     * @return Capture error, as a refused capture source would report.
     */
    platf::capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, const std::atomic<bool> *cursor) override {
      ++capture_calls;
      return platf::capture_e::capture_error;
    }

    /**
     * @brief Allocate an image over the display-owned BGRA buffer.
     * @return Image describing the owned buffer, or empty on allocation failure.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      auto img = std::make_shared<platf::img_t>();
      img->data = buffer.data();
      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = width * 4;
      return img;
    }

    /**
     * @brief Refuse to produce a dummy frame and record the call.
     * @param image Unused image.
     * @return Nonzero, simulating a backend that cannot dummy-capture.
     */
    int dummy_img(platf::img_t *image) override {
      ++dummy_img_calls;
      return 1;
    }

    /**
     * @brief Fill the owned buffer with opaque black without any capture source.
     * @param image Image to fill in place.
     * @return Zero on success, nonzero for a malformed image descriptor.
     */
    int blank_img(platf::img_t *image) override {
      ++blank_img_calls;
      if (image == nullptr || image->data == nullptr || image->width <= 0 || image->height <= 0 || image->row_pitch <= 0) {
        return 1;
      }
      for (auto y = 0; y < image->height; ++y) {
        auto row = image->data + static_cast<std::size_t>(y) * image->row_pitch;
        std::fill_n(row, static_cast<std::size_t>(image->width) * 4, (std::uint8_t) 0x00);
        for (auto x = 0; x < image->width; ++x) {
          row[x * 4 + 3] = 0xFF;
        }
      }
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

    int capture_calls {};  ///< Number of refused capture() calls.
    int dummy_img_calls {};  ///< Number of refused dummy_img() calls.
    int blank_img_calls {};  ///< Number of blank_img() calls.

  private:
    std::vector<std::uint8_t> buffer;  ///< Owned BGRA pixel buffer shared with allocated images.
  };
}  // namespace

/**
 * @brief The input-only seed is opaque black and is built without capture() or dummy_img().
 */
TEST(InputOnlySeedTest, BlankSeedIsOpaqueBlackWithoutCapture) {
  failing_capture_display_t display;

  auto seed = video::make_input_only_seed(display);
  ASSERT_TRUE(seed) << "no seed: blank_img path refused the frame";
  ASSERT_NE(seed->data, nullptr);
  ASSERT_EQ(seed->pixel_pitch, 4);
  ASSERT_EQ(seed->row_pitch, seed->width * 4);

  for (auto y = 0; y < seed->height; ++y) {
    const auto row = seed->data + static_cast<std::size_t>(y) * seed->row_pitch;
    for (auto x = 0; x < seed->width; ++x) {
      ASSERT_EQ(row[x * 4 + 0], 0x00) << "pixel " << x << "," << y << " blue";
      ASSERT_EQ(row[x * 4 + 1], 0x00) << "pixel " << x << "," << y << " green";
      ASSERT_EQ(row[x * 4 + 2], 0x00) << "pixel " << x << "," << y << " red";
      ASSERT_EQ(row[x * 4 + 3], 0xFF) << "pixel " << x << "," << y << " alpha";
    }
  }

  EXPECT_EQ(display.capture_calls, 0);
  EXPECT_EQ(display.dummy_img_calls, 0);
}

/**
 * @brief Converting the synthesized seed and requesting an IDR yields an IDR as the first packet.
 */
TEST(InputOnlySeedTest, SeedEncodesIdrFirstPacketWithSoftwareEncoder) {
  auto &codec = video::software.h264;
  const auto saved_capabilities = codec.capabilities;
  auto restore = util::fail_guard([&codec, &saved_capabilities] {
    codec.capabilities = saved_capabilities;
  });
  codec[video::encoder_t::PASSED] = true;

  video::config_t config {};
  config.videoFormat = video::format_h264;
  config.width = 176;
  config.height = 144;
  config.framerate = 30;
  config.framerateX100 = 3000;
  config.bitrate = 1000;
  config.slicesPerFrame = 1;
  config.numRefFrames = 1;
  config.encoderCscMode = 1;
  config.input_only = true;

  failing_capture_display_t display;
  auto seed = video::make_input_only_seed(display);
  ASSERT_TRUE(seed);

  auto device = video::make_encode_device(display, video::software, config);
  ASSERT_TRUE(device);
  auto session = video::make_encode_session(&display, video::software, config, display.width, display.height, std::move(device));
  ASSERT_TRUE(session);

  ASSERT_EQ(session->convert(*seed), 0);
  session->request_idr_frame();

  auto mailbox = std::make_shared<safe::mail_raw_t>();
  auto packets = mailbox->queue<video::packet_t>("video");
  ASSERT_EQ(video::encode(1, *session, packets, nullptr, std::nullopt), 0);
  ASSERT_TRUE(packets->peek());
  auto packet = packets->pop();
  ASSERT_TRUE(packet);
  EXPECT_TRUE(packet->is_idr());
  EXPECT_GT(packet->data_size(), 0);
  EXPECT_EQ(display.capture_calls, 0);
  EXPECT_EQ(display.dummy_img_calls, 0);
}

/**
 * @brief The default `display_t::blank_img` forwards to `dummy_img`, keeping backends unchanged.
 */
TEST(DefaultBlankImgTest, ForwardsToDummyImg) {
  class forwarding_display_t: public platf::display_t {
  public:
    /**
     * @brief Never capture in this contract test.
     * @param push Unused capture callback.
     * @param pull Unused image allocation callback.
     * @param cursor Unused cursor state.
     * @return Successful capture shutdown.
     */
    platf::capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, const std::atomic<bool> *cursor) override {
      return platf::capture_e::ok;
    }

    /**
     * @brief Allocation is irrelevant to the forwarding contract.
     * @return Empty image handle.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      return {};
    }

    /**
     * @brief Report a distinguishable result so the forwarding is observable.
     * @param image Unused image.
     * @return A fixed nonzero code.
     */
    int dummy_img(platf::img_t *image) override {
      ++dummy_img_calls;
      return 7;
    }

    int dummy_img_calls {};  ///< Number of dummy_img() calls made through blank_img().
  };

  forwarding_display_t display;
  platf::img_t image;
  EXPECT_EQ(display.blank_img(&image), 7);
  EXPECT_EQ(display.dummy_img_calls, 1);
}

/**
 * @brief Encoder probing keeps dummy_img() for normal streaming and blank_img() for Input Only.
 */
TEST(ProbeImageTest, SelectsFrameSourceByInputOnlyFlag) {
  failing_capture_display_t display;
  auto image = display.alloc_img();
  ASSERT_TRUE(image);

  EXPECT_EQ(video::fill_probe_image(display, image.get(), false), 1);
  EXPECT_EQ(display.dummy_img_calls, 1);
  EXPECT_EQ(display.blank_img_calls, 0);

  EXPECT_EQ(video::fill_probe_image(display, image.get(), true), 0);
  EXPECT_EQ(display.dummy_img_calls, 1);
  EXPECT_EQ(display.blank_img_calls, 1);
}
