/**
 * @file tests/unit/test_rtsp.cpp
 * @brief Verify pending RTSP launches and response handlers.
 */

// local includes
// Include before test helpers so transitive atomic includes cannot hide C++ templates inside C linkage.
#include <src/compat/moonlight.h>

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/rtsp.h>
#include <src/video.h>

/**
 * @brief A delayed control connection cannot consume a resume after the first handshake expires.
 */
TEST(RtspLaunchTest, ExpiredLaunchCannotClearResume) {
  using namespace std::chrono_literals;
  boost::asio::io_context io;
  rtsp_stream::pending_launch_t pending {io};
  auto first = std::make_shared<rtsp_stream::launch_session_t>();
  first->id = 1;
  auto resume = std::make_shared<rtsp_stream::launch_session_t>();
  resume->id = 2;

  pending.reserve()->raise(first, 0ms);
  const auto accepted = pending.current();
  ASSERT_EQ(accepted, first);
  ASSERT_EQ(io.run_one_for(1s), 1U);
  EXPECT_FALSE(pending.current());
  EXPECT_FALSE(pending.clear(accepted->id));

  io.restart();
  pending.reserve()->raise(resume, 0ms);
  EXPECT_FALSE(pending.clear(accepted->id));
  EXPECT_EQ(pending.current(), resume);
  ASSERT_EQ(io.run_one_for(1s), 1U);
  EXPECT_FALSE(pending.current());
}

/**
 * @brief A canceled wait cannot expire the next launch when its callback runs later.
 */
TEST(RtspLaunchTest, CanceledTimeoutLeavesResumePending) {
  using namespace std::chrono_literals;
  boost::asio::io_context io;
  rtsp_stream::pending_launch_t pending {io};
  auto first = std::make_shared<rtsp_stream::launch_session_t>();
  first->id = 1;
  auto resume = std::make_shared<rtsp_stream::launch_session_t>();
  resume->id = 2;

  pending.reserve()->raise(first, 1min);
  EXPECT_FALSE(pending.reserve());
  EXPECT_EQ(pending.current(), first);
  ASSERT_EQ(pending.clear(first->id), first);
  pending.reserve()->raise(resume, 1min);
  ASSERT_EQ(io.run_one_for(1s), 1U);
  EXPECT_EQ(pending.current(), resume);
  EXPECT_EQ(pending.clear(resume->id), resume);
  EXPECT_FALSE(pending.current());

  // The final wait must complete promptly even without another launch to reset the timer.
  EXPECT_EQ(io.run_one_for(1s), 1U);
}

/**
 * @brief A failed preparation frees its slot, and only its owner may publish a handshake.
 */
TEST(RtspLaunchTest, OnlyOneRequestCanPrepareTheDisplay) {
  using namespace std::chrono_literals;
  boost::asio::io_context io;
  rtsp_stream::pending_launch_t pending {io};
  {
    const auto first = pending.reserve();
    ASSERT_TRUE(first);
    EXPECT_FALSE(pending.current());
    std::jthread competitor {[&] {
      EXPECT_FALSE(pending.reserve());
    }};
  }
  const auto retry = pending.reserve();
  ASSERT_TRUE(retry);
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  launch->id = 7;
  retry->raise(launch, 1min);
  EXPECT_FALSE(pending.reserve());
  EXPECT_EQ(pending.clear(7), launch);
  auto next = pending.reserve();
  ASSERT_TRUE(next);
  retry->raise(launch, 0ms);
  EXPECT_FALSE(pending.current());
  EXPECT_FALSE(pending.reserve());
}

/**
 * @brief Neither queued cleanup nor a stale timeout may revert a newer display.
 */
