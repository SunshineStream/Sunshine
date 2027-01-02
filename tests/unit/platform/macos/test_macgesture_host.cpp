/**
 * @file tests/unit/platform/macos/test_macgesture_host.cpp
 * @brief Tests for configuring, advertising, dispatching, and cleaning up native macOS gestures.
 */

#ifdef __APPLE__
  // local includes
  // Include before test helpers so transitive atomic includes cannot hide C++ templates inside C linkage.
  #include <src/compat/moonlight.h>

  // test includes
  #include "../../../tests_common.h"
  #include "test_macgesture_utils.h"

  // standard includes
  #include <cstdlib>
  #include <cstring>
  #include <filesystem>
  #include <memory>
  #include <string>
  #include <utility>

  // lib includes
  #include <boost/asio.hpp>
extern "C" {
  #include <moonlight-common-c/src/Input.h>
  #include <moonlight-common-c/src/Rtsp.h>
}

  // local includes
  #include "src/config.h"
  #include "src/file_handler.h"
  #include "src/input.h"
  #include "src/platform/macos/macgesture_host.h"
  #include "src/platform/virtualhid_input.h"
  #include "src/rtsp.h"
  #include "src/utility.h"

using namespace mac_gesture_test;

namespace rtsp_stream {
  class rtsp_server_t;

  /**
   * @brief Release a parsed RTSP message and its allocation.
   * @param message Message to release.
   */
  void free_msg(PRTSP_MESSAGE message);

  /**
   * @brief Owning RTSP message type used by the dispatcher.
   */
  using msg_t = util::safe_ptr<RTSP_MESSAGE, &free_msg>;

  /**
   * @brief Respond to DESCRIBE through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_describe(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);
}  // namespace rtsp_stream

namespace {
  constexpr std::string_view attribute = "a=x-ss-general.macGestureEvents:1";  ///< Feature attribute read by Moonlight.

  mac_gesture::dock_hid::bridge fake_bridge;  ///< Private functions reported to the host policy.

  /**
   * @brief Answer one DESCRIBE request on a private loopback connection.
   *
   * @return Complete RTSP response.
   */
  std::string describe() {
    using boost::asio::ip::tcp;
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    rtsp_stream::launch_session_t session {};
    rtsp_stream::cmd_describe(nullptr, server_socket, session, rtsp_stream::msg_t {new RTSP_MESSAGE {}});
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    EXPECT_EQ(read_error, boost::asio::error::eof);
    return response;
  }

  /**
   * @brief Create a relative mouse packet.
   *
   * @return Complete input packet.
   */
  frame_t mouse_packet() {
    NV_REL_MOUSE_MOVE_PACKET packet {};
    packet.header.size = util::endian::big<std::uint32_t>(sizeof(packet) - sizeof(packet.header.size));
    packet.header.magic = util::endian::little<std::uint32_t>(MOUSE_MOVE_REL_MAGIC);
    frame_t bytes(sizeof(packet));
    std::memcpy(bytes.data(), &packet, sizeof(packet));
    return bytes;
  }
}  // namespace

/**
 * @brief Fixture with gestures available and every host facility replaced.
 */
class MacGestureHostTest: public BaseTest {
protected:
  /**
   * @brief Install fake input devices, permission, and event delivery.
   */
  void SetUp() override {
    BaseTest::SetUp();
    original_input_ = config::input;
    config::input.mouse = true;
    config::input.mac_gestures = true;
    config::input.gamepad_driver = config::GAMEPAD_DRIVER_NONE;

    events.clear();
    fake_bridge = mac_gesture::dock_hid::bridge {};
    fake_every_function();
    mac_gesture::testing::host.can_post = []() {
      return true;
    };
    mac_gesture::testing::host.hid = []() -> const mac_gesture::dock_hid::bridge & {
      return fake_bridge;
    };
    mac_gesture::testing::host.sink = record_event;

    auto platform_input = platf::input();
    platf::virtualhid::get_input_context(platform_input) = platf::virtualhid::input_context_t {lvh::BackendKind::fake};
    input::testing::set_platform_input(std::move(platform_input));
    input::testing::set_input_task_sink([](const std::shared_ptr<input::input_t> &) {
      // Tests process queued packets explicitly.
    });
  }

