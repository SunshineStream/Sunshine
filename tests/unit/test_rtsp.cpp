/**
 * @file tests/unit/test_rtsp.cpp
 * @brief Verify RTSP response handlers through their common dispatcher signature.
 */

// local includes
// Include before test helpers so transitive atomic includes cannot hide C++ templates inside C linkage.
#include <src/compat/moonlight.h>

// test includes
#include "../tests_common.h"

// standard includes
#include <array>
#include <chrono>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio.hpp>
#include <boost/process/v1.hpp>
extern "C" {
#include <moonlight-common-c/src/Rtsp.h>
}

// local includes
#include <src/audio.h>
#include <src/config.h>
#include <src/nvhttp.h>
#include <src/process.h>
#include <src/rtsp.h>
#include <src/video.h>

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

namespace {
  /**
   * @brief Build a context matching the synthetic "Input Only" placeholder.
   *
   * @param id Identifier of the placeholder entry.
   * @return Context that launches no command and streams no captured video.
   */
  proc::ctx_t placeholder_ctx(std::string_view id) {
    proc::ctx_t ctx;
    ctx.name = "Input Only";
    ctx.id = id;
    ctx.auto_detach = true;
    ctx.wait_all = true;
    ctx.exit_timeout = std::chrono::seconds {5};
    ctx.input_only = true;
    return ctx;
  }

  /**
   * @brief Build a context matching an ordinary application.
   *
   * @param id Identifier of the application entry.
   * @return Context that launches no command and captures video normally.
   */
  proc::ctx_t regular_ctx(std::string_view id) {
    proc::ctx_t ctx;
    ctx.name = "Desktop";
    ctx.id = id;
    return ctx;
  }

  /**
   * @brief Install a process manager owning only the supplied contexts as the global proc.
   *
   * The previous global state is moved out and restored through the returned guard, with a
   * terminate first so a test never leaks a running placeholder into later tests.
   *
   * @param apps Application contexts owned by the installed manager.
   * @return Guard restoring the previously installed global process manager.
   */
  auto install_global_process(std::vector<proc::ctx_t> apps) {
    auto saved_global_proc = std::move(proc::proc);
    boost::process::v1::environment env = boost::this_process::environment();
    proc::proc = proc::proc_t {std::move(env), std::move(apps)};

    return util::fail_guard([saved = std::move(saved_global_proc)]() mutable {
      proc::proc.terminate();
      proc::proc = std::move(saved);
    });
  }
}  // namespace

/**
 * @brief An abandoned input-only launch before ANNOUNCE terminates the placeholder and leaves nothing resumable.
 */
TEST(RtspAbandonedLaunchTest, ReclaimTerminatesUnusedPlaceholder) {
  auto restore = install_global_process({placeholder_ctx("911")});

  ASSERT_EQ(proc::proc.execute(911, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  ASSERT_TRUE(proc::proc.is_input_only_running());

  rtsp_stream::launch_session_t launch_session {};
  launch_session.input_only = true;
  launch_session.input_only_instance = proc::proc.input_only_instance();
  ASSERT_NE(launch_session.input_only_instance, 0U);

  // Without the reclaim the placeholder would stay in the registry and /resume would still
  // accept it even though the RTSP handshake never produced a session.
  EXPECT_TRUE(nvhttp::make_resume_state(true).can_resume());

  EXPECT_TRUE(rtsp_stream::reclaim_abandoned_launch(launch_session));
  EXPECT_EQ(proc::proc.running(), 0);
  EXPECT_FALSE(nvhttp::make_resume_state(true).can_resume());
}

/**
 * @brief Reclaiming an abandoned launch leaves a real app that replaced the placeholder running.
 */
TEST(RtspAbandonedLaunchTest, ReclaimKeepsReplacementApp) {
  auto restore = install_global_process({placeholder_ctx("912"), regular_ctx("913")});

  ASSERT_EQ(proc::proc.execute(912, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  rtsp_stream::launch_session_t launch_session {};
  launch_session.input_only = true;
  launch_session.input_only_instance = proc::proc.input_only_instance();
  ASSERT_NE(launch_session.input_only_instance, 0U);

  ASSERT_EQ(proc::proc.execute(913, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  ASSERT_FALSE(proc::proc.is_input_only_running());

  EXPECT_FALSE(rtsp_stream::reclaim_abandoned_launch(launch_session));
  EXPECT_EQ(proc::proc.running(), 913);
  EXPECT_TRUE(nvhttp::make_resume_state(true).can_resume());
}

/**
 * @brief A launch session without a tracked input-only placeholder instance terminates nothing.
 */
TEST(RtspAbandonedLaunchTest, ReclaimIgnoresLaunchesWithoutPlaceholder) {
  auto restore = install_global_process({placeholder_ctx("914")});

  ASSERT_EQ(proc::proc.execute(914, std::make_shared<rtsp_stream::launch_session_t>()), 0);
  const auto instance = proc::proc.input_only_instance();
  ASSERT_NE(instance, 0U);

  rtsp_stream::launch_session_t non_input_only {};
  non_input_only.input_only = false;
  non_input_only.input_only_instance = instance;
  EXPECT_FALSE(rtsp_stream::reclaim_abandoned_launch(non_input_only));
  EXPECT_TRUE(proc::proc.is_input_only_running());

  rtsp_stream::launch_session_t no_instance {};
  no_instance.input_only = true;
  EXPECT_FALSE(rtsp_stream::reclaim_abandoned_launch(no_instance));
  EXPECT_TRUE(proc::proc.is_input_only_running());
}