TEST(RtspLaunchTest, CleanupOwnsTheSlotUntilUndoReturns) {
  using namespace std::chrono_literals;
  boost::asio::io_context io;
  rtsp_stream::pending_launch_t pending {io};
  auto first = std::make_shared<rtsp_stream::launch_session_t>();
  first->id = 12;
  int undos = 0;
  first->on_abandoned = [&pending, &undos] {
    ++undos;
    EXPECT_FALSE(pending.reserve());
  };
  pending.reserve()->raise(first, 1min);
  auto cleanup = pending.expire(first->id);
  ASSERT_TRUE(cleanup);
  EXPECT_FALSE(pending.current());
  EXPECT_FALSE(pending.reserve());
  EXPECT_FALSE(pending.clear(first->id));
  cleanup();

  auto second = std::make_shared<rtsp_stream::launch_session_t>();
  second->id = 13;
  const auto retry = pending.reserve();
  ASSERT_TRUE(retry);
  retry->raise(second, 1min);
  cleanup();
  EXPECT_FALSE(pending.expire(first->id));
  EXPECT_EQ(undos, 1);
  EXPECT_EQ(pending.current(), second);
  EXPECT_EQ(pending.clear(second->id), second);
}

/**
 * @brief A successful ANNOUNCE disarms cleanup even if its control connection times out.
 */
TEST(RtspLaunchTest, ControlTimeoutDoesNotUndoStartedStream) {
  using namespace std::chrono_literals;
  boost::asio::io_context io;
  rtsp_stream::pending_launch_t pending {io};
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  launch->on_abandoned = [] {
    ADD_FAILURE() << "Unexpected display rollback";
  };
  const auto desktop = std::make_shared<std::atomic_bool>(false);
  launch->desktop_expired = desktop;
  pending.reserve()->raise(launch, 0ms);
  launch->stream_started();
  ASSERT_EQ(io.run_one_for(1s), 1U);
  EXPECT_FALSE(desktop->load());
  EXPECT_FALSE(pending.current());
  EXPECT_TRUE(pending.reserve());
}

/**
 * @brief The Moonlight compatibility header can be included first before using the C RTSP parser.
 */
TEST(RtspHeaderTest, MoonlightCompatibilityHeaderCanPrecedeRtspParser) {
  char request[] = "OPTIONS rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\n\r\n";
  RTSP_MESSAGE message {};
  ASSERT_EQ(parseRtspMessage(&message, request, sizeof(request) - 1), RTSP_ERROR_SUCCESS);
  const auto cleanup = util::fail_guard([&message]() {
    freeMessage(&message);
  });

  EXPECT_EQ(message.type, TYPE_REQUEST);
  EXPECT_EQ(message.sequenceNumber, 42);
  EXPECT_STREQ(message.message.request.command, "OPTIONS");
}

/**
 * @brief Const RTSP wire headers decode network-order lengths independently of encryption flags.
 */
TEST(RtspHeaderTest, ConstAccessorsPreserveTheSerializedHeader) {
  using rtsp_stream::encrypted_rtsp_header_t;
  for (const auto length : {0U, 1U, 0x7fffffffU}) {
    for (const bool encrypted : {false, true}) {
      const auto flags = encrypted ? encrypted_rtsp_header_t::ENCRYPTED_MESSAGE_TYPE_BIT : 0U;
      const encrypted_rtsp_header_t header {util::endian::big(length | flags), 0, {}};
      EXPECT_EQ(header.payload_length(), length);
      EXPECT_EQ(header.is_encrypted(), encrypted);
      EXPECT_EQ(header.typeAndLength, util::endian::big(length | flags));
    }
  }
}

namespace rtsp_stream {
  class rtsp_server_t;

  /**
   * @brief Drive the listener after a simulated accept failure.
   * @param ec Completion error to inject.
   * @param probe Client check run on a private loopback listener.
   */
  void test_accept_error(const boost::system::error_code &ec, void (*probe)(boost::asio::io_context &, boost::asio::ip::tcp::endpoint));