  /**
   * @brief Destroy the sessions and restore the configuration and the non-posting defaults.
   */
  void TearDown() override {
    input::testing::set_input_packet_hook({});
    input::testing::set_input_task_sink({});
    input::testing::set_platform_input({});
    mac_gesture::testing::host = {};
    config::input = std::move(original_input_);
    BaseTest::TearDown();
  }

  /**
   * @brief Queue a packet and process everything that is waiting.
   *
   * @param stream Stream receiving the packet.
   * @param packet Complete input packet.
   * @param source Transport sending the packet.
   */
  static void send(const std::shared_ptr<input::input_t> &stream, frame_t packet, const safe::mail_t &source = {}) {
    input::passthrough(stream, std::move(packet), source);
    input::testing::process_queued_messages(stream);
  }

  /**
   * @brief Check both halves of the contract: a host advertises gestures exactly when it accepts them.
   *
   * @param expected Whether gestures should be available.
   */
  static void expect_available(bool expected) {
    EXPECT_EQ(describe().contains(attribute), expected);
    for (const auto &frame : {gesture_frame(29, 8, 1, 0.5), cancel_frame()}) {
      EXPECT_EQ(input::testing::is_valid_input_packet(frame), expected);
    }

    const auto mail = std::make_shared<safe::mail_raw_t>();
    const auto stream = input::alloc(mail, "availability");
    events.clear();
    input::passthrough(stream, gesture_frame(29, 8, 1, 0.5), mail);
    EXPECT_EQ(input::testing::queued_input_packet_count(stream), expected ? 1 : 0);
    input::testing::process_queued_messages(stream);
    EXPECT_EQ(events.size(), expected ? 1 : 0);
    input::reset(stream, mail);
    EXPECT_EQ(events.size(), expected ? 2 : 0);
  }

private:
  /**
   * @brief Fill the function table so availability does not depend on the macOS version running the tests.
   */
  static void fake_every_function() {
    const auto present = [](auto &function) {
      if (!function) {
        function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(&std::abort);
      }
    };
    present(fake_bridge.create);
    present(fake_bridge.integer);
    present(fake_bridge.real);
    present(fake_bridge.append);
    present(fake_bridge.attach);
    present(fake_bridge.copy);
    present(fake_bridge.kind);
    present(fake_bridge.get_phase);
  }

  config::input_t original_input_;  ///< Input configuration restored after each test.
};

/**
 * @brief Gestures are off unless the user enables them in the configuration file.
 */
TEST(MacGestureConfigTest, StaysDisabledUntilConfigured) {
  const auto original_sunshine = config::sunshine;
  const auto original_input = config::input;
  const auto original_apps = config::stream.file_apps;
  const auto apps_file = std::filesystem::temp_directory_path() / "sunshine_test_macgesture_apps.json";  // NOSONAR(cpp:S5443): safe for tests
  const auto restore = util::fail_guard([&]() {
    config::sunshine = original_sunshine;
    config::input = original_input;
    config::stream.file_apps = original_apps;
    std::filesystem::remove(apps_file);
  });
  ASSERT_EQ(file_handler::write_file(apps_file.string().c_str(), "{}"), 0);
  config::stream.file_apps = apps_file.string();

  EXPECT_FALSE(config::input.mac_gestures);
  config::apply_config_for_test("mouse = enabled\n");
  EXPECT_FALSE(config::input.mac_gestures);
  config::apply_config_for_test("mac_gestures = enabled\n");
  EXPECT_TRUE(config::input.mac_gestures);
  config::apply_config_for_test("mac_gestures = disabled\n");
  EXPECT_FALSE(config::input.mac_gestures);
}

/**
 * @brief Test builds must not query the privacy database or post events unless a test asks for it.
 */
TEST(MacGestureHostDefaultsTest, DenyPostingAndDiscardEvents) {
  const auto original = config::input;
  const auto restore = util::fail_guard([&original]() {
    config::input = original;
  });
  config::input.mouse = true;
  config::input.mac_gestures = true;
  EXPECT_FALSE(mac_gesture::accepting());
  mac_gesture::deliver(nullptr);
}

/**
 * @brief An enabled, permitted, and supported host advertises and accepts gestures.
 */
