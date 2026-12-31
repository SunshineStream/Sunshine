/**
 * @file tests/integration/test_dual_capture.cpp
 * @brief Opt-in validation of simultaneous AMF capture on an extended Windows desktop.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <filesystem>
#include <thread>

// local includes
#include <src/config.h>
#include <src/display_device.h>
#include <src/globals.h>
#include <src/video.h>

#ifdef _WIN32
using namespace std::chrono_literals;

/**
 * @brief Exercise the real capture groups without starting a network listener or saving frame contents.
 * @details Run alone with --gtest_also_run_disabled_tests and an explicit test filter.
 */
static void verify_dual_capture(int format) {
  const auto original = config::video;
  auto restore = util::fail_guard([&] {
    config::video = original;
  });
  config::video.encoder = "amdvce";
  const auto state = std::filesystem::current_path() / "b1-dual-capture.state";
  ASSERT_FALSE(std::filesystem::exists(state));
  const auto manager = display_device::init(state, config::video);
  const auto catalog = display_device::output_catalog();
  ASSERT_GE(catalog.active.size(), 2U);
  ASSERT_EQ(video::probe_encoders(), 0);
  ASSERT_TRUE((format == video::format_hevc ? video::amdvce.hevc : video::amdvce.h264)[video::encoder_t::PASSED]);

  struct capture_t {
    safe::mail_t bus = std::make_shared<safe::mail_raw_t>();
    safe::mail_raw_t::queue_t<video::packet_t> packets = bus->queue<video::packet_t>(mail::video_packets);
    safe::mail_raw_t::event_t<input::touch_port_t> geometry = bus->event<input::touch_port_t>(mail::touch_port);
    safe::mail_raw_t::event_t<bool> stop = bus->event<bool>(mail::shutdown);
    std::thread worker;
    int frames {};
    int captured {};
    int idrs {};
    int64_t last {};
  };

  std::array<capture_t, 2> tracks;
  auto cleanup = util::fail_guard([&] {
    for (auto &track : tracks) {
      track.stop->raise(true);
    }
    for (auto &track : tracks) {
      if (track.worker.joinable()) {
        track.worker.join();
      }
    }
  });
  auto device = catalog.active.begin();
  for (auto &track : tracks) {
    video::config_t options {1280, 720, 60, 0, 6000, 1, 1, 0, format, 0, 0, 0, device->first};
    track.worker = std::thread(video::capture, track.bus, options, nullptr);
    ++device;
  }
  const auto first = tracks[0].geometry->pop(10s);
  const auto second = tracks[1].geometry->pop(10s);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  BOOST_LOG(tests) << "Capture origins: (" << first->offset_x << ", " << first->offset_y << ") and (" << second->offset_x << ", " << second->offset_y << ")";
  EXPECT_TRUE(first->offset_x != second->offset_x || first->offset_y != second->offset_y);
  const auto end = std::chrono::steady_clock::now() + 4s;
  while (std::chrono::steady_clock::now() < end) {
    for (auto &track : tracks) {
      if (auto packet = track.packets->pop(10ms)) {
        ASSERT_GT(packet->data_size(), 0U);
        EXPECT_GT(packet->frame_index(), track.last);
        track.last = packet->frame_index();
        track.idrs += packet->is_idr();
        track.captured += packet->frame_timestamp.has_value();
        if (++track.frames == 20) {
          track.bus->event<bool>(mail::idr)->raise(true);
        }
      }
    }
  }
  for (const auto &track : tracks) {
    BOOST_LOG(tests) << "AMF frames=" << track.frames << " captured=" << track.captured << " IDRs=" << track.idrs;
    EXPECT_FALSE(track.stop->peek());
    EXPECT_GT(track.captured, 0);
    EXPECT_GT(track.frames, 20);
    EXPECT_GE(track.idrs, 2);
  }
}

TEST_F(PlatformTestSuite, DISABLED_DualDisplayAmfCapture) {
  verify_dual_capture(video::format_h264);
}

TEST_F(PlatformTestSuite, DISABLED_DualDisplayHevcAmfCapture) {
  verify_dual_capture(video::format_hevc);
}
#endif