  /**
   * @brief Check shutdown with a pending retry.
   * @return True if the listener closes without another accept.
   */
  bool test_shutdown_during_retry();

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
   * @brief Respond to OPTIONS through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_option(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to DESCRIBE through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_describe(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Validate ANNOUNCE input before creating a stream.
   *
   * @param server RTSP server, unused when validation rejects the request.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Parsed ANNOUNCE request.
   */
  void cmd_announce(rtsp_server_t *server, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);

  /**
   * @brief Respond to PLAY through the common dispatcher signature.
   * @param sock Connected client socket.
   * @param session Launch session.
   * @param req Request to handle.
   */
  void cmd_play(rtsp_server_t *, boost::asio::ip::tcp::socket &sock, launch_session_t &session, msg_t &&req);
}  // namespace rtsp_stream

/**
 * @brief After an accept failure the idle server must accept and close successive clients.
 */
TEST(RtspAcceptTest, ResumesAcceptingAfterInvalidArgument) {
  using namespace std::chrono_literals;
  using boost::asio::ip::tcp;
  rtsp_stream::test_accept_error(boost::asio::error::invalid_argument, [](boost::asio::io_context &io, tcp::endpoint endpoint) {
    ASSERT_FALSE(io.stopped());
    for (int i = 0; i < 2; ++i) {
      tcp::socket client {io};
      client.connect(endpoint);
      char byte {};
      std::optional<boost::system::error_code> result;
      client.async_read_some(boost::asio::buffer(&byte, 1), [&result](auto ec, auto) {
        result = ec;
      });
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      while (!result) {
        ASSERT_EQ(io.run_one_until(deadline), 1u);
      }
      EXPECT_EQ(*result, boost::asio::error::eof);
    }
  });
}

/**
 * @brief Cancelling an accept during shutdown must not schedule a retry.
 */
TEST(RtspAcceptTest, DoesNotRetryCancelledAccept) {
  rtsp_stream::test_accept_error(boost::asio::error::operation_aborted, [](boost::asio::io_context &io, boost::asio::ip::tcp::endpoint) {
    EXPECT_EQ(io.run_one_for(std::chrono::seconds(1)), 0u);
    EXPECT_TRUE(io.stopped());
  });
}

/**
 * @brief Shutdown must cancel a pending retry and close the acceptor on the handler side.
 */
TEST(RtspAcceptTest, ShutdownCancelsPendingRetry) {
  EXPECT_TRUE(rtsp_stream::test_shutdown_during_retry());
}

/**
 * @brief All three handlers respond with the request's sequence even without a server instance.
 */
TEST(RtspResponseTest, CommonDispatcherPreservesResponsesWithoutServerContext) {
  using boost::asio::ip::tcp;
  const std::array handlers {
    &rtsp_stream::cmd_option,
    &rtsp_stream::cmd_describe,
    &rtsp_stream::cmd_play,
  };

  for (const auto handler : handlers) {
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();

    rtsp_stream::launch_session_t session {};
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    request->sequenceNumber = 42;
    handler(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with("RTSP/1.0 200 OK\r\n"));
    EXPECT_NE(response.find("CSeq: 42\r\n"), std::string::npos);

    if (handler == &rtsp_stream::cmd_describe) {
      constexpr std::string_view feature_attribute = "a=x-ss-general.featureFlags:";
      const auto feature_offset = response.find(feature_attribute);
      ASSERT_NE(feature_offset, std::string::npos);
      const auto features = std::stoul(response.substr(feature_offset + feature_attribute.size()));
      EXPECT_NE(features & platf::platform_caps::controller_model, 0U);
      EXPECT_NE(response.find("a=x-ss-general.encryptionSupported:"), std::string::npos);
      EXPECT_NE(response.find("a=fmtp:97 surround-params="), std::string::npos);
    } else {
      EXPECT_TRUE(response.ends_with("\r\n\r\n"));
    }
  }
}

/**
 * @brief Surround mappings compensate for the client swap over the channels of each layout, so every
 * speaker lands on its own position once the client applies its rotation.
 */
TEST(RtspDescribeTest, SurroundParamsCompensateClientRotationForEveryStreamConfig) {
  using boost::asio::ip::tcp;

  boost::asio::io_context io;
  tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
  tcp::socket client {io};
  client.connect(acceptor.local_endpoint());
  auto server_socket = acceptor.accept();

  rtsp_stream::launch_session_t session {};
  rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
  rtsp_stream::cmd_describe(nullptr, server_socket, session, std::move(request));
  server_socket.shutdown(tcp::socket::shutdown_send);

  std::string response;
  boost::system::error_code read_error;
  boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
  ASSERT_EQ(read_error, boost::asio::error::eof);

  const std::string params_prefix = "a=fmtp:97 surround-params=";
  std::vector<std::string> advertised;
  for (auto start = response.find(params_prefix); start != std::string::npos;
       start = response.find(params_prefix, start + params_prefix.size())) {
    const auto end = response.find('\n', start);
    advertised.push_back(response.substr(start + params_prefix.size(), end - start - params_prefix.size()));
  }

  // moonlight-common-c moves the last speaker of a surround layout to index 3 and shifts the rest up,
  // so the compensation must cover the channels of the layout being advertised rather than a fixed range.
  const std::vector<std::pair<int, std::string>> expected {
    {audio::STEREO, "21101"},
    {audio::HIGH_STEREO, "21101"},
    {audio::SURROUND51, "642012453"},
    {audio::HIGH_SURROUND51, "660012345"},
    {audio::SURROUND71, "85301245673"},
    {audio::HIGH_SURROUND71, "88001234567"},
  };

  ASSERT_EQ(advertised.size(), expected.size());
  for (std::size_t x = 0; x < expected.size(); ++x) {
    EXPECT_EQ(advertised[x], expected[x].second) << "stream config " << expected[x].first;
  }
}

/**
 * @brief An accepted socket cannot start a Desktop after its handshake expired.
 */
TEST(RtspAnnounceTest, RejectsLateDesktopAnnounceBeforeStartingAStream) {
  using boost::asio::ip::tcp;
  boost::asio::io_context io;
  tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
  tcp::socket client {io};
  client.connect(acceptor.local_endpoint());
  auto server_socket = acceptor.accept();

  using namespace std::chrono_literals;
  rtsp_stream::pending_launch_t pending {io};
  auto launch = std::make_shared<rtsp_stream::launch_session_t>();
  launch->desktop_expired = std::make_shared<std::atomic_bool>(false);
  pending.reserve()->raise(launch, 0ms);
  const auto accepted = pending.current();
  ASSERT_EQ(io.run_one_for(1s), 1U);
  ASSERT_TRUE(accepted->desktop_expired->load());
  rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
  request->sequenceNumber = 42;
  rtsp_stream::cmd_announce(nullptr, server_socket, *accepted, std::move(request));
  server_socket.shutdown(tcp::socket::shutdown_send);

  std::string response;
  boost::system::error_code read_error;
  boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
  ASSERT_EQ(read_error, boost::asio::error::eof);
  EXPECT_TRUE(response.starts_with("RTSP/1.0 454 Session Not Found\r\n")) << response;
  EXPECT_NE(response.find("CSeq: 42\r\n"), std::string::npos);
}

/**
 * @brief Reject invalid H.263+ resolutions before negotiating stream encryption.
 */
TEST(RtspAnnounceTest, ValidatesH263PlusDimensionsAfterApplyingResolutionCap) {
  using boost::asio::ip::tcp;

  auto &h263p = video::probed_codec_modes().h263p;
  auto &lan_encryption = config::stream.lan_encryption_mode;
  auto &max_width = config::video.max_stream_width;
  auto &max_height = config::video.max_stream_height;
  auto restore = util::fail_guard([old_h263p = h263p, old_encryption = lan_encryption, old_width = max_width, old_height = max_height] {
    video::probed_codec_modes().h263p = old_h263p;
    config::stream.lan_encryption_mode = old_encryption;
    config::video.max_stream_width = old_width;
    config::video.max_stream_height = old_height;
  });
  h263p = 2;
  // Valid resolutions reach the encryption gate without starting a stream.
  lan_encryption = config::ENCRYPTION_MODE_MANDATORY;

  /**
   * @brief One ANNOUNCE request and the expected validation response.
   */
  struct announce_case_t {
    int format;  ///< Requested video codec.
    int width;  ///< Requested width in pixels.
    int height;  ///< Requested height in pixels.
    int cap_width;  ///< Maximum width in pixels, or zero to disable capping.
    int cap_height;  ///< Maximum height in pixels, or zero to disable capping.
    int status;  ///< Expected RTSP status code.
  };

  const std::array cases {
    announce_case_t {video::format_h263p, 640, 480, 0, 0, 403},
    announce_case_t {video::format_h263p, 1366, 768, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, 478, 0, 0, 400},
    announce_case_t {video::format_h263p, 0, 480, 0, 0, 400},
    announce_case_t {video::format_h263p, 640, -4, 0, 0, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1366, 800, 400},
    announce_case_t {video::format_h263p, 1920, 1080, 1280, 720, 403},
    announce_case_t {video::format_h264, 1366, 768, 0, 0, 403},
  };

  for (const auto &test_case : cases) {
    SCOPED_TRACE(std::format("{}x{} (cap {}x{}, codec {})", test_case.width, test_case.height, test_case.cap_width, test_case.cap_height, test_case.format));
    max_width = test_case.cap_width;
    max_height = test_case.cap_height;

    const auto sdp = std::format(
      "a=x-nv-audio.surround.numChannels:2\r\n"
      "a=x-nv-audio.surround.channelMask:3\r\n"
      "a=x-nv-audio.surround.AudioQuality:0\r\n"
      "a=x-nv-video[0].packetSize:1024\r\n"
      "a=x-nv-video[0].clientViewportWd:{}\r\n"
      "a=x-nv-video[0].clientViewportHt:{}\r\n"
      "a=x-nv-video[0].maxFPS:60\r\n"
      "a=x-nv-vqos[0].bw.maximumBitrateKbps:3000\r\n"
      "a=x-nv-video[0].videoEncoderSlicesPerFrame:1\r\n"
      "a=x-nv-video[0].maxNumReferenceFrames:1\r\n"
      "a=x-nv-vqos[0].bitStreamFormat:{}\r\n",
      test_case.width,
      test_case.height,
      test_case.format
    );
    auto message = std::format("ANNOUNCE rtsp://localhost RTSP/1.0\r\nCSeq: 42\r\nContent-Length: {}\r\n\r\n{}", sdp.size(), sdp);
    rtsp_stream::msg_t request {new RTSP_MESSAGE {}};
    ASSERT_EQ(parseRtspMessage(request.get(), message.data(), message.size()), RTSP_ERROR_SUCCESS);

    boost::asio::io_context io;
    tcp::acceptor acceptor {io, {boost::asio::ip::address_v4::loopback(), 0}};
    tcp::socket client {io};
    client.connect(acceptor.local_endpoint());
    auto server_socket = acceptor.accept();
    rtsp_stream::launch_session_t session {};
    rtsp_stream::cmd_announce(nullptr, server_socket, session, std::move(request));
    server_socket.shutdown(tcp::socket::shutdown_send);

    std::string response;
    boost::system::error_code read_error;
    boost::asio::read(client, boost::asio::dynamic_buffer(response), read_error);
    ASSERT_EQ(read_error, boost::asio::error::eof);
    EXPECT_TRUE(response.starts_with(std::format("RTSP/1.0 {} ", test_case.status))) << response;
  }
}