TEST_F(MacGestureHostTest, AdvertisesAndAcceptsWhenEverythingIsAvailable) {
  expect_available(true);
}

/**
 * @brief The setting alone keeps gestures off, even when the development variable is present.
 */
TEST_F(MacGestureHostTest, StaysOffWhenDisabled) {
  config::input.mac_gestures = false;
  ASSERT_EQ(setenv("SUNSHINE_MAC_GESTURE_LAB", "1", 1), 0);
  expect_available(false);
  ASSERT_EQ(unsetenv("SUNSHINE_MAC_GESTURE_LAB"), 0);
}

/**
 * @brief Gestures are pointer input, so disabling the mouse disables them too.
 */
TEST_F(MacGestureHostTest, StaysOffWithoutMouseInput) {
  config::input.mouse = false;
  expect_available(false);
}

/**
 * @brief Without permission to post events, clients must keep their gestures local.
 */
TEST_F(MacGestureHostTest, StaysOffWithoutPermission) {
  mac_gesture::testing::host.can_post = []() {
    return false;
  };
  expect_available(false);
}

/**
 * @brief A macOS version without a required private function must not be advertised.
 */
TEST_F(MacGestureHostTest, StaysOffWithoutPrivateFunctions) {
  fake_bridge.attach = nullptr;
  expect_available(false);
}

/**
 * @brief Malformed gestures are dropped before they reach the queue.
 */
TEST_F(MacGestureHostTest, DropsMalformedFramesBeforeQueueing) {
  const auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "malformed");
  auto frame = gesture_frame(29, 8, 1);
  frame.pop_back();
  input::passthrough(stream, std::move(frame));
  frame = gesture_frame(29, 8, 1);
  frame.push_back(0);
  input::passthrough(stream, std::move(frame));
  EXPECT_EQ(input::testing::queued_input_packet_count(stream), 0);
}

/**
 * @brief Gestures are neither merged with each other nor moved across pointer packets.
 */
TEST_F(MacGestureHostTest, KeepsPacketOrderWithoutBatching) {
  const auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "order");
  std::vector<std::uint32_t> magics;
  input::testing::set_input_packet_hook([&magics](std::uint32_t magic) {
    magics.push_back(magic);
  });
  for (const auto &packet : {mouse_packet(), gesture_frame(29, 8, 1), gesture_frame(29, 8, 2, 0.25), mouse_packet(), gesture_frame(29, 8, 4, 0.125)}) {
    input::passthrough(stream, frame_t {packet});
  }
  input::testing::process_queued_messages(stream);

  const std::uint32_t mouse = MOUSE_MOVE_REL_MAGIC;
  EXPECT_EQ(magics, (std::vector {mouse, mac_gesture::magic, mac_gesture::magic, mouse, mac_gesture::magic}));
  ASSERT_EQ(events.size(), 3);
  EXPECT_EQ(events[0].phase, 1);
  EXPECT_NEAR(events[1].amount, 0.25, 0.0001);
  EXPECT_EQ(events[2].phase, 4);
  EXPECT_NEAR(events[2].amount, 0.125, 0.0001);
}

/**
 * @brief Availability is checked again at dispatch because permission can be revoked while packets wait.
 */
TEST_F(MacGestureHostTest, DropsQueuedGesturesAfterPermissionIsRevoked) {
  const auto stream = input::alloc(std::make_shared<safe::mail_raw_t>(), "revoked");
  input::passthrough(stream, gesture_frame(29, 8, 1));
  ASSERT_EQ(input::testing::queued_input_packet_count(stream), 1);
  mac_gesture::testing::host.can_post = []() {
    return false;
  };
  input::testing::process_queued_messages(stream);
  EXPECT_EQ(input::testing::queued_input_packet_count(stream), 0);
  EXPECT_TRUE(events.empty());
}

/**
 * @brief A disconnect retires the gesture in progress once, even if its real end was still queued.
 */
TEST_F(MacGestureHostTest, DisconnectCancelsTheGestureInProgress) {
  const auto mail = std::make_shared<safe::mail_raw_t>();
  const auto stream = input::alloc(mail, "disconnect");
  send(stream, gesture_frame(29, 8, 1, 0.5), mail);
  input::passthrough(stream, gesture_frame(29, 8, 4, 0.5), mail);
  ASSERT_EQ(events.size(), 1);
  EXPECT_DOUBLE_EQ(events.front().amount, 0.5);
  events.clear();

  input::reset(stream, mail);
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events.front().phase, 8);
  EXPECT_DOUBLE_EQ(events.front().amount, 0.0);

  input::testing::process_queued_messages(stream);
  input::reset(stream, mail);
  EXPECT_EQ(events.size(), 1);
}

/**
 * @brief A gesture that ended or was cancelled by the client leaves nothing for the disconnect to do.
 */
TEST_F(MacGestureHostTest, DisconnectAddsNothingAfterTheGestureEnded) {
  for (const auto &last : {gesture_frame(29, 8, 4), cancel_frame()}) {
    const auto mail = std::make_shared<safe::mail_raw_t>();
    const auto stream = input::alloc(mail, "ended");
    send(stream, gesture_frame(29, 8, 1, 0.5), mail);
    send(stream, last, mail);
    ASSERT_EQ(events.size(), 2);
    input::reset(stream, mail);
    EXPECT_EQ(events.size(), 2);
    events.clear();
  }
}

/**
 * @brief Cleanup still empties the receiver after permission is revoked, so a later stream starts clean.
 */
TEST_F(MacGestureHostTest, RevokedPermissionLeavesNoGestureForTheNextStream) {
  auto mail = std::make_shared<safe::mail_raw_t>();
  auto stream = input::alloc(mail, "resume");
  send(stream, gesture_frame(29, 8, 1, 0.5), mail);
  const auto allowed = std::exchange(mac_gesture::testing::host.can_post, []() {
    return false;
  });
  input::reset(stream, mail);
  EXPECT_EQ(events.size(), 1) << "Disconnect must not post a cancellation after permission was revoked";
  mac_gesture::testing::host.can_post = allowed;
  events.clear();

  mail = std::make_shared<safe::mail_raw_t>();
  stream = input::alloc(mail, "resume");
  input::reset(stream, mail);
  EXPECT_TRUE(events.empty());
}

/**
 * @brief A reconnect cancels the old gesture first, and the old transport can no longer affect the new one.
 */
TEST_F(MacGestureHostTest, ReplacementConnectionStartsAfterTheOldGestureIsCancelled) {
  const auto old_mail = std::make_shared<safe::mail_raw_t>();
  const auto stream = input::alloc(old_mail, "replacement");
  send(stream, gesture_frame(29, 8, 1, 0.5), old_mail);
  events.clear();

  const auto new_mail = std::make_shared<safe::mail_raw_t>();
  ASSERT_EQ(input::alloc(new_mail, "replacement"), stream);
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events.front().phase, 8);

  send(stream, gesture_frame(29, 5, 1, 0.5), new_mail);
  send(stream, gesture_frame(29, 5, 2, 0.5), old_mail);
  input::reset(stream, old_mail);
  ASSERT_EQ(events.size(), 2);
  EXPECT_EQ(events.back().subtype, 5);
  EXPECT_EQ(events.back().phase, 1);

  input::reset(stream, new_mail);
  ASSERT_EQ(events.size(), 3);
  EXPECT_EQ(events.back().subtype, 5);
  EXPECT_EQ(events.back().phase, 8);
}

/**
 * @brief Each client owns its gestures, so one disconnect leaves the other client's gesture alone.
 */
TEST_F(MacGestureHostTest, DisconnectKeepsGesturesOfOtherClients) {
  const auto first_mail = std::make_shared<safe::mail_raw_t>();
  const auto second_mail = std::make_shared<safe::mail_raw_t>();
  const auto first = input::alloc(first_mail, "first");
  const auto second = input::alloc(second_mail, "second");
  send(first, gesture_frame(29, 5, 1, 0.5), first_mail);
  send(second, gesture_frame(29, 8, 1, 0.5), second_mail);
  events.clear();

  input::reset(first, first_mail);
  ASSERT_EQ(events.size(), 1);
  EXPECT_EQ(events.front().subtype, 5);
  input::reset(second, second_mail);
  ASSERT_EQ(events.size(), 2);
  EXPECT_EQ(events.back().subtype, 8);
}
#endif
